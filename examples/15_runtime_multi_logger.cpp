// Step 10 公开 API 示例：显式 Runtime + 多个 Logger 共享后端与不可变 Sink 集合
#include <ink_log/log.hpp>

#include <filesystem>
#include <system_error>

int main()
{
    const auto path = std::filesystem::temp_directory_path() / "ink_log_step10_multi.log";
    std::error_code ec;
    std::filesystem::remove(path, ec);

    ink_log::AsyncOptions options {};
    options.queue_capacity = 64 * 1024;
    options.overflow = ink_log::Overflow::drop;
    options.pattern = ink_log::PatternPreset::minimal_pattern;

    // Runtime 构造时固定 Sink 集合并绑定 RuntimeSink；之后不能增删/替换。
    ink_log::Runtime runtime(options,
                             {ink_log::console(), ink_log::file(path, FileSink::Mode::Trunc)});

    auto app_log = runtime.async_logger("app");
    auto audit_log = runtime.async_logger("audit");

    LOG_INFO(app_log, "service started");
    LOG_INFO(audit_log, "audit record {}", 1);
    LOG_WARN(app_log, "slow request: {} ms", 120);

    runtime.flush(); // 等待两个 Logger 提交的消息消费并刷新 Sink
    runtime.sync();  // 更强持久化：flush + Sink::sync（文件为 fsync/_commit）
    runtime.stop();  // 幂等停止；影响同一 Runtime 的所有 Logger 句柄

    std::filesystem::remove(path, ec);
    return 0;
}
