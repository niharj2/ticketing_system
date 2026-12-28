#include "repository.hpp"

namespace repository {
namespace {

template <typename... Args>
pqxx::result run(pqxx::transaction_base& tx, const char* statement, const Args&... args) {
    return tx.exec(pqxx::prepped{statement}, pqxx::params{args...});
}

Stock to_stock(const pqxx::result& result) {
    const auto [available, version] = result.one_row().as<int, long long>();
    return {available, version};
}

}  // namespace

void prepare(pqxx::connection& conn) {
    conn.prepare("create_event", R"(
        INSERT INTO events (name, strategy, capacity, available)
        VALUES ($1, $2, $3, $3) RETURNING id)");
    conn.prepare("find_strategy", "SELECT strategy FROM events WHERE id = $1");
    conn.prepare("read_stock", "SELECT available, version FROM events WHERE id = $1");
    conn.prepare("read_stock_for_update",
                 "SELECT available, version FROM events WHERE id = $1 FOR UPDATE");
    conn.prepare("set_available", "UPDATE events SET available = $2 WHERE id = $1");
    conn.prepare("cas_available", R"(
        UPDATE events SET available = $2, version = version + 1
        WHERE id = $1 AND version = $3)");
    conn.prepare("insert_booking",
                 "INSERT INTO bookings (event_id, user_id) VALUES ($1, $2) RETURNING id");
    conn.prepare("report", R"(
        SELECT e.id, e.name, e.strategy, e.capacity, count(b.id),
               greatest(count(b.id) - e.capacity, 0)
        FROM events e LEFT JOIN bookings b ON b.event_id = e.id
        WHERE e.id = $1 GROUP BY e.id)");
}

long long create_event(pqxx::transaction_base& tx, const std::string& name, int capacity,
                       const std::string& strategy) {
    return run(tx, "create_event", name, strategy, capacity).one_field().as<long long>();
}

std::optional<std::string> find_strategy(pqxx::transaction_base& tx, long long event_id) {
    const auto result = run(tx, "find_strategy", event_id);
    if (result.empty()) return std::nullopt;
    return result.one_field().as<std::string>();
}

Stock read_stock(pqxx::transaction_base& tx, long long event_id) {
    return to_stock(run(tx, "read_stock", event_id));
}

Stock read_stock_for_update(pqxx::transaction_base& tx, long long event_id) {
    return to_stock(run(tx, "read_stock_for_update", event_id));
}

void set_available(pqxx::transaction_base& tx, long long event_id, int available) {
    run(tx, "set_available", event_id, available);
}

bool compare_and_set_available(pqxx::transaction_base& tx, long long event_id, int available,
                               long long expected_version) {
    return run(tx, "cas_available", event_id, available, expected_version).affected_rows() == 1;
}

std::string insert_booking(pqxx::transaction_base& tx, long long event_id, const std::string& user_id) {
    return run(tx, "insert_booking", event_id, user_id).one_field().as<std::string>();
}

std::optional<EventReport> report(pqxx::transaction_base& tx, long long event_id) {
    const auto result = run(tx, "report", event_id);
    if (result.empty()) return std::nullopt;
    const auto [id, name, strategy, capacity, booked, oversold] =
        result.one_row().as<long long, std::string, std::string, int, int, int>();
    return EventReport{id, name, strategy, capacity, booked, oversold};
}

}  // namespace repository
