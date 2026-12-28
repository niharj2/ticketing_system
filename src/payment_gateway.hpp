#pragma once

#include <string>

/// What we need from a payment company. Methods report failures instead of throwing.
class PaymentGateway {
public:
    enum class Charge {
        Approved,
        Declined,
        Unknown,  // no clear answer: the card may or may not have been charged
    };

    virtual ~PaymentGateway() = default;

    /// Charges the card at most once per checkout, however many times this is called.
    virtual Charge charge(const std::string& checkout_id, int amount_cents, const std::string& card) = 0;

    /// Refunds the checkout if it was charged and blocks any later charge for it.
    /// Safe to repeat. Returns false if the payment company did not confirm.
    virtual bool cancel(const std::string& checkout_id) = 0;
};
