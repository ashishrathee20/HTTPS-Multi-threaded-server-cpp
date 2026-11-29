#include "hs/security/rate_limiter.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace hs::security {

RateLimiter::RateLimiter(RateLimit limit, std::function<Clock::time_point()> now)
    : limit_(limit), now_(std::move(now)) {
    if (!(limit_.capacity > 0) || !(limit_.refillPerSecond > 0) || limit_.maxKeys < kShards) {
        throw std::invalid_argument("RateLimit needs capacity > 0, refill > 0 and maxKeys >= 16");
    }
}

RateLimiter::Shard& RateLimiter::shardFor(std::string_view key) {
    return shards_.at(std::hash<std::string_view>{}(key) % kShards);
}

double RateLimiter::refilled(const Bucket& b, Clock::time_point now) const {
    const std::chrono::duration<double> elapsed = now - b.updated;
    return std::min(limit_.capacity,
                    b.tokens + (std::max(0.0, elapsed.count()) * limit_.refillPerSecond));
}

void RateLimiter::makeRoom(Shard& shard, Clock::time_point now) const {
    const std::size_t perShard = limit_.maxKeys / kShards;
    if (shard.buckets.size() < perShard) return;
    // Full buckets carry no information: forgetting them is free.
    std::erase_if(shard.buckets,
                  [&](const auto& kv) { return refilled(kv.second, now) >= limit_.capacity; });
    if (shard.buckets.size() < perShard) return;
    const auto oldest = std::ranges::min_element(shard.buckets, [](const auto& a, const auto& b) {
        return a.second.updated < b.second.updated;
    });
    if (oldest != shard.buckets.end()) shard.buckets.erase(oldest);  // never erase end()
}

RateLimiter::Decision RateLimiter::take(std::string_view key, double cost) {
    const Clock::time_point now = now_();
    Shard& shard = shardFor(key);
    const std::scoped_lock lock(shard.mutex);

    auto it = shard.buckets.find(std::string(key));
    if (it == shard.buckets.end()) {
        makeRoom(shard, now);
        it = shard.buckets.emplace(std::string(key), Bucket{limit_.capacity, now}).first;
    }
    Bucket& b = it->second;
    b.tokens = refilled(b, now);
    b.updated = now;

    Decision d;
    if (b.tokens >= cost) {
        b.tokens -= cost;
        d.allowed = true;
    } else {
        const double wait = (cost - b.tokens) / limit_.refillPerSecond;
        d.retryAfter =
            std::chrono::seconds(std::max<long long>(1, static_cast<long long>(std::ceil(wait))));
    }
    d.remaining = b.tokens;
    return d;
}

void RateLimiter::reset(std::string_view key) {
    Shard& shard = shardFor(key);
    const std::scoped_lock lock(shard.mutex);
    shard.buckets.erase(std::string(key));
}

std::size_t RateLimiter::size() const {
    std::size_t total = 0;
    for (const Shard& s : shards_) {
        const std::scoped_lock lock(s.mutex);
        total += s.buckets.size();
    }
    return total;
}

}  // namespace hs::security
