#pragma once

#include "common.hpp"
#include "source_location.hpp"
#include <cstddef>
#include <functional>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>
// ==========================================
// 线程安全策略
// ==========================================
enum struct ThreadSafe : bool
{
    True = true,
    False = false
};

// ==========================================
// FormatWithLocation：携带 source_location 的格式串
// 解决 C++ 中 std::source_location + 可变参数模板的推导难题
//
// 用法：
//   logger.info("Hello {}", name);           // 自动捕获 source_location
//   logger.info(FormatWithLocation("Hi"));   // 等价写法（通常不需要显式使用）
// ==========================================
struct FormatWithLocation
{
    std::string_view fmt;
    std::source_location loc;

    // 从字符串字面量构造：自动捕获 source_location
    template <std::size_t N>
    consteval FormatWithLocation(const char (&str)[N],
                                 std::source_location l = std::source_location::current())
        : fmt {str, N - 1}, loc {l}
    {}

    // 从 std::string_view 构造（显式，用于运行时格式串）
    explicit FormatWithLocation(std::string_view s,
                                std::source_location l = std::source_location::current())
        : fmt {s}, loc {l}
    {}
};

// ==========================================
// 管道运行时节点：MinLevel / Filter
// 两者均在格式化之前、生产者侧执行（与异步延迟格式化兼容）
// ==========================================

// Filter 谓词可观测的日志记录信息（全部零成本可得，不含格式化后的消息文本）
struct RecordInfo
{
    LogLevel level;
    SourceLocData loc;              // 双模：宏路径为预格式化串，无宏路径为 source_location
    std::string_view format_string; // 原始格式串（格式化之前）
};

using FilterFn = std::function<bool(const RecordInfo&)>;

// 最低级别节点：| MinLevel{LogLevel::info}
struct MinLevel
{
    LogLevel level;
};

// 过滤节点：| Filter{[](RecordInfo const& r) { return ...; }}
struct Filter
{
    FilterFn predicate;
};

// 自动刷新节点：| FlushOn{LogLevel::warn}
// 级别 >= threshold 的日志写入后立即 flush，低级别继续走定时/手动 flush。
// 典型用途：warn/error 必须立刻落盘，info/debug 允许攒批。
struct FlushOn
{
    LogLevel threshold;
};

// 按条数刷新节点：| FlushEvery{1000}
// 每写满 N 条 flush 一次。适合“不需要分析级别、只想限制丢失窗口”的场景。
// N == 0 表示关闭。
struct FlushEvery
{
    std::size_t count;
};

// 手动驱动节点：| ManualPump{}
// 异步引擎不创建后台线程，由调用方周期调用 logger.poll() 消费。
// 适用于已有事件循环、游戏主循环、嵌入式等不希望日志库创建线程的场景。
struct ManualPump
{};

// ==========================================
// Logger 基类：支持无宏接口（loguru 风格）和宏接口
//
// 无宏接口用法：
//   logger.info("Hello world");
//   logger.info("Value: {}", 42);
//   logger.error("Failed: errno={}", errno);
//
// 宏接口用法：
//   LOG_INFO(logger, "Value: {}", 42);
//   LOG_INFO("console only, no logger argument");
//
// 无宏接口自动捕获 source_location，简洁优美
// 宏接口使用 consteval LocText<N>，编译期拼串、运行时一次 memcpy
// 两种接口对引擎（SyncLogger/AsyncLogger）与管道 logger（LoggerPipe）均可用
// ==========================================
struct Logger
{
    // 无宏接口：带格式化参数（延迟格式化，由派生类决定前台/后台格式化）
    template <LogLevel Level, typename... Args>
    void log(this auto&& self, FormatWithLocation fwl, Args&&... args)
    { self.template log_impl<Level>(fwl.loc, fwl.fmt, std::forward<Args>(args)...); }

    // 无宏接口：纯文本（无格式化参数）
    template <LogLevel Level>
    void log(this auto&& self, FormatWithLocation fwl)
    { self.template log_impl<Level>(fwl.loc, fwl.fmt); }

    // 便捷方法：各日志级别
    template <typename... Args>
    void trace(this auto&& self, FormatWithLocation fwl, Args&&... args)
    { self.template log<LogLevel::trace>(fwl, std::forward<Args>(args)...); }

    template <typename... Args>
    void debug(this auto&& self, FormatWithLocation fwl, Args&&... args)
    { self.template log<LogLevel::debug>(fwl, std::forward<Args>(args)...); }

    template <typename... Args>
    void info(this auto&& self, FormatWithLocation fwl, Args&&... args)
    { self.template log<LogLevel::info>(fwl, std::forward<Args>(args)...); }

    template <typename... Args>
    void warn(this auto&& self, FormatWithLocation fwl, Args&&... args)
    { self.template log<LogLevel::warn>(fwl, std::forward<Args>(args)...); }

    template <typename... Args>
    void error(this auto&& self, FormatWithLocation fwl, Args&&... args)
    { self.template log<LogLevel::error>(fwl, std::forward<Args>(args)...); }
};
