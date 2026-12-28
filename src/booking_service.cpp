#include "booking_service.hpp"

#include <mutex>

BookingService::BookingService(ConnectionPool& db, sw::redis::Redis& redis) : db_(db) {
    strategies_["NAIVE"] = make_naive(db);
    strategies_["PESSIMISTIC"] = make_pessimistic(db);
    strategies_["OPTIMISTIC"] = make_optimistic(db, 10);
    strategies_["REDIS"] = make_redis(db, redis);
}

long long BookingService::create_event(const std::string& name, int capacity,
                                       const std::string& strategy) {
    auto conn = db_.acquire();
    pqxx::work tx(*conn);
    const auto id = repository::create_event(tx, name, capacity, strategy);
    strategies_.at(strategy)->on_event_created(id, capacity);
    tx.commit();
    return id;
}

void BookingService::delete_event(long long event_id) {
    auto* strategy = strategy_for(event_id);
    if (!strategy) return;
    {
        auto conn = db_.acquire();
        pqxx::work tx(*conn);
        repository::delete_event(tx, event_id);
        tx.commit();
    }
    strategy->on_event_deleted(event_id);
    std::unique_lock lock(cache_mutex_);
    cache_.erase(event_id);
}

std::optional<BookingResult> BookingService::book(long long event_id, const std::string& user_id) {
    auto* strategy = strategy_for(event_id);
    if (!strategy) return std::nullopt;
    try {
        return strategy->book(event_id, user_id);
    } catch (const pqxx::unique_violation&) {
        return BookingResult{Status::AlreadyBooked};
    }
}

std::optional<bool> BookingService::supports_checkout(long long event_id) {
    auto* strategy = strategy_for(event_id);
    if (!strategy) return std::nullopt;
    return strategy == strategies_.at("REDIS").get();
}

std::optional<repository::EventReport> BookingService::report(long long event_id) {
    auto conn = db_.acquire();
    pqxx::nontransaction tx(*conn);
    return repository::report(tx, event_id);
}

BookingStrategy* BookingService::strategy_for(long long event_id) {
    {
        std::shared_lock lock(cache_mutex_);
        if (const auto it = cache_.find(event_id); it != cache_.end()) return it->second;
    }
    std::optional<std::string> name;
    {
        auto conn = db_.acquire();
        pqxx::nontransaction tx(*conn);
        name = repository::find_strategy(tx, event_id);
    }
    if (!name) return nullptr;
    auto* strategy = strategies_.at(*name).get();
    std::unique_lock lock(cache_mutex_);
    cache_[event_id] = strategy;
    return strategy;
}
