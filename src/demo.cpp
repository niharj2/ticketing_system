#include "demo.hpp"

#include <algorithm>
#include <latch>

std::optional<Demo::Result> Demo::run() {
    const std::unique_lock lock(running_, std::try_to_lock);
    if (!lock || std::chrono::steady_clock::now() < next_allowed_) return std::nullopt;

    // One after the other, so that neither slows the other down.
    Result result{run_sale("NAIVE"), run_sale("REDIS")};
    next_allowed_ = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    return result;
}

Demo::Sale Demo::run_sale(const std::string& strategy) {
    const auto event = bookings_.create_event("demo", kTickets, strategy);

    Sale sale;
    std::mutex mutex;  // guards sale
    std::latch done(kBuyers);
    const auto start = std::chrono::steady_clock::now();
    const auto elapsed = [start] {
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
    };
    for (int i = 0; i < kBuyers; ++i) {
        buyers_.submit([&, i] {
            bool sold = false;
            bool failed = false;
            try {
                sold = bookings_.book(event, "buyer-" + std::to_string(i)).value().status == Status::Booked;
            } catch (const std::exception&) {
                failed = true;
            }
            {
                std::lock_guard lock(mutex);
                if (sold) sale.sold_at.push_back(elapsed());
                sale.failed += failed;
            }
            done.count_down();
        });
    }
    done.wait();

    sale.duration = elapsed();
    std::ranges::sort(sale.sold_at);
    sale.sold = bookings_.report(event).value().booked;
    bookings_.delete_event(event);
    return sale;
}
