#pragma once

// The routes both benchmark servers serve, so they run identical handler code.

#include "hs/filesystem/static_files.hpp"
#include "hs/http/request.hpp"
#include "hs/http/response.hpp"
#include "hs/middleware/middleware.hpp"
#include "hs/monitoring/metrics.hpp"
#include "hs/routing/router.hpp"

#include <string>

namespace hs::bench {

/// `metrics` non-null: add the production metrics middleware (counter, latency
/// histogram, in-flight gauge per request), to measure what it costs.
inline routing::Router makeRouter(const std::string& staticDir, bool cache,
                                  monitoring::Registry* metrics = nullptr) {
    routing::Router router;
    if (metrics != nullptr) router.use(middleware::httpMetrics(*metrics));
    router.get("/plaintext", [](http::Request&, http::Response& res) {
        res.setHeader("Content-Type", "text/plain");
        res.setBody("Hello, World!");
    });
    filesystem::StaticFilesOptions files{.root = staticDir};
    if (cache) files.cache = filesystem::makeFileCache();
    router.get("/static/*path", filesystem::staticFiles(files));
    return router;
}

}  // namespace hs::bench
