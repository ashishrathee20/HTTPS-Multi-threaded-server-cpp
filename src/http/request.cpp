#include "hs/http/request.hpp"

#include "hs/utils/strings.hpp"

namespace hs::http {

Method parseMethod(std::string_view token) noexcept {
    if (token == "GET") return Method::Get;
    if (token == "HEAD") return Method::Head;
    if (token == "POST") return Method::Post;
    if (token == "PUT") return Method::Put;
    if (token == "DELETE") return Method::Delete;
    if (token == "OPTIONS") return Method::Options;
    if (token == "PATCH") return Method::Patch;
    if (token == "CONNECT") return Method::Connect;
    if (token == "TRACE") return Method::Trace;
    return Method::Other;
}

bool Request::keepAlive() const {
    if (headers.hasToken("connection", "close")) return false;
    if (version == Version{1, 0}) return headers.hasToken("connection", "keep-alive");
    return true;
}

std::optional<std::vector<std::pair<std::string, std::string>>> parseQuery(std::string_view query) {
    std::vector<std::pair<std::string, std::string>> out;
    while (!query.empty()) {
        const std::size_t amp = query.find('&');
        const std::string_view pair = query.substr(0, amp);
        if (!pair.empty()) {
            const std::size_t eq = pair.find('=');
            auto key = utils::formDecode(pair.substr(0, eq));
            auto value = eq == std::string_view::npos ? std::optional<std::string>(std::string())
                                                      : utils::formDecode(pair.substr(eq + 1));
            if (!key || !value) return std::nullopt;
            out.emplace_back(std::move(*key), std::move(*value));
        }
        if (amp == std::string_view::npos) break;
        query.remove_prefix(amp + 1);
    }
    return out;
}

}  // namespace hs::http
