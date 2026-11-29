#pragma once

// A thread-safe, sharded LRU cache with a byte budget and an optional TTL.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hs::cache {

struct CacheOptions {
    std::size_t maxBytes = std::size_t{64} * 1024 * 1024;  // across all shards
    std::size_t shards = 16;                               // independent locks
    std::chrono::milliseconds ttl{0};                      // 0: entries never expire
};

struct CacheStats {
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t evictions = 0;    // dropped to make room
    std::uint64_t expirations = 0;  // dropped because the TTL passed
    std::size_t entries = 0;
    std::size_t bytes = 0;
};

// Least-recently-used eviction bounded by *bytes*, not entry count: for a cache of
// files or responses, an entry limit alone can still exhaust memory.
//
// Keys are spread over shards with their own mutex, so concurrent readers of
// different keys rarely contend. Each shard owns maxBytes / shards of the budget;
// an entry larger than that is never stored (so one huge item can't flush the cache).
// get() returns a copy of the value: store std::shared_ptr<const T> for large values,
// so a hit copies a pointer, not the data.
template <class K, class V, class Hash = std::hash<K>>
class LruCache {
public:
    using Clock = std::chrono::steady_clock;
    using SizeOf = std::function<std::size_t(const K&, const V&)>;

    LruCache(CacheOptions options, SizeOf sizeOf,
             std::function<Clock::time_point()> now = Clock::now)
        : options_(options), sizeOf_(std::move(sizeOf)), now_(std::move(now)) {
        if (options_.shards == 0 || options_.maxBytes < options_.shards || !sizeOf_) {
            throw std::invalid_argument(
                "LruCache: need shards > 0, maxBytes >= shards and a size function");
        }
        shards_.reserve(options_.shards);
        for (std::size_t i = 0; i < options_.shards; ++i)
            shards_.push_back(std::make_unique<Shard>());
    }

    /// The value for `key`, refreshing its recency; nullopt if absent or expired.
    std::optional<V> get(const K& key) {
        Shard& s = shardFor(key);
        const std::scoped_lock lock(s.mutex);
        const auto it = s.index.find(key);
        if (it == s.index.end()) {
            misses_.fetch_add(1, std::memory_order_relaxed);
            return std::nullopt;
        }
        if (expired(*it->second)) {
            removeLocked(s, it->second);
            expirations_.fetch_add(1, std::memory_order_relaxed);
            misses_.fetch_add(1, std::memory_order_relaxed);
            return std::nullopt;
        }
        s.lru.splice(s.lru.begin(), s.lru, it->second);  // most recently used to the front
        hits_.fetch_add(1, std::memory_order_relaxed);
        return it->second->value;
    }

    /// Inserts or replaces. Returns false (and stores nothing) if the entry alone
    /// exceeds a shard's budget.
    bool put(K key, V value) {
        const std::size_t bytes = sizeOf_(key, value);
        if (bytes > shardBudget()) return false;
        Shard& s = shardFor(key);
        const std::scoped_lock lock(s.mutex);
        if (const auto it = s.index.find(key); it != s.index.end()) removeLocked(s, it->second);
        while (!s.lru.empty() && s.bytes + bytes > shardBudget()) {
            removeLocked(s, std::prev(s.lru.end()));  // least recently used
            evictions_.fetch_add(1, std::memory_order_relaxed);
        }
        const auto expires =
            options_.ttl.count() > 0 ? now_() + options_.ttl : Clock::time_point::max();
        s.lru.push_front(Entry{key, std::move(value), bytes, expires});
        s.index.emplace(std::move(key), s.lru.begin());
        s.bytes += bytes;
        return true;
    }

    bool erase(const K& key) {
        Shard& s = shardFor(key);
        const std::scoped_lock lock(s.mutex);
        const auto it = s.index.find(key);
        if (it == s.index.end()) return false;
        removeLocked(s, it->second);
        return true;
    }

    void clear() {
        for (auto& s : shards_) {
            const std::scoped_lock lock(s->mutex);
            s->lru.clear();
            s->index.clear();
            s->bytes = 0;
        }
    }

    [[nodiscard]] CacheStats stats() const {
        CacheStats st;
        st.hits = hits_.load(std::memory_order_relaxed);
        st.misses = misses_.load(std::memory_order_relaxed);
        st.evictions = evictions_.load(std::memory_order_relaxed);
        st.expirations = expirations_.load(std::memory_order_relaxed);
        for (const auto& s : shards_) {
            const std::scoped_lock lock(s->mutex);
            st.entries += s->lru.size();
            st.bytes += s->bytes;
        }
        return st;
    }

private:
    struct Entry {
        K key;
        V value;
        std::size_t bytes = 0;
        Clock::time_point expires{};
    };
    using List = std::list<Entry>;
    struct Shard {
        mutable std::mutex mutex;
        List lru;  // front = most recently used
        std::unordered_map<K, typename List::iterator, Hash> index;
        std::size_t bytes = 0;
    };

    [[nodiscard]] std::size_t shardBudget() const noexcept {
        return options_.maxBytes / options_.shards;
    }
    Shard& shardFor(const K& key) { return *shards_[Hash{}(key) % shards_.size()]; }
    [[nodiscard]] bool expired(const Entry& e) const { return e.expires <= now_(); }

    static void removeLocked(Shard& s, typename List::iterator it) {
        s.bytes -= it->bytes;
        s.index.erase(it->key);
        s.lru.erase(it);
    }

    CacheOptions options_;
    SizeOf sizeOf_;
    std::function<Clock::time_point()> now_;
    std::vector<std::unique_ptr<Shard>> shards_;
    std::atomic<std::uint64_t> hits_{0};
    std::atomic<std::uint64_t> misses_{0};
    std::atomic<std::uint64_t> evictions_{0};
    std::atomic<std::uint64_t> expirations_{0};
};

}  // namespace hs::cache
