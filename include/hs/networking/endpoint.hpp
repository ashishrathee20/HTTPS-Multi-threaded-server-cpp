#pragma once

#include <cstdint>
#include <string>

namespace hs::net {

/// A host/port pair.
///
/// `host` is a numeric IPv4/IPv6 address ("127.0.0.1", "::1") or a resolvable name.
/// When listening, an empty host means "all interfaces".
struct Endpoint {
    std::string host;
    std::uint16_t port = 0;

    bool operator==(const Endpoint&) const = default;
};

/// Human-readable form: "127.0.0.1:8080", "[::1]:8080", "*:8080".
[[nodiscard]] std::string toString(const Endpoint& endpoint);

}  // namespace hs::net
