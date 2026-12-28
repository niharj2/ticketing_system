#pragma once

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <pqxx/pqxx>
#include <stdexcept>
#include <string>
#include <vector>

/// No connection could be obtained, so no SQL was sent.
struct NoConnection : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// Fixed-size, thread-safe pool of Postgres connections, opened on first use.
class ConnectionPool {
public:
    /// Returns its connection to the pool on destruction.
    class Lease {
    public:
        Lease(ConnectionPool& pool, std::unique_ptr<pqxx::connection> conn)
            : pool_(pool), conn_(std::move(conn)) {}
        ~Lease() { pool_.release(std::move(conn_)); }
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;

        pqxx::connection& operator*() { return *conn_; }

    private:
        ConnectionPool& pool_;
        std::unique_ptr<pqxx::connection> conn_;
    };

    ConnectionPool(std::string url, std::size_t size, std::chrono::milliseconds timeout);

    /// Blocks until a connection is free. Throws NoConnection on timeout or connect failure.
    /// Never call this while holding a Lease: if every holder waits for a second connection,
    /// none of them can continue.
    Lease acquire();

private:
    void release(std::unique_ptr<pqxx::connection> conn) noexcept;

    const std::string url_;
    const std::chrono::milliseconds timeout_;
    std::mutex mutex_;
    std::condition_variable available_;
    std::vector<std::unique_ptr<pqxx::connection>> slots_;  // null = not connected
};
