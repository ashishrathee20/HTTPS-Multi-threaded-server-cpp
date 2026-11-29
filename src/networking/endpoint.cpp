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

}  // namespace hs::net
