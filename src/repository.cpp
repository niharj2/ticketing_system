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
    conn.prepare("delete_bookings", "DELETE FROM bookings WHERE event_id = $1");
    conn.prepare("delete_event", "DELETE FROM events WHERE id = $1");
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
    conn.prepare("take_ticket",
                 "UPDATE events SET available = available - 1 WHERE id = $1 AND available > 0");
    conn.prepare("open_payment", R"(
        INSERT INTO payments (event_id, user_id) VALUES ($1, $2)
        ON CONFLICT (event_id, user_id) WHERE status = 'PENDING'
        DO UPDATE SET updated_at = now()
        RETURNING id)");
    conn.prepare("find_payment", R"(
        SELECT p.event_id, p.user_id, p.status, coalesce(b.id::text, '')
        FROM payments p LEFT JOIN bookings b
          ON p.status = 'PAID' AND b.event_id = p.event_id AND b.user_id = p.user_id
        WHERE p.id = $1)");
    conn.prepare("touch_pending",
                 "UPDATE payments SET updated_at = now() WHERE id = $1 AND status = 'PENDING'");
    conn.prepare("move_payment", R"(
        UPDATE payments SET status = $3, updated_at = now() WHERE id = $1 AND status = $2)");
    conn.prepare("cancel_stale_payments", R"(
        UPDATE payments SET status = 'CANCELLING', updated_at = now()
        WHERE status = 'PENDING' AND updated_at < now() - $1::bigint * interval '1 millisecond')");
    conn.prepare("list_cancelling",
                 "SELECT id FROM payments WHERE status = 'CANCELLING' ORDER BY updated_at LIMIT 100");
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

void delete_event(pqxx::transaction_base& tx, long long event_id) {
    run(tx, "delete_bookings", event_id);
    run(tx, "delete_event", event_id);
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

bool take_ticket(pqxx::transaction_base& tx, long long event_id) {
    return run(tx, "take_ticket", event_id).affected_rows() == 1;
}

std::string open_payment(pqxx::transaction_base& tx, long long event_id, const std::string& user_id) {
    return run(tx, "open_payment", event_id, user_id).one_field().as<std::string>();
}

std::optional<Payment> find_payment(pqxx::transaction_base& tx, const std::string& payment_id) {
    const auto result = run(tx, "find_payment", payment_id);
    if (result.empty()) return std::nullopt;
    const auto [event_id, user_id, status, booking_id] =
        result.one_row().as<long long, std::string, std::string, std::string>();
    return Payment{event_id, user_id, status, booking_id};
}

bool touch_pending(pqxx::transaction_base& tx, const std::string& payment_id) {
    return run(tx, "touch_pending", payment_id).affected_rows() == 1;
}

bool pending_to_paid(pqxx::transaction_base& tx, const std::string& payment_id) {
    return run(tx, "move_payment", payment_id, "PENDING", "PAID").affected_rows() == 1;
}

bool pending_to_cancelling(pqxx::transaction_base& tx, const std::string& payment_id) {
    return run(tx, "move_payment", payment_id, "PENDING", "CANCELLING").affected_rows() == 1;
}

void cancelling_to_cancelled(pqxx::transaction_base& tx, const std::string& payment_id) {
    run(tx, "move_payment", payment_id, "CANCELLING", "CANCELLED");
}

void cancel_stale_payments(pqxx::transaction_base& tx, std::chrono::milliseconds age) {
    run(tx, "cancel_stale_payments", static_cast<long long>(age.count()));
}

std::vector<std::string> list_cancelling(pqxx::transaction_base& tx) {
    std::vector<std::string> ids;
    for (const auto& row : run(tx, "list_cancelling")) ids.push_back(row[0].as<std::string>());
    return ids;
}

std::optional<EventReport> report(pqxx::transaction_base& tx, long long event_id) {
    const auto result = run(tx, "report", event_id);
    if (result.empty()) return std::nullopt;
    const auto [id, name, strategy, capacity, booked, oversold] =
        result.one_row().as<long long, std::string, std::string, int, int, int>();
    return EventReport{id, name, strategy, capacity, booked, oversold};
}

}  // namespace repository
