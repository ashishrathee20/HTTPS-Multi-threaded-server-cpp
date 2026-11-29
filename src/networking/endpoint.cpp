#include "hs/networking/endpoint.hpp"

#include <string>

namespace hs::net {

std::string toString(const Endpoint& endpoint) {
    std::string out;
    if (endpoint.host.empty()) {
        out = "*";
    } else if (endpoint.host.find(':') != std::string::npos) {
        out = "[" + endpoint.host + "]";  // IPv6 literal
    } else {
        out = endpoint.host;
    }
    out += ':';
    out += std::to_string(endpoint.port);
    return out;
}

std::string clientAddress(const Endpoint& peer) {
    constexpr std::string_view kMapped = "::ffff:";
    std::string_view host = peer.host;
    if (host.size() > kMapped.size() && host.starts_with(kMapped) &&
        host.find('.') != std::string_view::npos) {
        host.remove_prefix(kMapped.size());
    }
    return std::string(host);
}

}  // namespace hs::net
