#pragma once

#include <sw/redis++/redis++.h>

#include <memory>
#include <string>

#include "connection_pool.hpp"

enum class Status { Booked, SoldOut, AlreadyBooked, Contended };

struct BookingResult {
    Status status;
    std::string booking_id = {};  // set only when Booked
};

/// One way of claiming a ticket. Implementations are called from many threads at once.
class BookingStrategy {
public:
    virtual ~BookingStrategy() = default;

    /// May throw pqxx::unique_violation if the user already has a ticket.
    virtual BookingResult book(long long event_id, const std::string& user_id) = 0;

    /// Called before the transaction that creates the event commits.
    virtual void on_event_created(long long /*event_id*/, int /*capacity*/) {}

    /// Called after the event is deleted.
    virtual void on_event_deleted(long long /*event_id*/) {}
};

/// Deliberately broken baseline. It runs in a transaction, but at READ COMMITTED that does
/// not stop two requests from reading the same count and both booking.
std::unique_ptr<BookingStrategy> make_naive(ConnectionPool& db);

/// Locks the event row before reading it, so bookings for one event run one at a time.
std::unique_ptr<BookingStrategy> make_pessimistic(ConnectionPool& db);

/// Reads without locking, then writes only if the version is unchanged; retries on conflict.
std::unique_ptr<BookingStrategy> make_optimistic(ConnectionPool& db, int max_attempts);

/// Reserves a ticket in Redis, then sells it in Postgres straight away, with no payment.
/// Requests that lose never touch Postgres.
std::unique_ptr<BookingStrategy> make_redis(ConnectionPool& db, sw::redis::Redis& redis);
