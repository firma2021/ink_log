// ink_log 日志库 -- 示例：无宏接口（loguru 风格）
// 自动捕获 source_location，简洁优美
// 编译: g++ -std=c++23 -O2 examples/9_macro_free.cpp -o example_macro_free -lpthread

#include "log.hpp"

int main()
{
    // --- 同步管道无宏接口 ---
    auto sync = sync_logger<ThreadSafe::False, "nomacro_sync">() | MinLevel {LogLevel::trace} |
                FullPattern {};

    sync.trace("Trace message");
    sync.debug("Debug message");
    sync.info("This is an info message: {}", 42);
    sync.warn("Warning: Something might fail");
    sync.error("Error: Something went wrong");

    // 多参数格式化
    sync.info("User {} logged in at {}, score={}", "Alice", "2026-06-05", 98.5);
    sync.error("Failed to open file: errno={}", 2);

    // --- 异步管道无宏接口 ---
    // 后台延迟格式化：格式串和参数投递到环形缓冲区，后端线程 vformat
    // 仅 source_location 在前台格式化（一次 std::format 调用，开销极小）
    auto async = async_logger<"nomacro_async">() | MinLevel {LogLevel::trace} | FullPattern {};
    async.info("Async info: {}", 100);
    async.warn("Async warning: x={}", 3.14);
    async.error("Async error!");
    async.flush();

    // --- 混合使用 ---
    // 同一个 logger 可以同时使用宏和无宏接口
    auto mixed = sync_logger<ThreadSafe::False, "mixed">() | MinimalPattern {};
    mixed.info("No macro: {}", 1);        // 无宏
    LOG_INFO(mixed, "With macro: {}", 2); // 宏（零开销 source_location）

    // --- 全局 console()（固定类型，仅控制台）---
    console().info("console() method style: {}", 3);
    console().set_level(LogLevel::debug);
    console().debug("console debug after set_level");

    return 0;
}
