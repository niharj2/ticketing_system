#pragma once

#include <sw/redis++/redis++.h>

#include <chrono>
#include <string>

/// Counts tickets and reservations in Redis. Every method is one atomic step.
///
/// For each event Redis holds three things: how many tickets are free, who has reserved one
/// (and until when), and who has bought one. Redis decides who may try to buy; Postgres has
/// the final say on whether a ticket is sold.
class RedisInventory {
public:
    enum class Outcome { Reserved, SoldOut, AlreadyBought, Expired };

    struct Reservation {
        Outcome outcome;
        std::chrono::milliseconds remaining{0};  // set only when Reserved
    };

    explicit RedisInventory(sw::redis::Redis& redis) : redis_(redis) {}

    void create(long long event_id, int capacity);
    void remove(long long event_id);

    /// Reserves a ticket, first putting expired reservations back on sale. A user who already
    /// has a reservation keeps it, with its original end time.
    Reservation reserve(long long event_id, const std::string& user_id, std::chrono::milliseconds hold);

    /// Makes a live reservation last at least `minimum` from now.
    /// Returns Reserved, Expired or AlreadyBought.
    Outcome extend(long long event_id, const std::string& user_id, std::chrono::milliseconds minimum);

    /// Records that Postgres sold this user a ticket. Never throws for Redis errors: the sale has
    /// already happened, and a count left too high is corrected by mark_sold_out.
    void mark_bought(long long event_id, const std::string& user_id);

    /// Postgres has sold every ticket: drops this reservation and corrects the free count.
    void mark_sold_out(long long event_id, const std::string& user_id);

private:
    long long run(const char* script, long long event_id, const std::string& user_id,
                  std::chrono::milliseconds duration = {});

    sw::redis::Redis& redis_;
};
