#include "http_payment_gateway.hpp"

namespace {
constexpr double kTimeoutSeconds = 5.0;
}

HttpPaymentGateway::HttpPaymentGateway(std::string url) : url_(std::move(url)) { loop_.run(); }

PaymentGateway::Charge HttpPaymentGateway::charge(const std::string& checkout_id, int amount_cents,
                                                  const std::string& card) {
    Json::Value body;
    body["checkoutId"] = checkout_id;
    body["amountCents"] = amount_cents;
    body["card"] = card;
    const auto res = post("/charges", body);
    if (res && res->getStatusCode() == drogon::k200OK) return Charge::Approved;
    if (res && res->getStatusCode() == drogon::k402PaymentRequired) return Charge::Declined;
    return Charge::Unknown;
}

bool HttpPaymentGateway::cancel(const std::string& checkout_id) {
    const auto res = post("/charges/" + checkout_id + "/cancel", Json::objectValue);
    return res && res->getStatusCode() == drogon::k200OK;
}

drogon::HttpResponsePtr HttpPaymentGateway::post(const std::string& path, const Json::Value& body) {
    auto req = drogon::HttpRequest::newHttpJsonRequest(body);
    req->setMethod(drogon::Post);
    req->setPath(path);
    // One connection per request, so an unanswered request cannot hold up the ones behind it.
    const auto client = drogon::HttpClient::newHttpClient(url_, loop_.getLoop());
    const auto [result, res] = client->sendRequest(req, kTimeoutSeconds);
    return result == drogon::ReqResult::Ok ? res : nullptr;
}
