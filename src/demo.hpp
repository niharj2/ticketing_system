#pragma once

#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "booking_service.hpp"
#include "worker_pool.hpp"

/// Runs a small sale with simulated buyers, once per strategy, for the public demo page.
class Demo {
public:
    static constexpr int kBuyers = 500;
    static constexpr int kTickets = 20;

    struct Sale {
        int sold = 0;    // counted in Postgres after the sale
        int failed = 0;  // buyers who got an error instead of an answer
        std::chrono::microseconds duration{0};
        std::vector<std::chrono::microseconds> sold_at;  // since the start, in order
    };
    struct Result {
        Sale naive;
        Sale redis;
    };

    explicit Demo(BookingService& bookings) : bookings_(bookings) {}

    /// Blocks until both sales finish. Returns nullopt if a run is in progress or ended less
    /// than 2 seconds ago, which limits the load that visitors can cause.
    std::optional<Result> run();

private:
    Sale run_sale(const std::string& strategy);

    BookingService& bookings_;
    std::mutex running_;
    std::chrono::steady_clock::time_point next_allowed_{};  // guarded by running_
    WorkerPool buyers_{32};
};
