#include "hs/http/headers.hpp"

#include "hs/utils/strings.hpp"

#include <algorithm>
#include <utility>

namespace hs::http {

using utils::iequals;

void Headers::add(std::string name, std::string value) {
    fields_.push_back({std::move(name), std::move(value)});
}

void Headers::set(std::string_view name, std::string value) {
    remove(name);
    fields_.push_back({std::string(name), std::move(value)});
}

std::size_t Headers::remove(std::string_view name) {
    return std::erase_if(fields_, [&](const Field& f) { return iequals(f.name, name); });
}

std::optional<std::string_view> Headers::get(std::string_view name) const {
    const auto it =
        std::ranges::find_if(fields_, [&](const Field& f) { return iequals(f.name, name); });
    if (it == fields_.end()) return std::nullopt;
    return std::string_view(it->value);
}

std::vector<std::string_view> Headers::getAll(std::string_view name) const {
    std::vector<std::string_view> out;
    for (const Field& f : fields_) {
        if (iequals(f.name, name)) out.emplace_back(f.value);
    }
    return out;
}

bool Headers::contains(std::string_view name) const {
    return get(name).has_value();
}

std::size_t Headers::count(std::string_view name) const {
    return static_cast<std::size_t>(
        std::ranges::count_if(fields_, [&](const Field& f) { return iequals(f.name, name); }));
}

bool Headers::hasToken(std::string_view name, std::string_view token) const {
    for (const Field& f : fields_) {
        if (!iequals(f.name, name)) continue;
        std::string_view list = f.value;
        while (!list.empty()) {
            const std::size_t comma = list.find(',');
            const std::string_view item = utils::trimOws(list.substr(0, comma));
            if (iequals(item, token)) return true;
            if (comma == std::string_view::npos) break;
            list.remove_prefix(comma + 1);
        }
    }
    return false;
}

}  // namespace hs::http
