#pragma once

#include <drogon/HttpClient.h>
#include <trantor/net/EventLoopThread.h>

#include "payment_gateway.hpp"

/// Talks to the payment company over HTTP. Blocks the calling thread for up to 5 seconds.
class HttpPaymentGateway : public PaymentGateway {
public:
    explicit HttpPaymentGateway(std::string url);

    Charge charge(const std::string& checkout_id, int amount_cents, const std::string& card) override;
    bool cancel(const std::string& checkout_id) override;

private:
    /// Returns null if there was no answer.
    drogon::HttpResponsePtr post(const std::string& path, const Json::Value& body);

    const std::string url_;
    trantor::EventLoopThread loop_{"payments"};
};
