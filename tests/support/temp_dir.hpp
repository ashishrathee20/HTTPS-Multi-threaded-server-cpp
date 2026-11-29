#pragma once

// A uniquely named scratch directory for filesystem tests, removed on destruction.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace hs::test {

class TempDir {
public:
    TempDir() {
        static std::atomic<unsigned> counter{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("hs-test-" + std::to_string(stamp) + "-" + std::to_string(counter++));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);  // best effort
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    TempDir(TempDir&&) = delete;
    TempDir& operator=(TempDir&&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    /// Writes `content` to `relative` (creating parent directories); returns the full path.
    std::filesystem::path write(const std::filesystem::path& relative,
                                std::string_view content) const {
        const auto full = path_ / relative;
        std::filesystem::create_directories(full.parent_path());
        std::ofstream out(full, std::ios::binary);
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!out) throw std::runtime_error("TempDir::write failed");
        return full;
    }

    std::filesystem::path mkdir(const std::filesystem::path& relative) const {
        const auto full = path_ / relative;
        std::filesystem::create_directories(full);
        return full;
    }

private:
    std::filesystem::path path_;
};

/// Creates a symlink, or returns false where that's not permitted (Windows without
/// Developer Mode or admin rights), so callers can GTEST_SKIP().
inline bool tryCreateSymlink(const std::filesystem::path& target, const std::filesystem::path& link,
                             bool directory) {
    std::error_code ec;
    if (directory) {
        std::filesystem::create_directory_symlink(target, link, ec);
    } else {
        std::filesystem::create_symlink(target, link, ec);
    }
    return !ec;
}

}  // namespace hs::test
