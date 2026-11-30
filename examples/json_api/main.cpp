// A small JSON REST API: an in-memory list of notes.
//
//   json_api [port=8080]
//   curl -i http://127.0.0.1:8080/api/notes
//   curl -i -H 'Content-Type: application/json' -d '{"title":"buy milk"}'
//   http://127.0.0.1:8080/api/notes curl -i -X PUT -H 'Content-Type: application/json' -d
//   '{"done":true}' http://127.0.0.1:8080/api/notes/1 curl -i -X DELETE
//   http://127.0.0.1:8080/api/notes/1
//
// Shows: route parameters, strict JSON parsing (hs::utils::parseJson), JSON output
// (JsonWriter escapes everything), status codes (201 + Location, 204, 400, 404, 415),
// and shared state guarded by a mutex: handlers run on several I/O threads at once.

#include "hs/http/server.hpp"
#include "hs/networking/endpoint.hpp"
#include "hs/routing/router.hpp"
#include "hs/utils/json.hpp"
#include "hs/utils/json_value.hpp"

#include "example_support.hpp"
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace {

using hs::http::Request;
using hs::http::Response;
using hs::http::StatusCode;

struct Note {
    std::string title;
    bool done = false;
};

constexpr std::size_t kMaxTitle = 200;

class NoteStore {
public:
    std::uint64_t add(Note n) {
        const std::scoped_lock lock(mutex_);
        notes_.emplace(++lastId_, std::move(n));
        return lastId_;
    }
    std::optional<Note> get(std::uint64_t id) const {
        const std::scoped_lock lock(mutex_);
        const auto it = notes_.find(id);
        return it == notes_.end() ? std::nullopt : std::optional(it->second);
    }
    template <class Fn>
    bool update(std::uint64_t id, Fn&& fn) {
        const std::scoped_lock lock(mutex_);
        const auto it = notes_.find(id);
        if (it == notes_.end()) return false;
        std::forward<Fn>(fn)(it->second);
        return true;
    }
    bool remove(std::uint64_t id) {
        const std::scoped_lock lock(mutex_);
        return notes_.erase(id) == 1;
    }
    std::map<std::uint64_t, Note> all() const {
        const std::scoped_lock lock(mutex_);
        return notes_;
    }

private:
    mutable std::mutex mutex_;
    std::map<std::uint64_t, Note> notes_;
    std::uint64_t lastId_ = 0;
};

void writeNote(hs::utils::JsonWriter& w, std::uint64_t id, const Note& n) {
    w.beginObject()
        .key("id")
        .value(id)
        .key("title")
        .value(n.title)
        .key("done")
        .value(n.done)
        .endObject();
}

void error(Response& res, StatusCode status, std::string_view message) {
    hs::utils::JsonWriter w;
    w.beginObject().key("error").value(message).endObject();
    res.setStatus(status);
    res.setJson(w.str());
}

// "/api/notes/42" -> 42. Digits only, no sign, no leading zeros, no overflow.
std::optional<std::uint64_t> parseId(std::string_view s) {
    if (s.empty() || s.size() > 15 || (s.size() > 1 && s.front() == '0')) return std::nullopt;
    std::uint64_t id = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') return std::nullopt;
        id = (id * 10) + static_cast<std::uint64_t>(c - '0');
    }
    return id == 0 ? std::nullopt : std::optional(id);
}

// The request's JSON object, or nullopt after answering with the error.
std::optional<hs::utils::JsonValue> jsonBody(const Request& req, Response& res) {
    const auto type = req.headers.get("content-type").value_or("");
    if (!type.starts_with("application/json")) {
        error(res, StatusCode::UnsupportedMediaType, "send Content-Type: application/json");
        return std::nullopt;
    }
    std::string why;
    auto value = hs::utils::parseJson(req.body, {}, &why);
    if (!value || value->object() == nullptr) {
        error(res, StatusCode::BadRequest,
              value ? "expected a JSON object" : "invalid JSON: " + why);
        return std::nullopt;
    }
    return value;
}

// Reads "title" (required or optional) and "done" (optional) with type checks.
bool readFields(const hs::utils::JsonValue& body, Response& res, bool titleRequired,
                std::optional<std::string>& title, std::optional<bool>& done) {
    if (const auto* t = body.find("title")) {
        if (t->string() == nullptr || t->string()->empty() || t->string()->size() > kMaxTitle) {
            error(res, StatusCode::BadRequest, "title must be a string of 1 to 200 characters");
            return false;
        }
        title = *t->string();
    } else if (titleRequired) {
        error(res, StatusCode::BadRequest, "title is required");
        return false;
    }
    if (const auto* d = body.find("done")) {
        if (d->boolean() == nullptr) {
            error(res, StatusCode::BadRequest, "done must be true or false");
            return false;
        }
        done = *d->boolean();
    }
    return true;
}

hs::routing::Router makeRouter(NoteStore& store) {
    hs::routing::Router r;

    r.get("/api/notes", [&store](Request&, Response& res) {
        hs::utils::JsonWriter w;
        w.beginArray();
        for (const auto& [id, note] : store.all()) writeNote(w, id, note);
        w.endArray();
        res.setJson(w.str());
    });

    r.post("/api/notes", [&store](Request& req, Response& res) {
        const auto body = jsonBody(req, res);
        if (!body) return;
        std::optional<std::string> title;
        std::optional<bool> done;
        if (!readFields(*body, res, /*titleRequired=*/true, title, done)) return;
        const Note note{*title, done.value_or(false)};
        const std::uint64_t id = store.add(note);
        hs::utils::JsonWriter w;
        writeNote(w, id, note);
        res.setStatus(StatusCode::Created);
        res.setHeader("Location", "/api/notes/" + std::to_string(id));
        res.setJson(w.str());
    });

    r.get("/api/notes/:id", [&store](Request& req, Response& res) {
        const auto id = parseId(req.param("id").value_or(""));
        const auto note = id ? store.get(*id) : std::nullopt;
        if (!note) {
            error(res, StatusCode::NotFound, "no such note");
            return;
        }
        hs::utils::JsonWriter w;
        writeNote(w, *id, *note);
        res.setJson(w.str());
    });

    r.put("/api/notes/:id", [&store](Request& req, Response& res) {
        const auto id = parseId(req.param("id").value_or(""));
        if (!id || !store.get(*id)) {
            error(res, StatusCode::NotFound, "no such note");
            return;
        }
        const auto body = jsonBody(req, res);
        if (!body) return;
        std::optional<std::string> title;
        std::optional<bool> done;
        if (!readFields(*body, res, /*titleRequired=*/false, title, done)) return;
        Note updated;
        const bool found = store.update(*id, [&](Note& n) {
            if (title) n.title = *title;
            if (done) n.done = *done;
            updated = n;
        });
        if (!found) {
            error(res, StatusCode::NotFound, "no such note");
            return;
        }  // deleted meanwhile
        hs::utils::JsonWriter w;
        writeNote(w, *id, updated);
        res.setJson(w.str());
    });

    r.del("/api/notes/:id", [&store](Request& req, Response& res) {
        const auto id = parseId(req.param("id").value_or(""));
        if (!id || !store.remove(*id)) {
            error(res, StatusCode::NotFound, "no such note");
            return;
        }
        res.setStatus(StatusCode::NoContent);
    });
    return r;
}

}  // namespace

int main(int argc, char** argv) {
    std::uint16_t port = 8080;
    if (argc > 1 && !hs::examples::parseNumber(argv[1], port)) {
        std::cerr << "usage: json_api [port]\n";
        return EXIT_FAILURE;
    }
    hs::examples::prepareShutdownSignal();

    NoteStore store;  // outlives the router, which outlives the server
    const hs::routing::Router router = makeRouter(store);

    hs::http::HttpServerOptions options;
    options.tcp.bind = {"127.0.0.1", port};
    options.limits.maxBodySize = std::size_t{16} * 1024;  // notes are small; larger bodies get 413
    hs::http::HttpServer server(options, router.handler());
    try {
        server.start();
    } catch (const std::system_error& e) {
        std::cerr << "error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "listening on http://" << hs::net::toString(server.localEndpoint()) << '\n'
              << std::flush;

    hs::examples::waitForShutdownSignal();
    server.stop();
    return EXIT_SUCCESS;
}
