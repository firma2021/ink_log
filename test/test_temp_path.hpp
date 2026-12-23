#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace ink_log_test
{

class TempRegistry
{
public:
    void add(const std::filesystem::path& dir)
    {
        const std::lock_guard lk(mutex_);
        dirs_.push_back(dir);
    }
    ~TempRegistry()
    {
        std::error_code ec;
        for (const auto& dir : dirs_) { std::filesystem::remove_all(dir, ec); }
    }
private:
    std::mutex mutex_;
    std::vector<std::filesystem::path> dirs_;
};

inline TempRegistry& temp_registry()
{
    static TempRegistry registry;
    return registry;
}

inline std::filesystem::path unique_temp_dir(std::string_view tag)
{
    static std::atomic<unsigned long long> counter {0};
    const auto stamp = static_cast<unsigned long long>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto seq = counter.fetch_add(1, std::memory_order_relaxed);
    std::error_code ec;
    auto base = std::filesystem::temp_directory_path(ec);
    if (ec || base.empty()) { base = std::filesystem::current_path(ec); }
    const auto dir = base / (std::string {"ink_log_test_"} + std::string {tag} + "_" +
                             std::to_string(stamp) + "_" + std::to_string(seq));
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    temp_registry().add(dir);
    return dir;
}

inline std::string unique_temp_path(std::string_view tag, std::string_view filename = "file")
{
    const auto dir = unique_temp_dir(tag);
    return (dir / std::filesystem::path {std::string {filename}}).string();
}

inline void cleanup_temp_path(const std::string& path)
{
    if (path.empty()) { return; }
    std::error_code ec;
    const auto p = std::filesystem::path {path};
    const auto parent = p.parent_path();
    if (parent.filename().string().starts_with("ink_log_test_"))
    {
        std::filesystem::remove_all(parent, ec);
    }
    else
    {
        std::filesystem::remove_all(p, ec);
    }
}

inline std::filesystem::path trailing_separator_temp_path()
{
    std::error_code ec;
    auto base = std::filesystem::temp_directory_path(ec);
    if (ec || base.empty()) { base = std::filesystem::current_path(ec); }
    return std::filesystem::path {base.string() +
                                  std::string(1, std::filesystem::path::preferred_separator)};
}

} // namespace ink_log_test
