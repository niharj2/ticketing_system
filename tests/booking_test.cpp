// Integration tests against real Postgres and Redis: docker compose run --rm --build test
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <atomic>

#include "fixture.hpp"

TEST_CASE_METHOD(Fixture, "safe strategies never oversell") {
    const std::string strategy = GENERATE("PESSIMISTIC", "OPTIMISTIC", "REDIS");
    CAPTURE(strategy);
    const auto event = service.create_event("flash", 50, strategy);

    std::atomic<int> told_booked = 0;
    run_concurrently(1000, [&](int i) {
        const auto result = service.book(event, "user-" + std::to_string(i)).value();
        if (result.status == Status::Booked) ++told_booked;
    });

    const int booked = service.report(event).value().booked;
    CHECK(booked == told_booked);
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

    run_concurrently(200, [&](int) { service.book(event, "same-user"); });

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

TEST_CASE_METHOD(Fixture, "a buyer can retry after a Postgres outage") {
    const auto event = service.create_event("outage", 1, "REDIS");
    ConnectionPool dead("postgresql://tickets:tickets@localhost:1/tickets", 1, std::chrono::seconds(1));
    CHECK_THROWS_AS(make_redis(dead, redis)->book(event, "unlucky"), NoConnection);

    CHECK(service.book(event, "unlucky").value().status == Status::Booked);
}

TEST_CASE_METHOD(Fixture, "Postgres refuses to oversell when the Redis count is too high") {
    const auto event = service.create_event("drift", 1, "REDIS");
    redis.set("event:{" + std::to_string(event) + "}:available", "5");

    CHECK(service.book(event, "first").value().status == Status::Booked);
    CHECK(service.book(event, "second").value().status == Status::SoldOut);
    CHECK(redis.get("event:{" + std::to_string(event) + "}:available") == "0");
}

TEST_CASE_METHOD(Fixture, "unknown event") {
    CHECK_FALSE(service.book(-1, "user").has_value());
}
