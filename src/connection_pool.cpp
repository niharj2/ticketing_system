#include "connection_pool.hpp"

#include "repository.hpp"

ConnectionPool::ConnectionPool(std::string url, std::size_t size, std::chrono::milliseconds timeout)
    : url_(std::move(url)), timeout_(timeout), slots_(size) {}

ConnectionPool::Lease ConnectionPool::acquire() {
    std::unique_ptr<pqxx::connection> conn;
    {
        std::unique_lock lock(mutex_);
        if (!available_.wait_for(lock, timeout_, [&] { return !slots_.empty(); })) {
            throw NoConnection("timed out waiting for a database connection");
        }
        conn = std::move(slots_.back());
        slots_.pop_back();
    }
    if (!conn || !conn->is_open()) {
        try {
            conn = std::make_unique<pqxx::connection>(url_);
            repository::prepare(*conn);
        } catch (const std::exception& e) {
            release(nullptr);
            throw NoConnection(e.what());
        }
    }
    return Lease(*this, std::move(conn));
}

void ConnectionPool::release(std::unique_ptr<pqxx::connection> conn) noexcept {
    {
        std::lock_guard lock(mutex_);
        slots_.push_back(std::move(conn));  // never reallocates: capacity was set at construction
    }
    available_.notify_one();
}
