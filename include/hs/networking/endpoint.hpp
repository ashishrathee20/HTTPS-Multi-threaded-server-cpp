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

/// The client's address for accounting (limits, logs): the host part, with an
/// IPv4-mapped IPv6 address ("::ffff:1.2.3.4", as a dual-stack listener reports IPv4
/// clients) reduced to plain "1.2.3.4", so one client never counts as two.
[[nodiscard]] std::string clientAddress(const Endpoint& peer);

}  // namespace hs::net
