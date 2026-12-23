// Step 10 公开 API 示例：最小同步日志
// 构建后使用公开头路径：编译命令示例见 README.md（-std=c++23 -I<prefix>/include）
#include <ink_log/log.hpp>

int main()
{
    auto log =
        ink_log::sync("minimal-sync",
                      {ink_log::console()},
                      ink_log::SyncOptions {.level = LogLevel::info,
                                            .pattern = ink_log::PatternPreset::minimal_pattern});

    LOG_INFO(log, "minimal sync log: {}", 42);
    log.info("method-style API: {}", "hello");
    log.flush();
    return 0;
}
