#include "checkout.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <map>
#include <mutex>

#include "fixture.hpp"

using namespace std::chrono_literals;
using Start = StartResult::Status;
using Pay = PayResult::Status;

namespace {

/// A payment company under the test's control. Cards: "ok", "declined", and "lost", which
/// charges but reports no answer.
class TestGateway : public PaymentGateway {
public:
    Charge charge(const std::string& id, int, const std::string& card) override {
        std::lock_guard lock(mutex_);
        auto& account = accounts_[id];
        if (account.cancelled) return Charge::Declined;
        if (account.charged) return card == "lost" ? Charge::Unknown : Charge::Approved;
        if (card == "declined") return Charge::Declined;
        account.charged = true;
        return card == "lost" ? Charge::Unknown : Charge::Approved;
    }

    bool cancel(const std::string& id) override {
        if (unreachable) return false;
        std::lock_guard lock(mutex_);
        accounts_[id].cancelled = true;
        return true;
    }

    /// Checkouts whose money we still have.
    int paid() {
        std::lock_guard lock(mutex_);
        int n = 0;
        for (const auto& [id, account] : accounts_) n += account.charged && !account.cancelled;
        return n;
    }

    int refunded() {
        std::lock_guard lock(mutex_);
        int n = 0;
        for (const auto& [id, account] : accounts_) n += account.charged && account.cancelled;
        return n;
    }

    std::atomic<bool> unreachable = false;

private:
    struct Account {
        bool charged = false;
        bool cancelled = false;
    };
    std::mutex mutex_;
    std::map<std::string, Account> accounts_;
};

struct CheckoutFixture : Fixture {
    TestGateway gateway;
    Checkout checkout{db, redis, service, gateway, 5min};

    Checkout with_hold(std::chrono::milliseconds hold) { return {db, redis, service, gateway, hold}; }
    int booked(long long event) { return service.report(event).value().booked; }
};

std::string user(int i) { return "user-" + std::to_string(i); }

}  // namespace

TEST_CASE_METHOD(CheckoutFixture, "a reserved ticket is unavailable to others until paid for") {
    const auto event = service.create_event("one", 1, "REDIS");
    const auto alice = checkout.start(event, "alice").value();
    REQUIRE(alice.status == Start::Reserved);
    CHECK(alice.remaining == 5min);
    CHECK(checkout.start(event, "bob").value().status == Start::SoldOut);
    CHECK(checkout.start(event, "alice").value().checkout_id == alice.checkout_id);
    CHECK(booked(event) == 0);

    const auto paid = checkout.pay(alice.checkout_id, "ok").value();
    CHECK(paid.status == Pay::Booked);
    CHECK_FALSE(paid.booking_id.empty());
    // Pressing Pay again gives the same answer and does not charge again.
    CHECK(checkout.pay(alice.checkout_id, "ok").value().booking_id == paid.booking_id);
    CHECK(checkout.start(event, "alice").value().status == Start::AlreadyBooked);
    CHECK(gateway.paid() == 1);
}

TEST_CASE_METHOD(CheckoutFixture, "an unpaid ticket goes back on sale") {
    const auto event = service.create_event("one", 1, "REDIS");
    auto quick = with_hold(50ms);
    const auto alice = quick.start(event, "alice").value();
    std::this_thread::sleep_for(80ms);

    const auto bob = checkout.start(event, "bob").value();
    CHECK(bob.status == Start::Reserved);
    CHECK(checkout.pay(alice.checkout_id, "ok").value().status == Pay::Expired);
    CHECK(checkout.pay(bob.checkout_id, "ok").value().status == Pay::Booked);
    CHECK(gateway.paid() == 1);
}

TEST_CASE_METHOD(CheckoutFixture, "a declined card can be replaced") {
    const auto event = service.create_event("one", 1, "REDIS");
    const auto id = checkout.start(event, "alice").value().checkout_id;
    CHECK(checkout.pay(id, "declined").value().status == Pay::Declined);
    CHECK(checkout.pay(id, "ok").value().status == Pay::Booked);
}

TEST_CASE_METHOD(CheckoutFixture, "after a lost answer, a retry sells the ticket without charging twice") {
    const auto event = service.create_event("one", 1, "REDIS");
    const auto id = checkout.start(event, "alice").value().checkout_id;
    CHECK(checkout.pay(id, "lost").value().status == Pay::PaymentUnknown);
    CHECK(booked(event) == 0);
    CHECK(checkout.pay(id, "ok").value().status == Pay::Booked);
    CHECK(gateway.paid() == 1);
}

TEST_CASE_METHOD(CheckoutFixture, "after a lost answer and no retry, the money is refunded") {
    const auto event = service.create_event("one", 1, "REDIS");
    const auto id = checkout.start(event, "alice").value().checkout_id;
    checkout.pay(id, "lost");
    checkout.clean_up(1min);
    CHECK(gateway.paid() == 1);  // too recent to give up on

    std::this_thread::sleep_for(5ms);
    gateway.unreachable = true;
    checkout.clean_up(1ms);
    CHECK(gateway.paid() == 1);
    gateway.unreachable = false;
    checkout.clean_up(1ms);
    CHECK(gateway.paid() == 0);
    CHECK(gateway.refunded() == 1);
    CHECK(checkout.pay(id, "ok").value().status == Pay::Expired);
    CHECK(booked(event) == 0);
}

TEST_CASE_METHOD(CheckoutFixture, "a buyer Postgres refuses is refunded") {
    const auto event = service.create_event("drift", 1, "REDIS");
    redis.set("event:{" + std::to_string(event) + "}:available", "2");
    const auto alice = checkout.start(event, "alice").value().checkout_id;
    const auto bob = checkout.start(event, "bob").value().checkout_id;

    CHECK(checkout.pay(alice, "ok").value().status == Pay::Booked);
    CHECK(checkout.pay(bob, "ok").value().status == Pay::SoldOut);
    CHECK(gateway.paid() == 1);
    CHECK(gateway.refunded() == 1);
    CHECK(checkout.start(event, "carol").value().status == Start::SoldOut);
}

TEST_CASE_METHOD(CheckoutFixture, "pressing Pay many times at once buys one ticket") {
    const auto event = service.create_event("many", 50, "REDIS");
    const auto id = checkout.start(event, "alice").value().checkout_id;
    std::atomic<int> told_booked = 0;
    run_concurrently(200, [&](int) { told_booked += checkout.pay(id, "ok").value().status == Pay::Booked; });
    CHECK(told_booked == 200);
    CHECK(booked(event) == 1);
    CHECK(gateway.paid() == 1);
}

TEST_CASE_METHOD(CheckoutFixture, "abandoned tickets are resold and exactly the capacity is sold") {
    constexpr int kCapacity = 50;
    const auto event = service.create_event("flash", kCapacity, "REDIS");
    auto quick = with_hold(300ms);
    std::atomic<int> sold = 0;
    std::atomic<int> abandoned = 0;
    const auto deadline = std::chrono::steady_clock::now() + 30s;

    run_concurrently(1000, [&](int i) {
        const bool pays = i % 2 == 0;
        do {
            const auto result = quick.start(event, user(i)).value();
            if (result.status == Start::Reserved) {
                if (!pays) {
                    ++abandoned;
                    return;
                }
                if (quick.pay(result.checkout_id, "ok").value().status == Pay::Booked) {
                    ++sold;
                    return;
                }
            }
            std::this_thread::sleep_for(5ms);
        } while (pays && sold < kCapacity && std::chrono::steady_clock::now() < deadline);
    });

    CHECK(abandoned > 0);
    CHECK(booked(event) == kCapacity);
    CHECK(sold == kCapacity);
    CHECK(gateway.paid() == kCapacity);
}

TEST_CASE_METHOD(CheckoutFixture, "paying as the reservation runs out never sells the ticket twice") {
    auto quick = with_hold(20ms);
    int alice_won = 0;
    for (int round = 0; round < 100; ++round) {
        const auto event = service.create_event("race", 1, "REDIS");
        const int paid_before = gateway.paid();
        const auto id = quick.start(event, "alice").value().checkout_id;
        Pay alice{}, bob = Pay::SoldOut;
        {
            std::jthread a([&] {
                std::this_thread::sleep_for(15ms + round % 10 * 1ms);
                alice = quick.pay(id, "ok").value().status;
            });
            std::jthread b([&] {
                const auto deadline = std::chrono::steady_clock::now() + 5s;
                while (std::chrono::steady_clock::now() < deadline) {
                    const auto result = checkout.start(event, "bob").value();
                    if (result.status == Start::Reserved) {
                        bob = checkout.pay(result.checkout_id, "ok").value().status;
                        return;
                    }
                    if (service.report(event).value().booked == 1) return;
                }
            });
        }
        REQUIRE((alice == Pay::Booked) + (bob == Pay::Booked) == 1);
        REQUIRE(booked(event) == 1);
        REQUIRE(gateway.paid() == paid_before + 1);
        alice_won += alice == Pay::Booked;
    }
    WARN("alice won " << alice_won << " of 100 rounds");
}

TEST_CASE_METHOD(CheckoutFixture, "cleaning up while people pay never takes money without a ticket") {
    const auto event = service.create_event("cleanup", 500, "REDIS");
    std::atomic<int> told_booked = 0;
    {
        // An age of zero is far too eager for real use; here it makes the two collide often.
        std::jthread cleaner([&](std::stop_token stop) {
            while (!stop.stop_requested()) checkout.clean_up(0ms);
        });
        run_concurrently(500, [&](int i) {
            const auto id = checkout.start(event, user(i)).value().checkout_id;
            told_booked += checkout.pay(id, "ok").value().status == Pay::Booked;
        });
    }
    checkout.clean_up(0ms);
    CHECK(booked(event) == told_booked);
    CHECK(gateway.paid() == told_booked);
    WARN(told_booked << " of 500 paid before the clean-up reached them");
}

TEST_CASE_METHOD(CheckoutFixture, "checkout rejects unknown ids and other strategies") {
    CHECK_FALSE(checkout.start(-1, "alice").has_value());
    CHECK_FALSE(checkout.pay("00000000-0000-0000-0000-000000000000", "ok").has_value());
    const auto event = service.create_event("x", 1, "NAIVE");
    CHECK(checkout.start(event, "alice").value().status == Start::Unsupported);
}
