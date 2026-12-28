#pragma once

#include <chrono>
#include <cstdlib>
#include <functional>
#include <latch>
#include <string>
#include <thread>
#include <vector>

#include "booking_service.hpp"

inline std::string env(const char* name, const char* fallback) {
    const char* value = std::getenv(name);
    return value ? value : fallback;
}

/// Calls `work(i)` for every i below `count`, from 64 threads released together.
inline void run_concurrently(int count, const std::function<void(int)>& work) {
    constexpr int kThreads = 64;
    std::latch start(kThreads);
    std::vector<std::jthread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            start.arrive_and_wait();
            for (int i = t; i < count; i += kThreads) work(i);
        });
    }
}

/// Real Postgres and Redis.
struct Fixture {
    ConnectionPool db{env("DB_URL", "postgresql://tickets:tickets@localhost/tickets"), 20,
                      std::chrono::seconds(30)};
    sw::redis::Redis redis{"tcp://" + env("REDIS_HOST", "localhost") + ":6379?pool_size=20"};
    BookingService service{db, redis};
};
