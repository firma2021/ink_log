#pragma once

#include "common.hpp"
#include "format.hpp"
#include "stream_io.hpp"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <string>
#include <utility>
#ifdef INK_LOG_ROTATING_TEST_HOOKS
namespace ink_log_rotating_test_hook
{
inline std::atomic<int> fail_next_open_count {0};

inline bool consume_open_failure() noexcept
{
    int expected = fail_next_open_count.load(std::memory_order_relaxed);
    while (expected > 0)
    {
        if (fail_next_open_count.compare_exchange_weak(expected,
                                                       expected - 1,
                                                       std::memory_order_relaxed,
                                                       std::memory_order_relaxed))
        {
            return true;
        }
    }
    return false;
}

inline void fail_next_open_once() noexcept
{
    fail_next_open_count.store(1, std::memory_order_relaxed);
}

inline void clear() noexcept { fail_next_open_count.store(0, std::memory_order_relaxed); }
} // namespace ink_log_rotating_test_hook
#endif

// ==========================================
// RotatingFileSink：按大小和日期轮转的文件 Sink
// ==========================================
class RotatingFileSink
{
public:
    struct Config
    {
        std::size_t max_file_size = 100 * 1024 * 1024;   // 100 MB, 0 = 不限大小
        std::size_t max_backup_files = 10;               // 0 = 不限备份数
        std::chrono::milliseconds flush_interval {3000}; // 0 = 每次 write 后 flush
    };

    explicit RotatingFileSink(const char* path, Config cfg) : base_path(path), config(cfg)
    { init(); }

    explicit RotatingFileSink(const char* path) : base_path(path), config(Config {}) { init(); }

    explicit RotatingFileSink(const std::filesystem::path& path, Config config)
        : RotatingFileSink(path.string().c_str(), config)
    {}

    explicit RotatingFileSink(const std::filesystem::path& path)
        : RotatingFileSink(path.string().c_str())
    {}

    ~RotatingFileSink()
    {
        if (file) { std::fclose(file); }
    }

    RotatingFileSink(const RotatingFileSink&) = delete;
    RotatingFileSink& operator=(const RotatingFileSink&) = delete;

    RotatingFileSink(RotatingFileSink&& other) noexcept
        : base_path(std::move(other.base_path)),
          current_path(std::move(other.current_path)),
          config(other.config),
          file(std::exchange(other.file, nullptr)),
          written(other.written),
          log_day(other.log_day),
          last_flush(other.last_flush),
          rotation_index(other.rotation_index)
    {}

    RotatingFileSink& operator=(RotatingFileSink&& other) noexcept
    {
        if (this != &other)
        {
            if (file) { std::fclose(file); }
            base_path = std::move(other.base_path);
            current_path = std::move(other.current_path);
            config = other.config;
            file = std::exchange(other.file, nullptr);
            written = other.written;
            log_day = other.log_day;
            last_flush = other.last_flush;
            rotation_index = other.rotation_index;
        }
        return *this;
    }

    // 编译期版本
    template <LogLevel Level>
    void write(const FormattedMsg& msg, ErrorHandler const& error_handler)
    { write_impl(msg, error_handler); }

    // 异步消费端重载（编译期 Level 对 RotatingFileSink 无额外优化，实现相同）
    void write(const FormattedMsg& msg, ErrorHandler const& error_handler)
    { write_impl(msg, error_handler); }

    void flush(ErrorHandler const& error_handler) noexcept
    {
        if (file) { flush_stream_unlocked(file, error_handler); }
    }

    void sync(ErrorHandler const& error_handler) noexcept
    {
        if (file)
        {
            flush_stream_unlocked(file, error_handler);
            sync_file_stream(file, error_handler);
        }
    }

    [[nodiscard]] const std::filesystem::path& current_file_path() const noexcept
    { return current_path; }

private:
    void write_impl(const FormattedMsg& msg, ErrorHandler const& error_handler)
    {
        const auto now = std::chrono::system_clock::now();
        const auto len = static_cast<std::size_t>(msg.total_len);

        // 按本地日期轮转（非 UTC）
        const auto local_now = std::chrono::floor<std::chrono::days>(
            std::chrono::zoned_time {std::chrono::current_zone(), now}.get_local_time());
        if (local_now != log_day)
        {
            log_day = local_now;
            rotation_index = 1;
            rotate(now);
        }
        else if (config.max_file_size > 0 && written + len > config.max_file_size)
        {
            ++rotation_index;
            rotate(now);
        }

        // RotatingFileSink 独占 FILE*，使用无锁写入（来自 Chronicle）
        write_stream_unlocked(msg.buf, 1, len, file, error_handler);
        written += len;

        // flush_interval == 0：每次 write 后自动 flush；> 0：按时间间隔自动 flush。
        if (config.flush_interval.count() == 0 || now - last_flush >= config.flush_interval)
        {
            flush_stream_unlocked(file, error_handler);
            last_flush = now;
        }
    }

    void rotate(std::chrono::system_clock::time_point tp)
    {
        if (file)
        {
            std::fclose(file);
            file = nullptr;
        }

        // 删除超出上限的备份
        if (config.max_backup_files > 0)
        {
            std::error_code ec;
            std::filesystem::remove(backup_path(config.max_backup_files), ec);
        }

        // 从高到低依次后移：backup.(i-1) → backup.i
        // 必须从高到低，否则低号备份被覆盖后高号无法迁移
        for (std::size_t i = config.max_backup_files; i > 1; --i)
        {
            std::error_code ec;
            std::filesystem::rename(backup_path(i - 1), backup_path(i), ec);
        }

        // 当前文件 → backup.1
        if (std::filesystem::exists(current_path))
        {
            std::error_code ec;
            std::filesystem::rename(current_path, backup_path(1), ec);
        }

        open_file(tp);
    }

    FILE* open_append(const std::filesystem::path& path) noexcept
    {
#ifdef INK_LOG_ROTATING_TEST_HOOKS
        if (ink_log_rotating_test_hook::consume_open_failure())
        {
            errno = EACCES;
            return nullptr;
        }
#endif
        return std::fopen(path.string().c_str(), "ab");
    }

    void open_file(std::chrono::system_clock::time_point tp)
    {
        auto p = generate_filename(rotation_index);

        // 如果文件已存在且未满，追加
        if (std::filesystem::exists(p))
        {
            const auto existing_size = std::filesystem::file_size(p);
            if (config.max_file_size == 0 || existing_size + 1024 < config.max_file_size)
            {
                current_path = p;
                file = open_append(current_path);
                if (file)
                {
                    written = existing_size;
                    last_flush = tp;
                    return;
                }
            }
            // 文件已满，继续尝试下一个索引
            ++rotation_index;
            p = generate_filename(rotation_index);
        }

        // 循环查找可用的文件索引（替代递归，避免栈溢出）
        while (std::filesystem::exists(p))
        {
            const auto existing_size = std::filesystem::file_size(p);
            if (config.max_file_size == 0 || existing_size + 1024 < config.max_file_size)
            {
                current_path = p;
                file = open_append(current_path);
                if (file)
                {
                    written = existing_size;
                    last_flush = tp;
                    return;
                }
            }
            ++rotation_index;
            p = generate_filename(rotation_index);
        }

        current_path = p;
        file = open_append(current_path);
        if (!file)
        {
            throw LogError {std::string {"RotatingFileSink: failed to open file '"} +
                            current_path.string() + "' errno: " + std::to_string(errno) +
                            " error: " + std::strerror(errno)};
        }
        written = 0;
        last_flush = tp;
    }

    void init()
    {
        if (!base_path.has_filename())
        {
            throw LogError {"RotatingFileSink: path must include a filename"};
        }
        if (!base_path.is_absolute()) { base_path = std::filesystem::absolute(base_path); }

        const auto dir = base_path.parent_path();
        if (!dir.empty() && !std::filesystem::exists(dir))
        {
            std::filesystem::create_directories(dir);
        }

        const auto now = std::chrono::system_clock::now();
        // 使用本地日期（非 UTC），符合用户直觉
        log_day = std::chrono::floor<std::chrono::days>(
            std::chrono::zoned_time {std::chrono::current_zone(), now}.get_local_time());
        rotation_index = 1;
        open_file(now);
    }

    // 生成当前日志文件名：{stem}-{index}{ext}
    [[nodiscard]] std::filesystem::path generate_filename(std::size_t index) const
    {
        auto p = base_path.parent_path();
        p /= std::format("{}-{}{}",
                         base_path.stem().string(),
                         index,
                         base_path.extension().string());
        return p;
    }

    // 生成备份文件名：与 generate_filename 格式一致
    [[nodiscard]] std::filesystem::path backup_path(std::size_t index) const
    { return generate_filename(index); }

    std::filesystem::path base_path;
    std::filesystem::path current_path;
    Config config;
    FILE* file = nullptr;
    std::size_t written = 0;
    std::chrono::local_days log_day {};
    std::chrono::system_clock::time_point last_flush;
    std::size_t rotation_index = 0;
};
