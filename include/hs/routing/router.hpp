#pragma once

#include "hs/http/request.hpp"
#include "hs/http/response.hpp"

#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace hs::routing {

using http::Method;
using http::Request;
using http::Response;

using Handler = std::function<void(Request&, Response&)>;
using Next = std::function<void()>;
/// Runs around everything after it: code before next() sees the request first, code
/// after next() sees the finished response. Not calling next() short-circuits.
using Middleware = std::function<void(Request&, Response&, const Next&)>;
using MethodNotAllowedHandler =
    std::function<void(Request&, Response&, std::string_view allowHeader)>;
using ErrorHandler = std::function<void(Request&, Response&, std::exception_ptr)>;

// Matches requests to handlers by method and path, through a middleware chain.
//
// Patterns are '/'-separated segments:
//   /users           static segment
//   /users/:id       parameter: one non-empty segment, available as req.param("id")
//   /files/*path     wildcard, last segment only: the rest of the path (may be empty)
//
// Matching works on the raw path one segment at a time and percent-decodes each
// segment separately, so "/files/a%2Fb" is the single segment "a/b", not two.
// When several patterns match, static beats parameter beats wildcard, with
// backtracking (GET /users/new can go to "/users/new" while GET /users/42 goes to
// "/users/:id"). The first match, in that order, that has a handler for the method wins.
//
// Built-in behaviour:
//   - no pattern matches                      -> 404 (setNotFound to customise)
//   - a pattern matches but not the method     -> 405 with an Allow header
//   - HEAD with no HEAD route                  -> the GET handler (the server drops the body)
//   - OPTIONS with no OPTIONS route            -> 204 with an Allow header
//   - a handler or middleware throws           -> the error handler if set, else rethrown
//     (HttpServer turns that into a 500 without exposing the message)
//
// Configure fully before serving; matching is then read-only and thread-safe.
class Router {
public:
    Router();
    ~Router();
    Router(Router&&) noexcept;
    Router& operator=(Router&&) noexcept;
    Router(const Router&) = delete;
    Router& operator=(const Router&) = delete;

    /// Throws std::invalid_argument for a malformed pattern, a duplicate route, or a
    /// parameter whose name conflicts with another route's at the same position.
    Router& add(Method method, std::string_view pattern, Handler handler);
    Router& get(std::string_view pattern, Handler h) {
        return add(Method::Get, pattern, std::move(h));
    }
    Router& post(std::string_view pattern, Handler h) {
        return add(Method::Post, pattern, std::move(h));
    }
    Router& put(std::string_view pattern, Handler h) {
        return add(Method::Put, pattern, std::move(h));
    }
    Router& patch(std::string_view pattern, Handler h) {
        return add(Method::Patch, pattern, std::move(h));
    }
    Router& del(std::string_view pattern, Handler h) {
        return add(Method::Delete, pattern, std::move(h));
    }

    /// Middleware runs in the order added, for every request (404s included).
    Router& use(Middleware middleware);

    void setNotFound(Handler handler);
    void setMethodNotAllowed(MethodNotAllowedHandler handler);
    void setErrorHandler(ErrorHandler handler);

    /// Runs the middleware chain and the matching handler.
    void handle(Request& request, Response& response) const;

    /// An HttpServer handler that calls handle(). The Router must outlive the server.
    [[nodiscard]] std::function<void(Request&, Response&)> handler() const;

private:
    struct Node;
    void dispatch(Request& request, Response& response) const;

    std::unique_ptr<Node> root_;
    std::vector<Middleware> middleware_;
    Handler notFound_;
    MethodNotAllowedHandler methodNotAllowed_;
    ErrorHandler onError_;
};

}  // namespace hs::routing
