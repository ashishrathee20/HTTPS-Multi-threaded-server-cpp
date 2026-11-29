#include "hs/routing/router.hpp"

#include "hs/utils/strings.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <stdexcept>
#include <utility>

namespace hs::routing {

using http::StatusCode;

namespace {

using Params = std::vector<std::pair<std::string, std::string>>;

// "/a/b/" -> {"a", "b", ""};  "/" -> {}.  Assumes a leading '/'.
std::vector<std::string_view> splitSegments(std::string_view path) {
    std::vector<std::string_view> out;
    if (path.size() <= 1) return out;
    path.remove_prefix(1);
    for (;;) {
        const std::size_t slash = path.find('/');
        out.push_back(path.substr(0, slash));
        if (slash == std::string_view::npos) break;
        path.remove_prefix(slash + 1);
    }
    return out;
}

bool isValidParamName(std::string_view name) {
    return !name.empty() && std::ranges::all_of(name, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_';
    });
}

// The order methods are listed in an Allow header.
constexpr std::array kAllowOrder = {Method::Get,   Method::Head,   Method::Post,   Method::Put,
                                    Method::Patch, Method::Delete, Method::Options};

std::string_view methodName(Method m) {
    switch (m) {
        case Method::Get:
            return "GET";
        case Method::Head:
            return "HEAD";
        case Method::Post:
            return "POST";
        case Method::Put:
            return "PUT";
        case Method::Patch:
            return "PATCH";
        case Method::Delete:
            return "DELETE";
        case Method::Options:
            return "OPTIONS";
        case Method::Connect:
            return "CONNECT";
        case Method::Trace:
            return "TRACE";
        case Method::Other:
            break;
    }
    return "OTHER";
}

}  // namespace

struct Router::Node {
    std::map<std::string, std::unique_ptr<Node>, std::less<>> statics;
    std::unique_ptr<Node> param;
    std::string paramName;
    std::unique_ptr<Node> wildcard;  // terminal: matches the rest of the path
    std::string wildcardName;
    std::map<Method, Handler> handlers;
};

Router::Router() : root_(std::make_unique<Node>()) {}
Router::~Router() = default;
Router::Router(Router&&) noexcept = default;
Router& Router::operator=(Router&&) noexcept = default;

Router& Router::add(Method method, std::string_view pattern, Handler handler) {
    if (pattern.empty() || pattern.front() != '/') {
        throw std::invalid_argument("route pattern must start with '/': " + std::string(pattern));
    }
    if (!handler) throw std::invalid_argument("route handler is empty");
    if (method == Method::Other || method == Method::Connect || method == Method::Trace) {
        throw std::invalid_argument("cannot route this method");
    }

    const auto segments = splitSegments(pattern);
    Node* node = root_.get();
    for (std::size_t i = 0; i < segments.size(); ++i) {
        const std::string_view seg = segments[i];
        if (!seg.empty() && seg.front() == ':') {
            const std::string_view name = seg.substr(1);
            if (!isValidParamName(name)) {
                throw std::invalid_argument("invalid parameter name in " + std::string(pattern));
            }
            if (node->param && node->paramName != name) {
                throw std::invalid_argument("parameter ':" + std::string(name) +
                                            "' conflicts with ':" + node->paramName +
                                            "' at the same position");
            }
            if (!node->param) {
                node->param = std::make_unique<Node>();
                node->paramName = name;
            }
            node = node->param.get();
        } else if (!seg.empty() && seg.front() == '*') {
            if (i + 1 != segments.size()) {
                throw std::invalid_argument("wildcard must be the last segment: " +
                                            std::string(pattern));
            }
            const std::string_view name = seg.substr(1);
            if (!name.empty() && !isValidParamName(name)) {
                throw std::invalid_argument("invalid wildcard name in " + std::string(pattern));
            }
            if (node->wildcard && node->wildcardName != name) {
                throw std::invalid_argument("wildcard name conflicts at the same position");
            }
            if (!node->wildcard) {
                node->wildcard = std::make_unique<Node>();
                node->wildcardName = name;
            }
            node = node->wildcard.get();
        } else {
            auto it = node->statics.find(seg);
            if (it == node->statics.end()) {
                it = node->statics.emplace(std::string(seg), std::make_unique<Node>()).first;
            }
            node = it->second.get();
        }
    }
    if (!node->handlers.emplace(method, std::move(handler)).second) {
        throw std::invalid_argument("duplicate route: " + std::string(methodName(method)) + " " +
                                    std::string(pattern));
    }
    return *this;
}

Router& Router::use(Middleware middleware) {
    if (!middleware) throw std::invalid_argument("middleware is empty");
    middleware_.push_back(std::move(middleware));
    return *this;
}

void Router::setNotFound(Handler handler) {
    notFound_ = std::move(handler);
}
void Router::setMethodNotAllowed(MethodNotAllowedHandler handler) {
    methodNotAllowed_ = std::move(handler);
}
void Router::setErrorHandler(ErrorHandler handler) {
    onError_ = std::move(handler);
}

std::function<void(Request&, Response&)> Router::handler() const {
    return [this](Request& req, Response& res) { handle(req, res); };
}

void Router::handle(Request& request, Response& response) const {
    // Each middleware gets a `next` that runs the rest of the chain exactly once.
    std::function<void(std::size_t)> step = [&](std::size_t i) {
        if (i == middleware_.size()) {
            dispatch(request, response);
            return;
        }
        bool called = false;
        const Next next = [&] {
            if (called) throw std::logic_error("middleware called next() twice");
            called = true;
            step(i + 1);
        };
        middleware_[i](request, response, next);
    };

    if (!onError_) {
        step(0);
        return;
    }
    try {
        step(0);
    } catch (...) {
        response = Response();  // don't leak a half-built response
        onError_(request, response, std::current_exception());
    }
}

void Router::dispatch(Request& request, Response& response) const {
    // Decode per segment so an encoded '/' stays inside its segment.
    // Both branches must be string_views: mixing "/" and std::string would make the
    // conditional produce a temporary std::string, leaving `raw` dangling.
    const std::string_view raw =
        request.rawPath.empty() ? std::string_view("/") : std::string_view(request.rawPath);
    std::vector<std::string> segments;
    for (const std::string_view seg : splitSegments(raw)) {
        auto decoded = utils::percentDecode(seg);
        if (!decoded) {
            response =
                Response(StatusCode::BadRequest, "invalid path\n", "text/plain; charset=utf-8");
            return;
        }
        segments.push_back(std::move(*decoded));
    }

    const Method method = request.methodId;
    const Node* chosen = nullptr;
    Params chosenParams;
    std::array<bool, kAllowOrder.size()> allowed{};

    auto accepts = [&](const Node& n) {
        return n.handlers.contains(method) ||
               (method == Method::Head && n.handlers.contains(Method::Get));
    };
    auto visit = [&](const Node& n, const Params& params) {
        for (std::size_t k = 0; k < kAllowOrder.size(); ++k) {
            if (n.handlers.contains(kAllowOrder[k])) allowed.at(k) = true;
        }
        if (!accepts(n)) return false;
        chosen = &n;
        chosenParams = params;
        return true;
    };

    // Depth-first in priority order: static, then parameter, then wildcard.
    Params params;
    std::function<bool(const Node&, std::size_t)> walk = [&](const Node& n, std::size_t i) {
        if (i == segments.size()) {
            if (!n.handlers.empty() && visit(n, params)) return true;
        } else {
            if (const auto it = n.statics.find(segments[i]); it != n.statics.end()) {
                if (walk(*it->second, i + 1)) return true;
            }
            if (n.param && !segments[i].empty()) {
                params.emplace_back(n.paramName, segments[i]);
                if (walk(*n.param, i + 1)) return true;
                params.pop_back();
            }
        }
        if (n.wildcard && !n.wildcard->handlers.empty()) {
            std::string rest;
            for (std::size_t k = i; k < segments.size(); ++k) {
                if (k > i) rest += '/';
                rest += segments[k];
            }
            params.emplace_back(n.wildcardName, std::move(rest));
            if (visit(*n.wildcard, params)) return true;
            params.pop_back();
        }
        return false;
    };
    walk(*root_, 0);

    if (chosen != nullptr) {
        request.params = std::move(chosenParams);
        const auto it = chosen->handlers.find(method);
        const Handler& h =
            it != chosen->handlers.end() ? it->second : chosen->handlers.at(Method::Get);
        h(request, response);
        return;
    }

    if (std::ranges::none_of(allowed, [](bool b) { return b; })) {
        if (notFound_) {
            notFound_(request, response);
        } else {
            response = Response(StatusCode::NotFound, "not found\n", "text/plain; charset=utf-8");
        }
        return;
    }

    // The path exists. GET implies HEAD; OPTIONS is always answered.
    allowed.at(1) = allowed.at(1) || allowed.at(0);
    allowed.at(6) = true;
    std::string allow;
    for (std::size_t k = 0; k < kAllowOrder.size(); ++k) {
        if (!allowed.at(k)) continue;
        if (!allow.empty()) allow += ", ";
        allow += methodName(kAllowOrder.at(k));
    }

    if (method == Method::Options) {
        response = Response(StatusCode::NoContent);
        response.setHeader("Allow", allow);
        return;
    }
    if (methodNotAllowed_) {
        methodNotAllowed_(request, response, allow);
        return;
    }
    response =
        Response(StatusCode::MethodNotAllowed, "method not allowed\n", "text/plain; charset=utf-8");
    response.setHeader("Allow", allow);
}

}  // namespace hs::routing
