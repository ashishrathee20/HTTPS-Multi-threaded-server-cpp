#include "hs/http/response.hpp"

#include "hs/utils/strings.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <stdexcept>
#include <utility>

namespace hs::http {

namespace {

bool isFramingHeader(std::string_view name) {
    return utils::iequals(name, "content-length") || utils::iequals(name, "transfer-encoding") ||
           utils::iequals(name, "connection");
}

void validateField(std::string_view name, std::string_view value) {
    if (!utils::isToken(name)) throw std::invalid_argument("invalid header name");
    if (isFramingHeader(name)) {
        throw std::invalid_argument("framing headers are set by the server");
    }
    const bool clean = std::ranges::all_of(value, [](char ch) {
        const auto c = static_cast<unsigned char>(ch);
        return c == '\t' || (c >= 0x20 && c != 0x7F);
    });
    if (!clean) throw std::invalid_argument("invalid character in header value");
}

}  // namespace

Response::Response(StatusCode status, std::string body, std::string_view contentType)
    : status_(status), body_(std::move(body)) {
    if (!contentType.empty()) setHeader("Content-Type", contentType);
}

void Response::setHeader(std::string_view name, std::string_view value) {
    validateField(name, value);
    headers_.set(name, std::string(value));
}

void Response::addHeader(std::string_view name, std::string_view value) {
    validateField(name, value);
    headers_.add(std::string(name), std::string(value));
}

BodyFraming framingFor(const Response& response, bool http10Client) {
    const auto& source = response.bodySource();
    if (!source || source->size().has_value()) return BodyFraming::Length;
    return http10Client ? BodyFraming::UntilClose : BodyFraming::Chunked;
}

std::string serialize(const Response& response, const SerializeOptions& options) {
    const StatusCode status = response.status();
    const bool bodyAllowed = statusAllowsBody(status);
    const bool sendBody = bodyAllowed && !options.headRequest && !response.bodySource();
    const BodyFraming framing = framingFor(response, options.http10Client);

    std::string out;
    out.reserve(256 + (sendBody ? response.body().size() : 0));
    out += "HTTP/1.1 ";
    out += std::to_string(toInt(status));
    out += ' ';
    out += reasonPhrase(status);
    out += "\r\n";

    if (!options.date.empty() && !response.headers().contains("date")) {
        out += "Date: ";
        out += options.date;
        out += "\r\n";
    }
    for (const auto& f : response.headers()) {
        out += f.name;
        out += ": ";
        out += f.value;
        out += "\r\n";
    }
    // A HEAD response carries the Content-Length the GET would have (RFC 9110 §9.3.2).
    if (bodyAllowed) {
        if (framing == BodyFraming::Chunked) {
            out += "Transfer-Encoding: chunked\r\n";
        } else if (framing == BodyFraming::Length) {
            const auto& source = response.bodySource();
            out += "Content-Length: ";
            out += std::to_string(source ? source->size().value_or(0) : response.body().size());
            out += "\r\n";
        }
    }
    const bool untilClose = bodyAllowed && framing == BodyFraming::UntilClose;
    if (!options.keepAlive || response.closeRequested() || untilClose) {
        out += "Connection: close\r\n";
    } else if (options.http10Client) {
        out += "Connection: keep-alive\r\n";
    }
    out += "\r\n";
    if (sendBody) out += response.body();
    return out;
}

std::string httpDate(std::chrono::system_clock::time_point t) {
    static constexpr std::array<const char*, 7> kDays = {"Sun", "Mon", "Tue", "Wed",
                                                         "Thu", "Fri", "Sat"};
    static constexpr std::array<const char*, 12> kMonths = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

    // Civil-from-days on the proleptic Gregorian calendar: thread-safe and
    // locale-independent, unlike gmtime() + strftime().
    using namespace std::chrono;
    const auto secs = floor<seconds>(t);
    const auto day = floor<days>(secs);
    const year_month_day ymd{day};
    const hh_mm_ss hms{secs - day};
    const weekday wd{day};

    std::array<char, 32> buf{};
    const int n = std::snprintf(
        buf.data(), buf.size(), "%s, %02u %s %04d %02d:%02d:%02d GMT", kDays.at(wd.c_encoding()),
        static_cast<unsigned>(ymd.day()), kMonths.at(static_cast<unsigned>(ymd.month()) - 1),
        static_cast<int>(ymd.year()), static_cast<int>(hms.hours().count()),
        static_cast<int>(hms.minutes().count()), static_cast<int>(hms.seconds().count()));
    return {buf.data(), static_cast<std::size_t>(std::max(n, 0))};
}

}  // namespace hs::http
