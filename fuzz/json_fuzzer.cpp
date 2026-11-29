// libFuzzer target for hs::utils::parseJson (Clang only: -DHS_BUILD_FUZZERS=ON).
//
// Besides memory safety under ASan/UBSan, it checks a round trip: anything the parser
// accepts is written back with JsonWriter and parsed again, and must come back equal.
// That ties the reader and the writer together: escaping, UTF-8 handling and number
// formatting all have to agree.

#include "hs/utils/json.hpp"
#include "hs/utils/json_value.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string_view>

namespace {

void write(hs::utils::JsonWriter& w, const hs::utils::JsonValue& v) {
    if (v.isNull()) {
        w.null();
    } else if (const bool* b = v.boolean()) {
        w.value(*b);
    } else if (const double* d = v.number()) {
        w.value(*d);
    } else if (const auto* s = v.string()) {
        w.value(*s);
    } else if (const auto* a = v.array()) {
        w.beginArray();
        for (const auto& item : *a) write(w, item);
        w.endArray();
    } else if (const auto* o = v.object()) {
        w.beginObject();
        for (const auto& [key, item] : *o) {
            w.key(key);
            write(w, item);
        }
        w.endObject();
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): libFuzzer hands us bytes
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    const auto first = hs::utils::parseJson(text, {.maxDepth = 32, .maxBytes = 1 << 16});
    if (!first) return 0;

    hs::utils::JsonWriter w;
    write(w, *first);
    const auto second = hs::utils::parseJson(w.str(), {.maxDepth = 32, .maxBytes = 1 << 20});
    if (!second || !(*second == *first)) std::abort();
    return 0;
}
