// Step 10 公开 API 示例：文件与控制台多 Sink（多路写出同一渲染结果）
#include <ink_log/log.hpp>

#include <filesystem>
#include <system_error>

int main()
{
    const auto path = std::filesystem::temp_directory_path() / "ink_log_step10_multi_sink.log";
    std::error_code ec;
    std::filesystem::remove(path, ec);

    ink_log::AsyncOptions options {};
    options.pattern = ink_log::PatternPreset::minimal_pattern;

    auto log = ink_log::async("multi-sink",
                              {ink_log::console(), ink_log::file(path, FileSink::Mode::Trunc)},
                              options);

    LOG_INFO(log, "written to console and file");
    LOG_WARN(log, "warning with value={}", 7);
    log.flush();
    log.sync();

    std::filesystem::remove(path, ec);
    return 0;
}
