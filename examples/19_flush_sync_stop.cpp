// Step 10 公开 API 示例：flush、sync、stop 的区别
#include <ink_log/log.hpp>

#include <filesystem>
#include <system_error>

int main()
{
    const auto path = std::filesystem::temp_directory_path() / "ink_log_step10_lifecycle.log";
    std::error_code ec;
    std::filesystem::remove(path, ec);

    ink_log::AsyncOptions options {};
    options.pattern = ink_log::PatternPreset::minimal_pattern;
    auto log = ink_log::async("lifecycle", {ink_log::file(path, FileSink::Mode::Trunc)}, options);

    LOG_INFO(log, "before flush");
    log.flush();     // 等待消息被消费 + flush 用户态缓冲；不保证断电持久化
    LOG_INFO(log, "before sync");
    log.sync();      // flush + Sink::sync（FileSink 为 flush + fsync/_commit）

    auto copy = log; // 复制 Logger 句柄：共享同一 RuntimeState/Backend/Sink
    LOG_INFO(log, "before stop");
    copy.stop();     // 幂等停止共享 Runtime：排空/刷新，后续提交 no-op；新 Logger 创建失败
    LOG_INFO(log, "after stop is a no-op");

    // 每个 Logger 句柄析构不停止共享 Runtime；最后一个句柄/RuntimeState 释放时回收。
    log.flush();
    log.sync();

    std::filesystem::remove(path, ec);
    return 0;
}
