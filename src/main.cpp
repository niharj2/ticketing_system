#include <drogon/drogon.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "booking_service.hpp"
#include "checkout.hpp"
#include "demo.hpp"
#include "http_payment_gateway.hpp"
#include "worker_pool.hpp"

using namespace drogon;
using Callback = std::function<void(const HttpResponsePtr&)>;

namespace {

constexpr auto kCleanUpInterval = std::chrono::seconds(5);

std::string env(const char* name, const char* fallback) {
    const char* value = std::getenv(name);
    return value ? value : fallback;
}

/// A whole number of at least 1.
int env_int(const char* name, const char* fallback) { return std::max(1, std::stoi(env(name, fallback))); }

HttpResponsePtr reply(HttpStatusCode code, const Json::Value& body) {
    auto res = HttpResponse::newHttpJsonResponse(body);
    res->setStatusCode(code);
    return res;
}

HttpResponsePtr error(HttpStatusCode code, const char* message) {
    Json::Value body;
    body["error"] = message;
    return reply(code, body);
}

HttpResponsePtr to_response(const BookingResult& result) {
    Json::Value body;
    switch (result.status) {
        case Status::Booked:
            body["status"] = "BOOKED";
            body["bookingId"] = result.booking_id;
            return reply(k201Created, body);
        case Status::SoldOut:
            body["status"] = "SOLD_OUT";
            return reply(k409Conflict, body);
        case Status::AlreadyBooked:
            body["status"] = "ALREADY_BOOKED";
            return reply(k409Conflict, body);
        case Status::Contended:
            body["status"] = "CONTENDED";
            return reply(k503ServiceUnavailable, body);
    }
    std::unreachable();
}

HttpResponsePtr to_response(const StartResult& result) {
    Json::Value body;
    switch (result.status) {
        case StartResult::Status::Reserved:
            body["status"] = "RESERVED";
            body["checkoutId"] = result.checkout_id;
            body["expiresInSeconds"] = Json::Int64(result.remaining.count() / 1000);
            return reply(k201Created, body);
        case StartResult::Status::SoldOut:
            body["status"] = "SOLD_OUT";
            return reply(k409Conflict, body);
        case StartResult::Status::AlreadyBooked:
            body["status"] = "ALREADY_BOOKED";
            return reply(k409Conflict, body);
        case StartResult::Status::Unsupported:
            return error(k400BadRequest, "only REDIS events support checkout");
    }
    std::unreachable();
}

HttpResponsePtr to_response(const PayResult& result) {
    Json::Value body;
    switch (result.status) {
        case PayResult::Status::Booked:
            body["status"] = "BOOKED";
            body["bookingId"] = result.booking_id;
            return reply(k201Created, body);
        case PayResult::Status::Declined:
            body["status"] = "DECLINED";
            return reply(k402PaymentRequired, body);
        case PayResult::Status::Expired:
            body["status"] = "EXPIRED";
            return reply(k410Gone, body);
        case PayResult::Status::PaymentUnknown:
            body["status"] = "PAYMENT_UNKNOWN";
            return reply(k503ServiceUnavailable, body);
        case PayResult::Status::SoldOut:
            body["status"] = "SOLD_OUT";
            return reply(k409Conflict, body);
        case PayResult::Status::AlreadyBooked:
            body["status"] = "ALREADY_BOOKED";
            return reply(k409Conflict, body);
    }
    std::unreachable();
}

/// Checkout ids look like 123e4567-e89b-12d3-a456-426614174000.
bool is_checkout_id(const std::string& text) {
    if (text.size() != 36) return false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? text[i] != '-' : !std::isxdigit(static_cast<unsigned char>(text[i]))) return false;
    }
    return true;
}

Json::Value to_json(const Demo::Sale& sale) {
    Json::Value body;
    body["sold"] = sale.sold;
    body["failed"] = sale.failed;
    body["durationMs"] = static_cast<double>(sale.duration.count()) / 1000;
    body["soldAtMs"] = Json::arrayValue;
    for (const auto at : sale.sold_at) body["soldAtMs"].append(static_cast<double>(at.count()) / 1000);
    return body;
}

std::optional<long long> parse_id(const std::string& text) {
    long long id = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), id);
    if (ec != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return id;
}

/// The string field `name`, or nullopt if it is missing, empty or longer than 200 bytes.
std::optional<std::string> string_field(const HttpRequestPtr& req, const char* name) {
    const auto json = req->getJsonObject();
    if (!json || !json->isObject() || !(*json)[name].isString()) return std::nullopt;
    auto value = (*json)[name].asString();
    if (value.empty() || value.size() > 200) return std::nullopt;
    return value;
}

/// Runs `handler` on a worker thread and turns any exception into a 503.
template <typename Handler>
void run_async(WorkerPool& workers, Callback&& callback, Handler handler) {
    workers.submit([callback = std::move(callback), handler = std::move(handler)] {
        HttpResponsePtr res;
        try {
            res = handler();
        } catch (const std::exception& e) {
            LOG_ERROR << e.what();
            res = error(k503ServiceUnavailable, "temporarily unavailable");
        }
        callback(res);
    });
}

}  // namespace

int main() {
    const int db_connections = env_int("DB_CONNECTIONS", "20");
    // More workers than connections, because optimistic retries sleep without holding one.
    const int worker_count = env_int("WORKERS", "64");
    // Payments get their own workers, so a slow payment company cannot hold up reservations.
    const int payment_worker_count = env_int("PAYMENT_WORKERS", "16");
    const std::chrono::seconds hold(env_int("HOLD_SECONDS", "300"));

    ConnectionPool db(env("DB_URL", "postgresql://tickets:tickets@localhost/tickets"), db_connections,
                      std::chrono::seconds(30));

    sw::redis::ConnectionOptions redis_options;
    redis_options.host = env("REDIS_HOST", "localhost");
    redis_options.connect_timeout = std::chrono::seconds(5);
    redis_options.socket_timeout = std::chrono::seconds(5);
    sw::redis::ConnectionPoolOptions redis_pool;
    redis_pool.size = worker_count;
    sw::redis::Redis redis(redis_options, redis_pool);

    BookingService service(db, redis);
    HttpPaymentGateway payments(env("PAYMENTS_URL", "http://localhost:8081"));
    Checkout checkout(db, redis, service, payments, hold);
    Demo demo(service);
    WorkerPool workers(worker_count);
    WorkerPool payment_workers(payment_worker_count);
    std::jthread cleaner([&](std::stop_token stop) {
        std::mutex mutex;
        std::condition_variable_any wake;
        std::unique_lock lock(mutex);
        while (!wake.wait_for(lock, stop, kCleanUpInterval, [&] { return stop.stop_requested(); })) {
            try {
                checkout.clean_up(hold + std::chrono::minutes(2));
            } catch (const std::exception& e) {
                LOG_ERROR << "clean-up failed, will retry: " << e.what();
            }
        }
    });

    app().registerHandler("/health", [](const HttpRequestPtr&, Callback&& callback) {
        Json::Value body;
        body["status"] = "UP";
        callback(reply(k200OK, body));
    }, {Get});

    app().registerHandler("/events", [&](const HttpRequestPtr& req, Callback&& callback) {
        const auto name = string_field(req, "name");
        const auto strategy = string_field(req, "strategy");
        const auto json = req->getJsonObject();
        if (!name || !strategy || !service.has_strategy(*strategy) ||
            !(*json)["capacity"].isInt() || (*json)["capacity"].asInt() <= 0) {
            return callback(error(k400BadRequest, "need name, capacity > 0 and a known strategy"));
        }
        const int capacity = (*json)["capacity"].asInt();
        run_async(workers, std::move(callback), [&service, name, strategy, capacity] {
            Json::Value body;
            body["id"] = Json::Int64(service.create_event(*name, capacity, *strategy));
            return reply(k201Created, body);
        });
    }, {Post});

    app().registerHandler("/events/{1}", [&](const HttpRequestPtr&, Callback&& callback,
                                             const std::string& event) {
        const auto id = parse_id(event);
        if (!id) return callback(error(k404NotFound, "no such event"));
        run_async(workers, std::move(callback), [&service, id] {
            const auto report = service.report(*id);
            if (!report) return error(k404NotFound, "no such event");
            Json::Value body;
            body["id"] = Json::Int64(report->id);
            body["name"] = report->name;
            body["strategy"] = report->strategy;
            body["capacity"] = report->capacity;
            body["booked"] = report->booked;
            body["oversold"] = report->oversold;
            return reply(k200OK, body);
        });
    }, {Get});

    app().registerHandler("/events/{1}/bookings", [&](const HttpRequestPtr& req, Callback&& callback,
                                                      const std::string& event) {
        const auto id = parse_id(event);
        if (!id) return callback(error(k404NotFound, "no such event"));
        const auto user = string_field(req, "userId");
        if (!user) return callback(error(k400BadRequest, "need userId"));
        run_async(workers, std::move(callback), [&service, id, user] {
            const auto result = service.book(*id, *user);
            return result ? to_response(*result) : error(k404NotFound, "no such event");
        });
    }, {Post});

    app().registerHandler("/events/{1}/checkouts", [&](const HttpRequestPtr& req, Callback&& callback,
                                                       const std::string& event) {
        const auto id = parse_id(event);
        if (!id) return callback(error(k404NotFound, "no such event"));
        const auto user = string_field(req, "userId");
        if (!user) return callback(error(k400BadRequest, "need userId"));
        run_async(workers, std::move(callback), [&checkout, id, user] {
            const auto result = checkout.start(*id, *user);
            return result ? to_response(*result) : error(k404NotFound, "no such event");
        });
    }, {Post});

    app().registerHandler("/checkouts/{1}/pay", [&](const HttpRequestPtr& req, Callback&& callback,
                                                    const std::string& id) {
        if (!is_checkout_id(id)) return callback(error(k404NotFound, "no such checkout"));
        const auto card = string_field(req, "card");
        if (!card) return callback(error(k400BadRequest, "need card"));
        run_async(payment_workers, std::move(callback), [&checkout, id, card] {
            const auto result = checkout.pay(id, *card);
            return result ? to_response(*result) : error(k404NotFound, "no such checkout");
        });
    }, {Post});

    app().registerHandler("/demo", [&](const HttpRequestPtr&, Callback&& callback) {
        run_async(workers, std::move(callback), [&demo] {
            const auto result = demo.run();
            if (!result) return error(k429TooManyRequests, "a demo is already running");
            Json::Value body;
            body["buyers"] = Demo::kBuyers;
            body["tickets"] = Demo::kTickets;
            body["naive"] = to_json(result->naive);
            body["redis"] = to_json(result->redis);
            return reply(k200OK, body);
        });
    }, {Post});

    app()
        .setLogLevel(trantor::Logger::kWarn)
        .setUploadPath("/tmp/uploads")  // Drogon creates this at startup even though we take no uploads
        .setThreadNum(4)
        .addListener("0.0.0.0", 8080)
        .run();
}
