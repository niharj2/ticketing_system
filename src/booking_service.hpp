#pragma once

#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>

#include "connection_pool.hpp"
#include "repository.hpp"
#include "strategies.hpp"

/// Thread-safe entry point: routes each booking to the strategy its event was created with.
class BookingService {
public:
    BookingService(ConnectionPool& db, sw::redis::Redis& redis);

    /// Strategy names: NAIVE, PESSIMISTIC, OPTIMISTIC, REDIS.
    bool has_strategy(const std::string& name) const { return strategies_.contains(name); }

    long long create_event(const std::string& name, int capacity, const std::string& strategy);

    /// Deletes an event and its bookings. Throws if anyone has started paying for a ticket.
    void delete_event(long long event_id);

    /// Returns nullopt if the event does not exist.
    std::optional<BookingResult> book(long long event_id, const std::string& user_id);

    /// Whether tickets for this event can be reserved and paid for (REDIS events only).
    /// Returns nullopt if the event does not exist.
    std::optional<bool> supports_checkout(long long event_id);

    std::optional<repository::EventReport> report(long long event_id);

private:
    BookingStrategy* strategy_for(long long event_id);

    ConnectionPool& db_;
    std::unordered_map<std::string, std::unique_ptr<BookingStrategy>> strategies_;

    // Safe to cache: an event's strategy never changes.
    std::shared_mutex cache_mutex_;
    std::unordered_map<long long, BookingStrategy*> cache_;
};
