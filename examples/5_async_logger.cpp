// ink_log 日志库 -- 示例：异步日志器（管道式构建，零阻塞热路径）
// async_logger<"name", capacity>() 选择引擎；统一宏 LOG_* 按类型自动延迟格式化
// 编译: g++ -std=c++23 -O2 examples/5_async_logger.cpp -o example_async_logger -lpthread

#include "log.hpp"

int main()
{
    // --- 基本用法: Pattern + Sink ---
    auto basic = async_logger<"basic">() | MinimalPattern {} | ConsoleSink {};
    LOG_INFO(basic, "hello async");
    LOG_ERROR(basic, "async error: {}", 42);
    basic.flush(); // 阻塞等待后端消费完积压消息并刷新（替代 sleep）

    // --- 传入 Sink 构造参数 ---
    auto colored = async_logger<"async2">() | DefaultPattern {} |
                   ConsoleSink {ConsoleSink::ColorMode::Always, ConsoleSink::ColorStyle::WholeLine};
    LOG_INFO(colored, "async with colored console");
    colored.flush();

    // --- 不同 Pattern ---
    auto full = async_logger<"async3">() | FullPattern {};
    LOG_INFO(full, "full pattern async");
    full.flush();

    // --- 所有日志级别（默认最低级别 info，显式放开到 trace）---
    auto lvl = async_logger<"async_lvl">() | MinimalPattern {} | MinLevel {LogLevel::trace} |
               ConsoleSink {};
    LOG_TRACE(lvl, "trace");
    LOG_DEBUG(lvl, "debug");
    LOG_INFO(lvl, "info");
    LOG_WARN(lvl, "warn");
    LOG_ERROR(lvl, "error");
    lvl.flush();

    // --- 日志级别过滤（MinLevel 节点）---
    auto filtered = async_logger<"async_filter">() | MinimalPattern {} | MinLevel {LogLevel::warn} |
                    ConsoleSink {};
    LOG_TRACE(filtered, "filtered out");
    LOG_DEBUG(filtered, "filtered out");
    LOG_INFO(filtered, "filtered out");
    LOG_WARN(filtered, "this appears");
    LOG_ERROR(filtered, "this appears too");
    filtered.flush();

    // --- 自定义缓冲区大小（第二个模板参数，字节）---
    auto bigbuf = async_logger<"bigbuf", 1024 * 1024>() | MinimalPattern {};
    LOG_INFO(bigbuf, "1MB buffer");
    bigbuf.flush();

    // --- 作用域结束自动物化/析构，flush 保证消息落地 ---
    {
        auto scoped = async_logger<"scoped">() | MinimalPattern {} | ConsoleSink {};
        LOG_INFO(scoped, "scoped message");
        scoped.flush();
    }

    return 0;
}
