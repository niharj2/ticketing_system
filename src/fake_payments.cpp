// A pretend payment company for development and testing. No real money, no real cards.
//
// The card text picks what happens:
//   declined  refuses the card
//   slow      charges and answers after 10 seconds, when the caller has given up
//   lost      charges, then never answers
//   any other approves
//
// Charges are kept in memory, so restarting this program forgets them.
#include <drogon/drogon.h>

#include <mutex>
#include <string>
#include <unordered_map>

using namespace drogon;
using Callback = std::function<void(const HttpResponsePtr&)>;

namespace {

struct Record {
    int charged_cents = 0;
    bool cancelled = false;
};

std::mutex mutex;
std::unordered_map<std::string, Record> records;  // by checkout id

/// Returns whether the checkout is now charged. Charging it again changes nothing.
bool charge(const std::string& checkout_id, int amount_cents) {
    std::lock_guard lock(mutex);
    auto& record = records[checkout_id];
    if (record.cancelled) return false;
    record.charged_cents = amount_cents;
    return true;
}

bool is_charged(const std::string& checkout_id) {
    std::lock_guard lock(mutex);
    const auto it = records.find(checkout_id);
    return it != records.end() && it->second.charged_cents > 0 && !it->second.cancelled;
}

HttpResponsePtr answer(bool approved) {
    Json::Value body;
    body["result"] = approved ? "APPROVED" : "DECLINED";
    auto res = HttpResponse::newHttpJsonResponse(body);
    res->setStatusCode(approved ? k200OK : k402PaymentRequired);
    return res;
}

}  // namespace

int main() {
    app().registerHandler("/charges", [](const HttpRequestPtr& req, Callback&& callback) {
        const auto json = req->getJsonObject();
        if (!json || !json->isObject() || !(*json)["checkoutId"].isString() ||
            !(*json)["amountCents"].isInt() || !(*json)["card"].isString()) {
            auto res = HttpResponse::newHttpResponse();
            res->setStatusCode(k400BadRequest);
            return callback(res);
        }
        const auto id = (*json)["checkoutId"].asString();
        const int cents = (*json)["amountCents"].asInt();
        const auto card = (*json)["card"].asString();

        if (card == "lost") {
            charge(id, cents);
        } else if (card == "slow") {
            app().getLoop()->runAfter(10.0, [id, cents, callback = std::move(callback)] {
                callback(answer(charge(id, cents)));
            });
        } else if (card == "declined") {
            callback(answer(is_charged(id)));  // an earlier approval still stands
        } else {
            callback(answer(charge(id, cents)));
        }
    }, {Post});

    app().registerHandler("/charges/{1}/cancel", [](const HttpRequestPtr&, Callback&& callback,
                                                    const std::string& id) {
        {
            std::lock_guard lock(mutex);
            records[id].cancelled = true;
        }
        callback(HttpResponse::newHttpJsonResponse(Json::objectValue));
    }, {Post});

    app().registerHandler("/charges", [](const HttpRequestPtr&, Callback&& callback) {
        Json::Value list(Json::arrayValue);
        {
            std::lock_guard lock(mutex);
            for (const auto& [id, record] : records) {
                if (record.charged_cents == 0) continue;
                Json::Value item;
                item["checkoutId"] = id;
                item["chargedCents"] = record.charged_cents;
                item["refunded"] = record.cancelled;
                list.append(item);
            }
        }
        callback(HttpResponse::newHttpJsonResponse(list));
    }, {Get});

    app()
        .setLogLevel(trantor::Logger::kWarn)
        .setUploadPath("/tmp/uploads")
        .addListener("0.0.0.0", 8081)
        .run();
}
