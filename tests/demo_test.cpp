#include "demo.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <iterator>
#include <vector>

#include "fixture.hpp"

TEST_CASE_METHOD(Fixture, "the demo runs one sale at a time and cleans up after itself") {
    Demo demo(service);
    std::atomic<int> completed = 0;
    run_concurrently(64, [&](int) {
        const auto result = demo.run();
        if (!result) return;
        ++completed;
        CHECK(result->redis.sold == Demo::kTickets);
        CHECK(result->redis.sold_at.size() == Demo::kTickets);
        CHECK(result->naive.sold >= Demo::kTickets);
        CHECK(result->naive.failed + result->redis.failed == 0);
    });
    CHECK(completed == 1);
    CHECK_FALSE(demo.run().has_value());  // still cooling down

    auto conn = db.acquire();
    pqxx::nontransaction tx(*conn);
    CHECK(tx.exec("SELECT count(*) FROM events WHERE name = 'demo'").one_field().as<int>() == 0);
}

TEST_CASE_METHOD(Fixture, "deleting an event removes it everywhere") {
    const auto event = service.create_event("gone", 5, "REDIS");
    service.book(event, "alice");
    service.delete_event(event);

    CHECK_FALSE(service.report(event).has_value());
    CHECK_FALSE(service.book(event, "bob").has_value());
    std::vector<std::string> keys;
    redis.keys("event:{" + std::to_string(event) + "}:*", std::back_inserter(keys));
    CHECK(keys.empty());
}
