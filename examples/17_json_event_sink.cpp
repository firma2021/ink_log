// Step 10 公开 API 示例：JsonEventSink（raw-record/event 元数据语义）
#include <ink_log/log.hpp>

#include <filesystem>
#include <system_error>

int main()
{
    const auto path = std::filesystem::temp_directory_path() / "ink_log_step10_event.jsonl";
    std::error_code ec;
    std::filesystem::remove(path, ec);

    ink_log::AsyncOptions options {};
    options.pattern = ink_log::PatternPreset::minimal_pattern;

    auto log =
        ink_log::async("json-event",
                       {ink_log::json_event(path.string().c_str(), JsonEventSink::Mode::Trunc)},
                       options);

    // 引号、换行、控制字符由 JsonEventSink 转义为合法单行 JSON。
    LOG_INFO(log, "user \"alice\"\nline2\tvalue={}", 42);
    log.flush();
    log.sync();

    std::filesystem::remove(path, ec);
    return 0;
}
