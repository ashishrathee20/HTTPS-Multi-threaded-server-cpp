#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace hs::http {

// An ordered list of header fields with case-insensitive name lookup.
//
// A flat vector with linear search: requests are capped at a few dozen fields
// (ParserLimits::maxHeaderCount), and at that size a scan over contiguous memory
// beats a hash map. Order and duplicates are kept exactly as received, because the
// framing checks need to see repeated fields (two Content-Length lines, for example).
class Headers {
public:
    struct Field {
        std::string name;
        std::string value;
    };

    /// Appends a field, keeping any existing ones with the same name.
    void add(std::string name, std::string value);
    /// Replaces every field named `name` with a single one.
    void set(std::string_view name, std::string value);
    /// Removes every field named `name`; returns how many were removed.
    std::size_t remove(std::string_view name);

    /// The first value for `name`.
    [[nodiscard]] std::optional<std::string_view> get(std::string_view name) const;
    [[nodiscard]] std::vector<std::string_view> getAll(std::string_view name) const;
    [[nodiscard]] bool contains(std::string_view name) const;
    [[nodiscard]] std::size_t count(std::string_view name) const;

    /// True if any `name` field contains `token` in its comma-separated list,
    /// compared case-insensitively ("Connection: keep-alive, Close" has "close").
    [[nodiscard]] bool hasToken(std::string_view name, std::string_view token) const;

    [[nodiscard]] std::size_t size() const noexcept { return fields_.size(); }
    [[nodiscard]] bool empty() const noexcept { return fields_.empty(); }
    [[nodiscard]] auto begin() const noexcept { return fields_.begin(); }
    [[nodiscard]] auto end() const noexcept { return fields_.end(); }
    void clear() noexcept { fields_.clear(); }

private:
    std::vector<Field> fields_;
};

}  // namespace hs::http
