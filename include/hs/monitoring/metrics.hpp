#pragma once

// A small metrics registry rendered in the Prometheus text exposition format (0.0.4),
// so any Prometheus-compatible scraper can read GET /metrics.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace hs::monitoring {

class Counter {
public:
    void inc(double amount = 1.0) noexcept { value_.fetch_add(amount, std::memory_order_relaxed); }
    [[nodiscard]] double value() const noexcept { return value_.load(std::memory_order_relaxed); }

private:
    std::atomic<double> value_{0};
};

class Gauge {
public:
    void set(double v) noexcept { value_.store(v, std::memory_order_relaxed); }
    void inc(double amount = 1.0) noexcept { value_.fetch_add(amount, std::memory_order_relaxed); }
    void dec(double amount = 1.0) noexcept { value_.fetch_sub(amount, std::memory_order_relaxed); }
    [[nodiscard]] double value() const noexcept { return value_.load(std::memory_order_relaxed); }

private:
    std::atomic<double> value_{0};
};

class Histogram {
public:
    /// Upper bounds, strictly increasing; +Inf is implicit. Throws std::invalid_argument.
    explicit Histogram(std::vector<double> bounds);

    void observe(double value) noexcept;

    struct Snapshot {
        std::vector<double> bounds;
        std::vector<std::uint64_t> cumulative;  // per bound, then +Inf
        double sum = 0;
        std::uint64_t count = 0;
    };
    [[nodiscard]] Snapshot snapshot() const;

    /// Seconds-scale latency buckets: 5 ms ... 10 s.
    [[nodiscard]] static std::vector<double> latencyBuckets();

private:
    std::vector<double> bounds_;
    std::vector<std::atomic<std::uint64_t>> buckets_;  // non-cumulative, last = +Inf
    std::atomic<double> sum_{0};
    std::atomic<std::uint64_t> count_{0};
};

/// A metric with labels, e.g. requests by method and status. Label values are free
/// text (escaped on output); keep their number small, since each combination is a
/// separate time series.
template <class Metric>
class Family {
public:
    using Factory = std::function<std::unique_ptr<Metric>()>;
    Family(std::vector<std::string> labelNames, Factory factory)
        : labelNames_(std::move(labelNames)), factory_(std::move(factory)) {}

    /// The series for these label values (one per label name, in order). Throws
    /// std::invalid_argument on a count mismatch.
    Metric& with(const std::vector<std::string>& values);

    [[nodiscard]] const std::vector<std::string>& labelNames() const noexcept {
        return labelNames_;
    }
    /// Visits every series (sorted by label values) under the family's lock.
    void forEach(
        const std::function<void(const std::vector<std::string>&, const Metric&)>& fn) const;

private:
    std::vector<std::string> labelNames_;
    Factory factory_;
    mutable std::mutex mutex_;
    std::map<std::vector<std::string>, std::unique_ptr<Metric>> series_;
};

enum class MetricType { Counter, Gauge, Histogram };

class Registry {
public:
    Registry();
    ~Registry();  // defined where Entry is complete
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;
    Registry(Registry&&) = delete;
    Registry& operator=(Registry&&) = delete;

    // All of these throw std::invalid_argument for an invalid or already registered name.
    // The returned references stay valid for the registry's lifetime.
    Counter& counter(std::string name, std::string help);
    Gauge& gauge(std::string name, std::string help);
    Histogram& histogram(std::string name, std::string help, std::vector<double> bounds);
    Family<Counter>& counterFamily(std::string name, std::string help,
                                   std::vector<std::string> labels);
    Family<Histogram>& histogramFamily(std::string name, std::string help,
                                       std::vector<std::string> labels, std::vector<double> bounds);
    /// A value read when scraped (e.g. a server's active connections). `fn` must stay
    /// callable for the registry's lifetime and be thread-safe.
    void callback(std::string name, std::string help, MetricType type, std::function<double()> fn);

    /// The full exposition text, metrics in registration order.
    [[nodiscard]] std::string render() const;

private:
    struct Entry;
    Entry& add(std::string name, std::string help, MetricType type);

    mutable std::mutex mutex_;
    std::vector<std::unique_ptr<Entry>> entries_;
};

/// Content-Type of render() output.
inline constexpr std::string_view kPrometheusContentType =
    "text/plain; version=0.0.4; charset=utf-8";

/// [a-zA-Z_:][a-zA-Z0-9_:]*
[[nodiscard]] bool isValidMetricName(std::string_view name) noexcept;
/// Escapes a label value: backslash, double quote and newline.
[[nodiscard]] std::string escapeLabelValue(std::string_view value);

}  // namespace hs::monitoring
