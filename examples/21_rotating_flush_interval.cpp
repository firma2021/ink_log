// 0.2.0 公开 API 示例：RotatingFileSink 的 flush_interval 语义。
// flush_interval > 0 按时间间隔自动 flush；flush_interval == 0 每次 write 后自动 flush。
#include <ink_log/log.hpp>

#include <chrono>
#include <filesystem>
#include <system_error>

int main()
{
    const auto dir = std::filesystem::temp_directory_path() / "ink_log_example21";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    const auto base = dir / "service.log";

    RotatingFileSink::Config cfg;
    cfg.max_file_size = 1024 * 1024;
    cfg.max_backup_files = 3;
    cfg.flush_interval = std::chrono::milliseconds(0); // 每次 write 后自动 flush

    ink_log::AsyncOptions options {};
    options.pattern = ink_log::PatternPreset::minimal_pattern;
    options.manual_pump = true;

    {
        auto logger = ink_log::async(
            "rotating-flush-interval",
            {ink_log::rotating_file(base.string().c_str(), cfg)},
            options);
        LOG_INFO(logger, "flush_interval=0 flushes immediately after each write");
        while (logger.poll()) {} // poll 触发后端写出，Sink 在 write 后自动 flush
        logger.flush();
        logger.sync();
        logger.stop();
    }

    std::filesystem::remove_all(dir, ec);
    return 0;
}
