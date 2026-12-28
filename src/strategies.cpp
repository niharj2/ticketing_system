#include "strategies.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <random>
#include <thread>

#include "repository.hpp"

namespace {

class Naive : public BookingStrategy {
public:
    explicit Naive(ConnectionPool& db) : db_(db) {}

    BookingResult book(long long event_id, const std::string& user_id) override {
        auto conn = db_.acquire();
        pqxx::work tx(*conn);
        const int available = repository::read_stock(tx, event_id).available;
        if (available <= 0) return {Status::SoldOut};
        repository::set_available(tx, event_id, available - 1);  // lost update
        auto id = repository::insert_booking(tx, event_id, user_id);
        tx.commit();
        return {Status::Booked, std::move(id)};
    }

private:
    ConnectionPool& db_;
};

class Pessimistic : public BookingStrategy {
public:
    explicit Pessimistic(ConnectionPool& db) : db_(db) {}

    BookingResult book(long long event_id, const std::string& user_id) override {
        auto conn = db_.acquire();
        pqxx::work tx(*conn);
        const int available = repository::read_stock_for_update(tx, event_id).available;
        if (available <= 0) return {Status::SoldOut};
        repository::set_available(tx, event_id, available - 1);
        auto id = repository::insert_booking(tx, event_id, user_id);
        tx.commit();
        return {Status::Booked, std::move(id)};
    }

private:
    ConnectionPool& db_;
};

class Optimistic : public BookingStrategy {
public:
    Optimistic(ConnectionPool& db, int max_attempts) : db_(db), max_attempts_(max_attempts) {}

    BookingResult book(long long event_id, const std::string& user_id) override {
        for (int n = 1; n <= max_attempts_; ++n) {
            auto result = attempt(event_id, user_id);
            if (result.status != Status::Contended) return result;
            if (n < max_attempts_) back_off(n);  // holds no connection while sleeping
        }
        return {Status::Contended};
    }

private:
    BookingResult attempt(long long event_id, const std::string& user_id) {
        auto conn = db_.acquire();
        pqxx::work tx(*conn);
        const auto stock = repository::read_stock(tx, event_id);
        if (stock.available <= 0) return {Status::SoldOut};
        if (!repository::compare_and_set_available(tx, event_id, stock.available - 1, stock.version)) {
            return {Status::Contended};
        }
        auto id = repository::insert_booking(tx, event_id, user_id);
        tx.commit();
        return {Status::Booked, std::move(id)};
    }

    static void back_off(int attempt) {
        thread_local std::minstd_rand rng{std::random_device{}()};
        const int max_us = 1000 * std::min(100, 1 << std::min(attempt, 7));
        std::this_thread::sleep_for(
            std::chrono::microseconds(std::uniform_int_distribution(1, max_us)(rng)));
    }

    ConnectionPool& db_;
    const int max_attempts_;
};

class RedisBacked : public BookingStrategy {
public:
    RedisBacked(ConnectionPool& db, sw::redis::Redis& redis) : db_(db), redis_(redis) {}

    void on_event_created(long long event_id, int capacity) override {
        redis_.set(keys(event_id)[0], std::to_string(capacity));
    }

    BookingResult book(long long event_id, const std::string& user_id) override {
        switch (run(kClaim, event_id, user_id)) {
            case 1: break;
            case 0: return {Status::SoldOut};
            case -1: return {Status::AlreadyBooked};
            // Fail closed: a missing counter means Redis lost state, not that we sold out.
            default: throw std::runtime_error("no Redis inventory for event " + std::to_string(event_id));
        }
        // Only the two failures below prove that no row was written. After any other error
        // the insert may have committed, so giving the ticket back could oversell.
        try {
            auto conn = db_.acquire();
            pqxx::nontransaction tx(*conn);
            return {Status::Booked, repository::insert_booking(tx, event_id, user_id)};
        } catch (const NoConnection&) {
            run(kRelease, event_id, user_id);
            throw;
        } catch (const pqxx::unique_violation&) {
            run(kRelease, event_id, user_id);
            throw;
        }
    }

private:
    static constexpr auto kClaim = R"(
        local available = redis.call('GET', KEYS[1])
        if not available then return -2 end
        if redis.call('SISMEMBER', KEYS[2], ARGV[1]) == 1 then return -1 end
        if tonumber(available) <= 0 then return 0 end
        redis.call('DECR', KEYS[1])
        redis.call('SADD', KEYS[2], ARGV[1])
        return 1)";

    static constexpr auto kRelease = R"(
        if redis.call('SREM', KEYS[2], ARGV[1]) == 1 then redis.call('INCR', KEYS[1]) end
        return 0)";

    long long run(const char* script, long long event_id, const std::string& user_id) {
        const auto k = keys(event_id);
        return redis_.eval<long long>(script, k.begin(), k.end(), &user_id, &user_id + 1);
    }

    /// The {id} hash tag keeps both keys in one Redis Cluster slot, as the scripts require.
    static std::array<std::string, 2> keys(long long event_id) {
        const auto prefix = "event:{" + std::to_string(event_id) + "}:";
        return {prefix + "available", prefix + "buyers"};
    }

    ConnectionPool& db_;
    sw::redis::Redis& redis_;
};

}  // namespace

std::unique_ptr<BookingStrategy> make_naive(ConnectionPool& db) { return std::make_unique<Naive>(db); }

std::unique_ptr<BookingStrategy> make_pessimistic(ConnectionPool& db) {
    return std::make_unique<Pessimistic>(db);
}

std::unique_ptr<BookingStrategy> make_optimistic(ConnectionPool& db, int max_attempts) {
    return std::make_unique<Optimistic>(db, max_attempts);
}

std::unique_ptr<BookingStrategy> make_redis(ConnectionPool& db, sw::redis::Redis& redis) {
    return std::make_unique<RedisBacked>(db, redis);
}
