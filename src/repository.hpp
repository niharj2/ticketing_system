#pragma once

#include <optional>
#include <pqxx/pqxx>
#include <string>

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
std::optional<std::string> find_strategy(pqxx::transaction_base& tx, long long event_id);
Stock read_stock(pqxx::transaction_base& tx, long long event_id);
Stock read_stock_for_update(pqxx::transaction_base& tx, long long event_id);
void set_available(pqxx::transaction_base& tx, long long event_id, int available);

/// Returns false if another transaction changed the row since `expected_version` was read.
bool compare_and_set_available(pqxx::transaction_base& tx, long long event_id, int available,
                               long long expected_version);

/// Returns the booking id. Throws pqxx::unique_violation if the user already has a ticket.
std::string insert_booking(pqxx::transaction_base& tx, long long event_id, const std::string& user_id);

std::optional<EventReport> report(pqxx::transaction_base& tx, long long event_id);

}  // namespace repository
