#pragma once

// HTML pages and static assets. Everything is CSP-compatible: no inline <script>, no
// style="" attributes, and the scripts insert untrusted text with textContent only.

#include <optional>
#include <string>
#include <string_view>

namespace fileshare {

struct Asset {
    std::string_view content;
    std::string_view contentType;
};

/// "app.css", "login.js", "dashboard.js", "holiday.js".
[[nodiscard]] std::optional<Asset> asset(std::string_view name);

/// The login form, with the per-visit CSRF token in a hidden field.
[[nodiscard]] std::string loginPage(std::string_view csrfToken);
[[nodiscard]] std::string dashboardPage();
[[nodiscard]] std::string holidayPage();

}  // namespace fileshare
