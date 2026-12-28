#pragma once

#include <chrono>
#include <optional>
#include <string>

#include "booking_service.hpp"
#include "connection_pool.hpp"
#include "payment_gateway.hpp"
#include "redis_inventory.hpp"

struct StartResult {
    enum class Status { Reserved, SoldOut, AlreadyBooked, Unsupported };
    Status status;
    std::string checkout_id = {};            // set only when Reserved
    std::chrono::milliseconds remaining{0};  // set only when Reserved
};

struct PayResult {
    enum class Status { Booked, Declined, Expired, PaymentUnknown, SoldOut, AlreadyBooked };
    Status status;
    std::string booking_id = {};  // set only when Booked
};

/// Reserves a ticket while its buyer pays. Thread-safe.
class Checkout {
public:
    Checkout(ConnectionPool& db, sw::redis::Redis& redis, BookingService& bookings,
             PaymentGateway& payments, std::chrono::milliseconds hold);

    /// Reserves a ticket. Asking again returns the same checkout.
    /// Returns nullopt if the event does not exist.
    std::optional<StartResult> start(long long event_id, const std::string& user_id);

    /// Charges the card and, if approved, sells the ticket. Safe to repeat after any error.
    /// Returns nullopt if the checkout does not exist.
    std::optional<PayResult> pay(const std::string& checkout_id, const std::string& card);

    /// Cancels, and refunds if needed, checkouts untouched for longer than `age`. Call regularly.
    /// `age` must exceed the reservation time, so that nobody is cancelled while still paying.
    void clean_up(std::chrono::milliseconds age);

private:
    std::optional<repository::Payment> find(const std::string& checkout_id);
    PayResult sell(const std::string& checkout_id, const repository::Payment& payment);
    PayResult result_of_finished(const std::string& checkout_id);
    void cancel(const std::string& checkout_id);
    bool finish_cancelling(const std::string& checkout_id);

    ConnectionPool& db_;
    RedisInventory inventory_;
    BookingService& bookings_;
    PaymentGateway& payments_;
    const std::chrono::milliseconds hold_;
};
