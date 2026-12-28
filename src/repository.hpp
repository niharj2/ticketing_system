#pragma once

#include <chrono>
#include <optional>
#include <pqxx/pqxx>
#include <string>
#include <vector>

/// All SQL lives here. Callers own the transaction.
namespace repository {

struct Stock {
    int available;
    long long version;
};

struct EventReport {
    long long id;
    std::string name;
    std::string strategy;
    int capacity;
    int booked;
    int oversold;
};

void prepare(pqxx::connection& conn);

long long create_event(pqxx::transaction_base& tx, const std::string& name, int capacity,
                       const std::string& strategy);
/// Deletes an event and its bookings. Throws if the event has payments, which we never delete.
void delete_event(pqxx::transaction_base& tx, long long event_id);
std::optional<std::string> find_strategy(pqxx::transaction_base& tx, long long event_id);
Stock read_stock(pqxx::transaction_base& tx, long long event_id);
Stock read_stock_for_update(pqxx::transaction_base& tx, long long event_id);
void set_available(pqxx::transaction_base& tx, long long event_id, int available);

/// Returns false if another transaction changed the row since `expected_version` was read.
bool compare_and_set_available(pqxx::transaction_base& tx, long long event_id, int available,
                               long long expected_version);

/// Lowers the unsold count by one, or returns false if every ticket is sold. This is the final
/// check for REDIS events: it holds even if the count in Redis is wrong.
bool take_ticket(pqxx::transaction_base& tx, long long event_id);

/// Returns the booking id. Throws pqxx::unique_violation if the user already has a ticket.
std::string insert_booking(pqxx::transaction_base& tx, long long event_id, const std::string& user_id);

/// Returns the user's unfinished payment for this event, creating it if there is none.
std::string open_payment(pqxx::transaction_base& tx, long long event_id, const std::string& user_id);

struct Payment {
    long long event_id;
    std::string user_id;
    std::string status;
    std::string booking_id;  // set only when PAID
};
std::optional<Payment> find_payment(pqxx::transaction_base& tx, const std::string& payment_id);

/// The next three return false if the payment was not in the status they start from.
bool touch_pending(pqxx::transaction_base& tx, const std::string& payment_id);
bool pending_to_paid(pqxx::transaction_base& tx, const std::string& payment_id);
bool pending_to_cancelling(pqxx::transaction_base& tx, const std::string& payment_id);

void cancelling_to_cancelled(pqxx::transaction_base& tx, const std::string& payment_id);

/// Moves every payment that has been PENDING and untouched for longer than `age` to CANCELLING.
void cancel_stale_payments(pqxx::transaction_base& tx, std::chrono::milliseconds age);
std::vector<std::string> list_cancelling(pqxx::transaction_base& tx);

std::optional<EventReport> report(pqxx::transaction_base& tx, long long event_id);

}  // namespace repository
