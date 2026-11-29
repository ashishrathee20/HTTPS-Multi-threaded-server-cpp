#include "hs/monitoring/server_metrics.hpp"

#include <memory>
#include <utility>

namespace hs::monitoring {

void registerServerMetrics(Registry& registry, const http::HttpServer& server) {
    const auto* s = &server;
    const auto conn = [s] { return s->connectionStats(); };
    const auto http = [s] { return s->stats(); };
    using T = MetricType;
    registry.callback("hs_connections_active", "Open connections", T::Gauge,
                      [conn] { return static_cast<double>(conn().active); });
    registry.callback("hs_connections_accepted_total", "Connections accepted", T::Counter,
                      [conn] { return static_cast<double>(conn().accepted); });
    registry.callback("hs_connections_rejected_total",
                      "Connections refused (limits, descriptor exhaustion)", T::Counter,
                      [conn] { return static_cast<double>(conn().rejected); });
    registry.callback("hs_http_parse_errors_total", "Requests rejected as malformed", T::Counter,
                      [http] { return static_cast<double>(http().parseErrors); });
    registry.callback("hs_http_timeouts_total", "Requests answered 408", T::Counter,
                      [http] { return static_cast<double>(http().timeouts); });
    registry.callback("hs_http_rejected_busy_total", "Requests answered 503 (worker queue full)",
                      T::Counter, [http] { return static_cast<double>(http().rejectedBusy); });
    registry.callback("hs_http_handler_errors_total", "Handlers that threw (answered 500)",
                      T::Counter, [http] { return static_cast<double>(http().handlerErrors); });
    registry.callback("hs_http_stream_errors_total", "Streamed bodies cut short", T::Counter,
                      [http] { return static_cast<double>(http().streamErrors); });
    registry.callback("hs_worker_queue_depth", "Requests waiting for a worker", T::Gauge,
                      [http] { return static_cast<double>(http().workerQueueDepth); });
    registry.callback("hs_workers_busy", "Workers running a handler", T::Gauge,
                      [http] { return static_cast<double>(http().busyWorkers); });
}

void registerCacheMetrics(Registry& registry, const std::string& prefix,
                          std::function<cache::CacheStats()> stats) {
    auto fn = std::make_shared<std::function<cache::CacheStats()>>(std::move(stats));
    using T = MetricType;
    registry.callback(prefix + "_hits_total", "Cache hits", T::Counter,
                      [fn] { return static_cast<double>((*fn)().hits); });
    registry.callback(prefix + "_misses_total", "Cache misses", T::Counter,
                      [fn] { return static_cast<double>((*fn)().misses); });
    registry.callback(prefix + "_evictions_total", "Entries evicted for space", T::Counter,
                      [fn] { return static_cast<double>((*fn)().evictions); });
    registry.callback(prefix + "_expirations_total", "Entries expired by TTL", T::Counter,
                      [fn] { return static_cast<double>((*fn)().expirations); });
    registry.callback(prefix + "_entries", "Entries held", T::Gauge,
                      [fn] { return static_cast<double>((*fn)().entries); });
    registry.callback(prefix + "_bytes", "Bytes held", T::Gauge,
                      [fn] { return static_cast<double>((*fn)().bytes); });
}

}  // namespace hs::monitoring
