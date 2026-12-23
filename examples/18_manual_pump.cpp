// Step 10 公开 API 示例：ManualPump（不创建后台线程，由调用线程驱动）
#include <ink_log/log.hpp>

#include <filesystem>
#include <system_error>

int main()
{
    const auto path = std::filesystem::temp_directory_path() / "ink_log_step10_manual.log";
    std::error_code ec;
    std::filesystem::remove(path, ec);

    ink_log::AsyncOptions options {};
    options.manual_pump = true;
    options.pattern = ink_log::PatternPreset::minimal_pattern;

    auto log = ink_log::async("manual-pump", {ink_log::file(path, FileSink::Mode::Trunc)}, options);

    LOG_INFO(log, "manual message {}", 1);
    LOG_INFO(log, "manual message {}", 2);

    // poll() 消费当前可见消息：执行后端格式化并调用 Sink 写出，返回本轮是否有数据。
    while (log.poll()) {}

    // flush() 在 ManualPump 下排空剩余消息并刷新 Sink 用户态缓冲；sync() 再执行 Sink::sync。
    log.flush();
    log.sync();
    log.stop();

    std::filesystem::remove(path, ec);
    return 0;
}
