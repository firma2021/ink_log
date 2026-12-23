// Step 10 公开 API 示例：最小异步日志（默认后台线程 + Drop 队列）
#include <ink_log/log.hpp>

int main()
{
    ink_log::AsyncOptions options {};
    options.pattern = ink_log::PatternPreset::minimal_pattern;
    auto log = ink_log::async("minimal-async", {ink_log::console()}, options);

    LOG_INFO(log, "minimal async log: {}", 42);
    log.info("method-style async API: {}", "hello");

    // flush：等待此前提交的消息被消费并刷新 Sink 用户态缓冲（不保证 fsync）
    log.flush();
    return 0;
}
