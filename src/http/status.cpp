#include "hs/http/status.hpp"

namespace hs::http {

std::string_view reasonPhrase(StatusCode s) noexcept {
    switch (s) {
        case StatusCode::Continue:
            return "Continue";
        case StatusCode::Ok:
            return "OK";
        case StatusCode::Created:
            return "Created";
        case StatusCode::Accepted:
            return "Accepted";
        case StatusCode::NoContent:
            return "No Content";
        case StatusCode::PartialContent:
            return "Partial Content";
        case StatusCode::MovedPermanently:
            return "Moved Permanently";
        case StatusCode::Found:
            return "Found";
        case StatusCode::SeeOther:
            return "See Other";
        case StatusCode::NotModified:
            return "Not Modified";
        case StatusCode::TemporaryRedirect:
            return "Temporary Redirect";
        case StatusCode::PermanentRedirect:
            return "Permanent Redirect";
        case StatusCode::BadRequest:
            return "Bad Request";
        case StatusCode::Unauthorized:
            return "Unauthorized";
        case StatusCode::Forbidden:
            return "Forbidden";
        case StatusCode::NotFound:
            return "Not Found";
        case StatusCode::MethodNotAllowed:
            return "Method Not Allowed";
        case StatusCode::RequestTimeout:
            return "Request Timeout";
        case StatusCode::Conflict:
            return "Conflict";
        case StatusCode::LengthRequired:
            return "Length Required";
        case StatusCode::PayloadTooLarge:
            return "Content Too Large";
        case StatusCode::UriTooLong:
            return "URI Too Long";
        case StatusCode::UnsupportedMediaType:
            return "Unsupported Media Type";
        case StatusCode::RangeNotSatisfiable:
            return "Range Not Satisfiable";
        case StatusCode::ExpectationFailed:
            return "Expectation Failed";
        case StatusCode::TooManyRequests:
            return "Too Many Requests";
        case StatusCode::RequestHeaderFieldsTooLarge:
            return "Request Header Fields Too Large";
        case StatusCode::InternalServerError:
            return "Internal Server Error";
        case StatusCode::NotImplemented:
            return "Not Implemented";
        case StatusCode::BadGateway:
            return "Bad Gateway";
        case StatusCode::ServiceUnavailable:
            return "Service Unavailable";
        case StatusCode::HttpVersionNotSupported:
            return "HTTP Version Not Supported";
    }
    return "Unknown";
}

}  // namespace hs::http
