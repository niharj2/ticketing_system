#include <drogon/drogon.h>

#include <charconv>
#include <cstdlib>
#include <optional>
#include <string>

#include "booking_service.hpp"
#include "worker_pool.hpp"

using namespace drogon;
using Callback = std::function<void(const HttpResponsePtr&)>;

namespace {

constexpr std::size_t kDbConnections = 20;
// More workers than connections, because optimistic retries sleep without holding one.
constexpr std::size_t kWorkers = 64;

std::string env(const char* name, const char* fallback) {
    const char* value = std::getenv(name);
    return value ? value : fallback;
}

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
    ConnectionPool db(env("DB_URL", "postgresql://tickets:tickets@localhost/tickets"), kDbConnections,
                      std::chrono::seconds(30));

    sw::redis::ConnectionOptions redis_options;
    redis_options.host = env("REDIS_HOST", "localhost");
    redis_options.connect_timeout = std::chrono::seconds(5);
    redis_options.socket_timeout = std::chrono::seconds(5);
    sw::redis::ConnectionPoolOptions redis_pool;
    redis_pool.size = kWorkers;
    sw::redis::Redis redis(redis_options, redis_pool);

    BookingService service(db, redis);
    WorkerPool workers(kWorkers);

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

    app()
        .setLogLevel(trantor::Logger::kWarn)
        .setUploadPath("/tmp/uploads")  // Drogon creates this at startup even though we take no uploads
        .setThreadNum(4)
        .addListener("0.0.0.0", 8080)
        .run();
}
