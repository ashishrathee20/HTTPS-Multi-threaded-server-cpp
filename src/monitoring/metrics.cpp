#include "hs/monitoring/metrics.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <stdexcept>
#include <utility>
#include <variant>

namespace hs::monitoring {

namespace {

bool isValidLabelName(std::string_view name) noexcept {
    if (name.empty() || name.starts_with("__")) return false;
    const auto ok = [](char c, bool first) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
               (!first && c >= '0' && c <= '9');
    };
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (!ok(name[i], i == 0)) return false;
    }
    return true;
}

// Prometheus number formatting: shortest round-trip, integers without ".0",
// and the spelled-out special values.
void appendNumber(std::string& out, double v) {
    if (std::isnan(v)) {
        out += "NaN";
    } else if (std::isinf(v)) {
        out += v > 0 ? "+Inf" : "-Inf";
    } else {
        std::array<char, 32> buf{};
        const auto [end, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), v);
        out.append(buf.data(), ec == std::errc{} ? end : buf.data());
    }
}

void appendLabels(std::string& out, const std::vector<std::string>& names,
                  const std::vector<std::string>& values, std::string_view extraName = {},
                  std::string_view extraValue = {}) {
    if (names.empty() && extraName.empty()) return;
    out += '{';
    bool first = true;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (!first) out += ',';
        first = false;
        out.append(names[i]).append("=\"").append(escapeLabelValue(values[i])).append("\"");
    }
    if (!extraName.empty()) {
        if (!first) out += ',';
        out.append(extraName).append("=\"").append(extraValue).append("\"");
    }
    out += '}';
}

void appendHistogram(std::string& out, const std::string& name, const Histogram& h,
                     const std::vector<std::string>& names,
                     const std::vector<std::string>& values) {
    const auto snap = h.snapshot();
    for (std::size_t i = 0; i <= snap.bounds.size(); ++i) {
        std::string le;
        if (i < snap.bounds.size()) {
            appendNumber(le, snap.bounds[i]);
        } else {
            le = "+Inf";
        }
        out.append(name).append("_bucket");
        appendLabels(out, names, values, "le", le);
        out.append(" ").append(std::to_string(snap.cumulative[i])).append("\n");
    }
    out.append(name).append("_sum");
    appendLabels(out, names, values);
    out += ' ';
    appendNumber(out, snap.sum);
    out += '\n';
    out.append(name).append("_count");
    appendLabels(out, names, values);
    out.append(" ").append(std::to_string(snap.count)).append("\n");
}

std::string_view typeName(MetricType t) {
    switch (t) {
        case MetricType::Counter:
            return "counter";
        case MetricType::Gauge:
            return "gauge";
        case MetricType::Histogram:
            return "histogram";
    }
    return "untyped";
}

}  // namespace

bool isValidMetricName(std::string_view name) noexcept {
    if (name.empty()) return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == ':' ||
                        (i > 0 && c >= '0' && c <= '9');
        if (!ok) return false;
    }
    return true;
}

std::string escapeLabelValue(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
        if (c == '\\') {
            out += "\\\\";
        } else if (c == '"') {
            out += "\\\"";
        } else if (c == '\n') {
            out += "\\n";
        } else {
            out += c;
        }
    }
    return out;
}

// ---- Histogram -----------------------------------------------------------------------------

Histogram::Histogram(std::vector<double> bounds) : bounds_(std::move(bounds)) {
    for (std::size_t i = 0; i < bounds_.size(); ++i) {
        if (!std::isfinite(bounds_[i]) || (i > 0 && !(bounds_[i] > bounds_[i - 1]))) {
            throw std::invalid_argument("histogram bounds must be finite and strictly increasing");
        }
    }
    buckets_ = std::vector<std::atomic<std::uint64_t>>(bounds_.size() + 1);
}

void Histogram::observe(double value) noexcept {
    // First bucket whose upper bound is >= value (Prometheus buckets are "le").
    const auto it = std::ranges::lower_bound(bounds_, value);
    const auto index = static_cast<std::size_t>(it - bounds_.begin());
    buckets_[index].fetch_add(1, std::memory_order_relaxed);
    sum_.fetch_add(value, std::memory_order_relaxed);
    count_.fetch_add(1, std::memory_order_relaxed);
}

Histogram::Snapshot Histogram::snapshot() const {
    Snapshot s;
    s.bounds = bounds_;
    std::uint64_t running = 0;
    for (std::size_t i = 0; i <= bounds_.size(); ++i) {
        running += buckets_[i].load(std::memory_order_relaxed);
        s.cumulative.push_back(running);
    }
    s.sum = sum_.load(std::memory_order_relaxed);
    s.count = running;  // consistent with the buckets, even mid-update
    return s;
}

std::vector<double> Histogram::latencyBuckets() {
    return {0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5, 5, 10};
}

// ---- Family ---------------------------------------------------------------------------------

template <class Metric>
Metric& Family<Metric>::with(const std::vector<std::string>& values) {
    if (values.size() != labelNames_.size())
        throw std::invalid_argument("label value count mismatch");
    const std::scoped_lock lock(mutex_);
    auto& slot = series_[values];
    if (!slot) slot = factory_();
    return *slot;
}

template <class Metric>
void Family<Metric>::forEach(
    const std::function<void(const std::vector<std::string>&, const Metric&)>& fn) const {
    const std::scoped_lock lock(mutex_);
    for (const auto& [values, metric] : series_) fn(values, *metric);
}

template class Family<Counter>;
template class Family<Histogram>;

// ---- Registry -------------------------------------------------------------------------------

struct Registry::Entry {
    std::string name;
    std::string help;
    MetricType type;
    std::variant<std::unique_ptr<Counter>, std::unique_ptr<Gauge>, std::unique_ptr<Histogram>,
                 std::unique_ptr<Family<Counter>>, std::unique_ptr<Family<Histogram>>,
                 std::function<double()>>
        metric;
};

Registry::Registry() = default;
Registry::~Registry() = default;

Registry::Entry& Registry::add(std::string name, std::string help, MetricType type) {
    if (!isValidMetricName(name)) throw std::invalid_argument("invalid metric name: " + name);
    if (help.find('\n') != std::string::npos)
        throw std::invalid_argument("metric help must be one line");
    const std::scoped_lock lock(mutex_);
    for (const auto& e : entries_) {
        if (e->name == name) throw std::invalid_argument("metric already registered: " + name);
    }
    entries_.push_back(std::make_unique<Entry>(Entry{std::move(name), std::move(help), type, {}}));
    return *entries_.back();
}

Counter& Registry::counter(std::string name, std::string help) {
    auto m = std::make_unique<Counter>();
    Counter& ref = *m;
    add(std::move(name), std::move(help), MetricType::Counter).metric = std::move(m);
    return ref;
}

Gauge& Registry::gauge(std::string name, std::string help) {
    auto m = std::make_unique<Gauge>();
    Gauge& ref = *m;
    add(std::move(name), std::move(help), MetricType::Gauge).metric = std::move(m);
    return ref;
}

Histogram& Registry::histogram(std::string name, std::string help, std::vector<double> bounds) {
    auto m = std::make_unique<Histogram>(std::move(bounds));
    Histogram& ref = *m;
    add(std::move(name), std::move(help), MetricType::Histogram).metric = std::move(m);
    return ref;
}

Family<Counter>& Registry::counterFamily(std::string name, std::string help,
                                         std::vector<std::string> labels) {
    for (const auto& l : labels) {
        if (!isValidLabelName(l)) throw std::invalid_argument("invalid label name: " + l);
    }
    auto m = std::make_unique<Family<Counter>>(std::move(labels),
                                               [] { return std::make_unique<Counter>(); });
    Family<Counter>& ref = *m;
    add(std::move(name), std::move(help), MetricType::Counter).metric = std::move(m);
    return ref;
}

Family<Histogram>& Registry::histogramFamily(std::string name, std::string help,
                                             std::vector<std::string> labels,
                                             std::vector<double> bounds) {
    for (const auto& l : labels) {
        if (!isValidLabelName(l) || l == "le")
            throw std::invalid_argument("invalid label name: " + l);
    }
    (void)Histogram(bounds);  // validate the bounds up front
    auto m = std::make_unique<Family<Histogram>>(std::move(labels), [bounds = std::move(bounds)] {
        return std::make_unique<Histogram>(bounds);
    });
    Family<Histogram>& ref = *m;
    add(std::move(name), std::move(help), MetricType::Histogram).metric = std::move(m);
    return ref;
}

void Registry::callback(std::string name, std::string help, MetricType type,
                        std::function<double()> fn) {
    if (!fn) throw std::invalid_argument("metric callback is empty");
    if (type == MetricType::Histogram)
        throw std::invalid_argument("a callback can't be a histogram");
    add(std::move(name), std::move(help), type).metric = std::move(fn);
}

std::string Registry::render() const {
    std::string out;
    const std::scoped_lock lock(mutex_);
    for (const auto& e : entries_) {
        out.append("# HELP ").append(e->name).append(" ");
        for (const char c : e->help) {  // HELP escapes only backslash and newline
            if (c == '\\') {
                out += "\\\\";
            } else {
                out += c;
            }
        }
        out.append("\n# TYPE ").append(e->name).append(" ").append(typeName(e->type)).append("\n");

        const std::vector<std::string> none;
        if (const auto* c = std::get_if<std::unique_ptr<Counter>>(&e->metric)) {
            out.append(e->name).append(" ");
            appendNumber(out, (*c)->value());
            out += '\n';
        } else if (const auto* g = std::get_if<std::unique_ptr<Gauge>>(&e->metric)) {
            out.append(e->name).append(" ");
            appendNumber(out, (*g)->value());
            out += '\n';
        } else if (const auto* h = std::get_if<std::unique_ptr<Histogram>>(&e->metric)) {
            appendHistogram(out, e->name, **h, none, none);
        } else if (const auto* cf = std::get_if<std::unique_ptr<Family<Counter>>>(&e->metric)) {
            (*cf)->forEach([&](const std::vector<std::string>& values, const Counter& counter) {
                out.append(e->name);
                appendLabels(out, (*cf)->labelNames(), values);
                out += ' ';
                appendNumber(out, counter.value());
                out += '\n';
            });
        } else if (const auto* hf = std::get_if<std::unique_ptr<Family<Histogram>>>(&e->metric)) {
            (*hf)->forEach([&](const std::vector<std::string>& values, const Histogram& hist) {
                appendHistogram(out, e->name, hist, (*hf)->labelNames(), values);
            });
        } else if (const auto* fn = std::get_if<std::function<double()>>(&e->metric)) {
            out.append(e->name).append(" ");
            appendNumber(out, (*fn)());
            out += '\n';
        }
    }
    return out;
}

}  // namespace hs::monitoring
