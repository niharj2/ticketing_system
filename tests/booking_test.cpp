// Integration tests against real Postgres and Redis: docker compose run --rm --build test
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cstdlib>
#include <functional>
#include <latch>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "booking_service.hpp"

namespace {

std::string env(const char* name, const char* fallback) {
    const char* value = std::getenv(name);
    return value ? value : fallback;
}

struct Fixture {
    ConnectionPool db{env("DB_URL", "postgresql://tickets:tickets@localhost/tickets"), 20,
                      std::chrono::seconds(30)};
    sw::redis::Redis redis{"tcp://" + env("REDIS_HOST", "localhost") + ":6379?pool_size=20"};
    BookingService service{db, redis};

    /// Books once per user, from 64 threads released together. Returns a count per status.
    std::map<Status, int> book_concurrently(long long event, int users,
                                            const std::function<std::string(int)>& user_name) {
        constexpr int kThreads = 64;
        std::latch start(kThreads);
        std::mutex mutex;
        std::map<Status, int> counts;
        {
            std::vector<std::jthread> threads;
            for (int t = 0; t < kThreads; ++t) {
                threads.emplace_back([&, t] {
                    std::map<Status, int> local;
                    start.arrive_and_wait();
                    for (int i = t; i < users; i += kThreads) {
                        ++local[service.book(event, user_name(i)).value().status];
                    }
                    std::lock_guard lock(mutex);
                    for (const auto& [status, n] : local) counts[status] += n;
                });
            }
        }
        return counts;
    }
};

}  // namespace

TEST_CASE_METHOD(Fixture, "safe strategies never oversell") {
    const std::string strategy = GENERATE("PESSIMISTIC", "OPTIMISTIC", "REDIS");
    CAPTURE(strategy);
    const auto event = service.create_event("flash", 50, strategy);

    auto counts = book_concurrently(event, 1000, [](int i) { return "user-" + std::to_string(i); });

    const int booked = service.report(event).value().booked;
    CHECK(booked == counts[Status::Booked]);
    // Optimistic callers may exhaust their retries, so it alone may leave tickets unsold.
    if (strategy == "OPTIMISTIC") {
        CHECK(booked <= 50);
    } else {
        CHECK(booked == 50);
    }
}

TEST_CASE_METHOD(Fixture, "one user gets at most one ticket") {
    const std::string strategy = GENERATE("NAIVE", "PESSIMISTIC", "OPTIMISTIC", "REDIS");
    CAPTURE(strategy);
    const auto event = service.create_event("dupes", 50, strategy);

    book_concurrently(event, 200, [](int) { return "same-user"; });

    CHECK(service.report(event).value().booked == 1);
}

TEST_CASE_METHOD(Fixture, "sequential buyers get exactly the capacity") {
    const std::string strategy = GENERATE("NAIVE", "PESSIMISTIC", "OPTIMISTIC", "REDIS");
    CAPTURE(strategy);
    const auto event = service.create_event("quiet", 3, strategy);

    for (int i = 0; i < 5; ++i) {
        const auto status = service.book(event, "user-" + std::to_string(i)).value().status;
        CHECK(status == (i < 3 ? Status::Booked : Status::SoldOut));
    }
}

TEST_CASE_METHOD(Fixture, "a Redis claim is returned when Postgres is unreachable") {
    const auto event = service.create_event("outage", 1, "REDIS");
    ConnectionPool dead("postgresql://tickets:tickets@localhost:1/tickets", 1, std::chrono::seconds(1));
    CHECK_THROWS_AS(make_redis(dead, redis)->book(event, "unlucky"), NoConnection);

    CHECK(service.book(event, "next").value().status == Status::Booked);
}

TEST_CASE_METHOD(Fixture, "unknown event") {
    CHECK_FALSE(service.book(-1, "user").has_value());
}
