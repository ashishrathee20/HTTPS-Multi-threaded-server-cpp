#pragma once

// Publishes a server's and a cache's own counters as scrape-time metrics.

#include "hs/cache/lru_cache.hpp"
#include "hs/http/server.hpp"
#include "hs/monitoring/metrics.hpp"

#include <functional>
#include <string>

namespace hs::monitoring {

/// hs_connections_*, hs_http_*_total (parse errors, timeouts, 503s, handler and stream
/// errors) and hs_worker_* gauges, read from `server` at scrape time. The server must
/// outlive the registry's use.
void registerServerMetrics(Registry& registry, const http::HttpServer& server);

/// <prefix>_hits_total, _misses_total, _evictions_total, _expirations_total, _entries
/// and _bytes, read from `stats` at scrape time.
void registerCacheMetrics(Registry& registry, const std::string& prefix,
                          std::function<cache::CacheStats()> stats);

}  // namespace hs::monitoring
