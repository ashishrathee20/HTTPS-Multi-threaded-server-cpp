#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace hs::security {

struct RateLimit {
    double capacity = 10;           // burst: requests allowed at once
    double refillPerSecond = 1;     // sustained rate
    std::size_t maxKeys = 100'000;  // memory bound across all keys
};

// Token-bucket rate limiting keyed by a string (client address, username, ...).
//
// Each key has a bucket of `capacity` tokens that refills continuously at
// `refillPerSecond`; a request spends tokens and is refused when the bucket is short.
// Thread-safe: keys are spread over 16 independently locked shards.
//
// Memory is bounded by `maxKeys`. When a shard is full, buckets that have refilled
// completely are dropped first (forgetting them changes nothing), then the least
// recently used. It never refuses a newcomer for lack of room: that would let an
// attacker cycling through addresses lock everyone else out. The trade-off is that a
// very large flood of distinct keys weakens limiting for old keys, never availability.
class RateLimiter {
public:
    using Clock = std::chrono::steady_clock;

    struct Decision {
        bool allowed = false;
        std::chrono::seconds retryAfter{0};  // when refused: until enough tokens exist (>= 1 s)
        double remaining = 0;                // tokens left after this decision
    };

    /// `now` is injectable so tests can control time.
    explicit RateLimiter(RateLimit limit, std::function<Clock::time_point()> now = Clock::now);

    /// Spends `cost` tokens from `key`'s bucket if it has them.
    Decision take(std::string_view key, double cost = 1.0);

    /// Forgets `key` (e.g. after a successful login, clear its failure budget).
    void reset(std::string_view key);

    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] const RateLimit& limit() const noexcept { return limit_; }

private:
    struct Bucket {
        double tokens = 0;
        Clock::time_point updated{};
    };
    struct Shard {
        mutable std::mutex mutex;
        std::unordered_map<std::string, Bucket> buckets;
    };
    static constexpr std::size_t kShards = 16;

    Shard& shardFor(std::string_view key);
    void makeRoom(Shard& shard, Clock::time_point now) const;
    [[nodiscard]] double refilled(const Bucket& b, Clock::time_point now) const;

    RateLimit limit_;
    std::function<Clock::time_point()> now_;
    std::array<Shard, kShards> shards_;
};

}  // namespace hs::security
