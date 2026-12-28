#include "checkout.hpp"

#include "repository.hpp"

namespace {

constexpr int kPriceCents = 5000;

// Longer than a payment attempt can take, so a reservation cannot run out during one.
constexpr auto kPayingTime = std::chrono::seconds(60);

}  // namespace

Checkout::Checkout(ConnectionPool& db, sw::redis::Redis& redis, BookingService& bookings,
                   PaymentGateway& payments, std::chrono::milliseconds hold)
    : db_(db), inventory_(redis), bookings_(bookings), payments_(payments), hold_(hold) {}

std::optional<StartResult> Checkout::start(long long event_id, const std::string& user_id) {
    const auto supported = bookings_.supports_checkout(event_id);
    if (!supported) return std::nullopt;
    if (!*supported) return StartResult{StartResult::Status::Unsupported};

    const auto reservation = inventory_.reserve(event_id, user_id, hold_);
    switch (reservation.outcome) {
        case RedisInventory::Outcome::SoldOut: return StartResult{StartResult::Status::SoldOut};
        case RedisInventory::Outcome::AlreadyBought:
            return StartResult{StartResult::Status::AlreadyBooked};
        default: break;
    }
    // Recorded before any charge, so that clean_up can always find it.
    auto conn = db_.acquire();
    pqxx::work tx(*conn);
    auto id = repository::open_payment(tx, event_id, user_id);
    tx.commit();
    return StartResult{StartResult::Status::Reserved, std::move(id), reservation.remaining};
}

std::optional<PayResult> Checkout::pay(const std::string& checkout_id, const std::string& card) {
    const auto payment = find(checkout_id);
    if (!payment) return std::nullopt;
    bool pending = false;
    {
        auto conn = db_.acquire();
        pqxx::work tx(*conn);
        pending = repository::touch_pending(tx, checkout_id);
        tx.commit();
    }
    if (!pending) return result_of_finished(checkout_id);

    // 1. Make sure the ticket stays reserved until we are done.
    switch (inventory_.extend(payment->event_id, payment->user_id, kPayingTime)) {
        case RedisInventory::Outcome::Expired:
            // Earlier attempts may have charged the card without us hearing back.
            cancel(checkout_id);
            return result_of_finished(checkout_id);
        case RedisInventory::Outcome::AlreadyBought: {
            // Either this checkout was just paid by a parallel request, or they bought elsewhere.
            cancel(checkout_id);
            auto result = result_of_finished(checkout_id);
            if (result.status == PayResult::Status::Expired) {
                result.status = PayResult::Status::AlreadyBooked;
            }
            return result;
        }
        default: break;
    }

    // 2. Charge the card. No database connection is held while we wait.
    switch (payments_.charge(checkout_id, kPriceCents, card)) {
        case PaymentGateway::Charge::Declined: return PayResult{PayResult::Status::Declined};
        case PaymentGateway::Charge::Unknown: return PayResult{PayResult::Status::PaymentUnknown};
        case PaymentGateway::Charge::Approved: break;
    }

    // 3. Sell the ticket.
    return sell(checkout_id, *payment);
}

PayResult Checkout::sell(const std::string& checkout_id, const repository::Payment& payment) {
    enum class Refusal { NotPending, SoldOut, AlreadyBooked } refusal;
    try {
        auto conn = db_.acquire();
        pqxx::work tx(*conn);
        // All three changes are saved together or, if we leave before commit, not at all.
        if (!repository::pending_to_paid(tx, checkout_id)) {
            refusal = Refusal::NotPending;
        } else if (!repository::take_ticket(tx, payment.event_id)) {
            refusal = Refusal::SoldOut;
        } else {
            auto id = repository::insert_booking(tx, payment.event_id, payment.user_id);
            tx.commit();
            inventory_.mark_bought(payment.event_id, payment.user_id);
            return {PayResult::Status::Booked, std::move(id)};
        }
    } catch (const pqxx::unique_violation&) {
        refusal = Refusal::AlreadyBooked;
    }

    switch (refusal) {
        case Refusal::SoldOut:
            cancel(checkout_id);
            inventory_.mark_sold_out(payment.event_id, payment.user_id);
            return {PayResult::Status::SoldOut};
        case Refusal::AlreadyBooked:
            cancel(checkout_id);
            inventory_.mark_bought(payment.event_id, payment.user_id);
            return {PayResult::Status::AlreadyBooked};
        case Refusal::NotPending: break;
    }
    return result_of_finished(checkout_id);
}

/// The answer for a checkout that is no longer PENDING: it was either paid or cancelled.
PayResult Checkout::result_of_finished(const std::string& checkout_id) {
    const auto payment = find(checkout_id).value();
    if (payment.status == "PAID") return {PayResult::Status::Booked, payment.booking_id};
    return {PayResult::Status::Expired};
}

void Checkout::clean_up(std::chrono::milliseconds age) {
    std::vector<std::string> cancelling;
    {
        auto conn = db_.acquire();
        pqxx::work tx(*conn);
        repository::cancel_stale_payments(tx, age);
        cancelling = repository::list_cancelling(tx);
        tx.commit();
    }
    for (const auto& id : cancelling) {
        if (!finish_cancelling(id)) break;  // payment company unreachable: try again next time
    }
}

/// Does nothing if the checkout was already paid. Otherwise nobody can pay it from here on.
void Checkout::cancel(const std::string& checkout_id) {
    bool cancelling = false;
    {
        auto conn = db_.acquire();
        pqxx::work tx(*conn);
        cancelling = repository::pending_to_cancelling(tx, checkout_id);
        tx.commit();
    }
    if (cancelling) finish_cancelling(checkout_id);
}

/// If the payment company does not confirm, the checkout stays CANCELLING and clean_up retries.
bool Checkout::finish_cancelling(const std::string& checkout_id) {
    if (!payments_.cancel(checkout_id)) return false;
    auto conn = db_.acquire();
    pqxx::work tx(*conn);
    repository::cancelling_to_cancelled(tx, checkout_id);
    tx.commit();
    return true;
}

std::optional<repository::Payment> Checkout::find(const std::string& checkout_id) {
    auto conn = db_.acquire();
    pqxx::nontransaction tx(*conn);
    return repository::find_payment(tx, checkout_id);
}
