#include "strategies.hpp"

#include <algorithm>
#include <chrono>
#include <random>
#include <thread>

#include "redis_inventory.hpp"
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
    RedisBacked(ConnectionPool& db, sw::redis::Redis& redis) : db_(db), inventory_(redis) {}

    void on_event_created(long long event_id, int capacity) override {
        inventory_.create(event_id, capacity);
    }

    void on_event_deleted(long long event_id) override { inventory_.remove(event_id); }

    BookingResult book(long long event_id, const std::string& user_id) override {
        // If anything below fails, the reservation simply runs out and the ticket is resold.
        switch (inventory_.reserve(event_id, user_id, std::chrono::minutes(1)).outcome) {
            case RedisInventory::Outcome::SoldOut: return {Status::SoldOut};
            case RedisInventory::Outcome::AlreadyBought: return {Status::AlreadyBooked};
            default: break;
        }
        try {
            auto conn = db_.acquire();
            pqxx::work tx(*conn);
            if (!repository::take_ticket(tx, event_id)) {
                inventory_.mark_sold_out(event_id, user_id);
                return {Status::SoldOut};
            }
            auto id = repository::insert_booking(tx, event_id, user_id);
            tx.commit();
            inventory_.mark_bought(event_id, user_id);
            return {Status::Booked, std::move(id)};
        } catch (const pqxx::unique_violation&) {
            inventory_.mark_bought(event_id, user_id);
            throw;
        }
    }

private:
    ConnectionPool& db_;
    RedisInventory inventory_;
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
