#include "redis_inventory.hpp"

#include <array>
#include <stdexcept>

namespace {

// KEYS: 1 = free count, 2 = reservations (user -> end time in ms), 3 = buyers
// ARGV: 1 = user, 2 = duration in ms
// The clock is always the Redis server's, so app servers need not agree on the time.

constexpr auto kReserve = R"(
    if redis.call('EXISTS', KEYS[1]) == 0 then return -2 end
    local t = redis.call('TIME')
    local now = t[1] * 1000 + math.floor(t[2] / 1000)
    local expired = redis.call('ZREMRANGEBYSCORE', KEYS[2], '-inf', now)
    if expired > 0 then redis.call('INCRBY', KEYS[1], expired) end

    if redis.call('SISMEMBER', KEYS[3], ARGV[1]) == 1 then return -1 end
    local ends = redis.call('ZSCORE', KEYS[2], ARGV[1])
    if ends then return ends - now end
    if tonumber(redis.call('GET', KEYS[1])) <= 0 then return 0 end
    redis.call('DECR', KEYS[1])
    redis.call('ZADD', KEYS[2], now + ARGV[2], ARGV[1])
    return tonumber(ARGV[2]))";

constexpr auto kExtend = R"(
    if redis.call('SISMEMBER', KEYS[3], ARGV[1]) == 1 then return -1 end
    local t = redis.call('TIME')
    local now = t[1] * 1000 + math.floor(t[2] / 1000)
    local ends = redis.call('ZSCORE', KEYS[2], ARGV[1])
    if not ends or tonumber(ends) <= now then return 0 end
    redis.call('ZADD', KEYS[2], 'GT', now + ARGV[2], ARGV[1])
    return 1)";

// If the reservation expired and was put back on sale, take that ticket off sale again.
constexpr auto kMarkBought = R"(
    local reserved = redis.call('ZREM', KEYS[2], ARGV[1])
    if redis.call('SADD', KEYS[3], ARGV[1]) == 1 and reserved == 0 then
        redis.call('DECR', KEYS[1])
    end
    return 0)";

// With every ticket sold, free = capacity - sold - reserved = -reserved. Going negative is
// right: each leftover reservation adds 1 back when it ends, bringing the count to 0.
constexpr auto kMarkSoldOut = R"(
    redis.call('ZREM', KEYS[2], ARGV[1])
    redis.call('SET', KEYS[1], -redis.call('ZCARD', KEYS[2]))
    return 0)";

/// The {id} hash tag keeps all keys in one Redis Cluster slot, as the scripts require.
std::array<std::string, 3> keys(long long event_id) {
    const auto prefix = "event:{" + std::to_string(event_id) + "}:";
    return {prefix + "available", prefix + "reservations", prefix + "buyers"};
}

}  // namespace

void RedisInventory::create(long long event_id, int capacity) {
    redis_.set(keys(event_id)[0], std::to_string(capacity));
}

void RedisInventory::remove(long long event_id) {
    const auto k = keys(event_id);
    redis_.del(k.begin(), k.end());
}

RedisInventory::Reservation RedisInventory::reserve(long long event_id, const std::string& user_id,
                                                    std::chrono::milliseconds hold) {
    switch (const auto result = run(kReserve, event_id, user_id, hold)) {
        // Fail closed: a missing count means Redis lost its data, not that we sold out.
        case -2: throw std::runtime_error("no Redis inventory for event " + std::to_string(event_id));
        case -1: return {Outcome::AlreadyBought};
        case 0: return {Outcome::SoldOut};
        default: return {Outcome::Reserved, std::chrono::milliseconds(result)};
    }
}

RedisInventory::Outcome RedisInventory::extend(long long event_id, const std::string& user_id,
                                               std::chrono::milliseconds minimum) {
    switch (run(kExtend, event_id, user_id, minimum)) {
        case -1: return Outcome::AlreadyBought;
        case 0: return Outcome::Expired;
        default: return Outcome::Reserved;
    }
}

void RedisInventory::mark_bought(long long event_id, const std::string& user_id) {
    try {
        run(kMarkBought, event_id, user_id);
    } catch (const sw::redis::Error&) {
        // See the header: safe to ignore.
    }
}

void RedisInventory::mark_sold_out(long long event_id, const std::string& user_id) {
    run(kMarkSoldOut, event_id, user_id);
}

long long RedisInventory::run(const char* script, long long event_id, const std::string& user_id,
                              std::chrono::milliseconds duration) {
    const auto k = keys(event_id);
    const std::array<std::string, 2> args{user_id, std::to_string(duration.count())};
    return redis_.eval<long long>(script, k.begin(), k.end(), args.begin(), args.end());
}
