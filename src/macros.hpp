#pragma once

#include "common.hpp"
#include "console_sink.hpp"
#include "format.hpp"
#include "logger_base.hpp"
#include "sink_list.hpp"
#include "source_location.hpp"
#include "sync_logger.hpp"
#include <chrono>
#include <cstddef>
#include <format>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>
// ==========================================
// 全局 console logger（固定类型，零类型擦除，不可运行时替换）
// 无 logger 参数的宏形式 LOG_INFO("msg") 的分发目标。
// 显式优于隐式：需要文件/异步等配置时，请显式构建管道 logger。
// ==========================================
inline auto& console()
{
    static SyncLogger<DefaultPattern, SinkList<ConsoleSink>, ThreadSafe::True, "console"> instance;
    return instance;
}

// ==========================================
// 统一宏分发：一宏两用 + 类型驱动格式化时机
//
//   LOG_INFO(logger, "fmt", args...)  指定 logger（引擎或管道均可）
//   LOG_INFO("fmt", args...)          全局 console()（仅控制台输出）
//
// 格式化时机由 logger 类型决定：
//   同步引擎 -> 调用点先 should_log，再格式化到栈上固定缓冲（超长回退 std::format），
//               交给引擎内部 string_view 入口；保留编译期格式检查与过滤前不格式化
//   异步引擎 -> 转发原始 fmt+args 入队，后端线程格式化（延迟格式化，零分配）
// ==========================================

// LoggerLike：可作为 LOG_* 宏第一个参数的日志器类型（引擎或管道）
template <typename T>
concept LoggerLike = requires (T t) {
    t.template impl<LogLevel::info>(std::declval<SourceLocData>(), std::declval<std::string>());
};

// 同步路径格式化与提交：
// - 若 logger 提供内部 string_view 入口（内置 SyncLogger/LoggerPipe），
//   先格式到调用线程栈上的固定缓冲（容量 = FormattedMsg::BUFFER_SIZE），
//   成功则直接把视图交给 impl_view，避免每条日志构造临时 std::string；
//   超过容量回退到拥有型 std::format，交给 FormattedMsg 沿用现有
//   ...<truncated> 显式截断策略（不静默丢内容、不越界）。
// - 未提供 impl_view 的自定义 logger 保持原有的 std::format -> impl(std::string) 路径。
// 缓冲为栈局部变量，不跨调用保存视图；格式化仍在 logger 锁外完成，锁范围不变。
template <LogLevel Level, typename LoggerT, typename... Args>
void dispatch_sync_format(LoggerT& logger,
                          SourceLocData loc_data,
                          std::format_string<Args...> fmt,
                          Args&&... args)
{
    if constexpr (requires (std::string_view msg) {
                      logger.template impl_view<Level>(loc_data, msg);
                  })
    {
        constexpr std::size_t capacity = FormattedMsg::BUFFER_SIZE;
        char stack_buf[capacity];
        const auto result = std::format_to_n(stack_buf,
                                             static_cast<std::ptrdiff_t>(capacity),
                                             fmt,
                                             std::forward<Args>(args)...);
        if (result.size <= static_cast<std::ptrdiff_t>(capacity))
        {
            logger.template impl_view<Level>(
                loc_data,
                std::string_view(stack_buf, static_cast<std::size_t>(result.size)));
        }
        else
        {
            // 长消息回退：保持完整格式化结果，由 Pattern 的 Message 字段按现有策略截断
            logger.template impl_view<Level>(
                loc_data, std::format(fmt, std::forward<Args>(args)...));
        }
    }
    else
    {
        logger.template impl<Level>(loc_data,
                                    std::format(fmt, std::forward<Args>(args)...));
    }
}

// 指定 logger 形式
// fmt 为 std::format_string<Args...>：consteval 校验发生在宏调用点（字面量处），
// 编译期格式检查对同步/异步路径均生效
template <LogLevel Level, typename LoggerT, typename... Args>
requires LoggerLike<LoggerT>
void log_dispatch(std::string_view loc,
                  LoggerT&& logger,
                  std::format_string<Args...> fmt,
                  Args&&... args)
{
    if constexpr (requires {
                      logger.template log_macro<Level>(SourceLocData {loc},
                                                       fmt,
                                                       std::forward<Args>(args)...);
                  })
    {
        // 公开 Runtime/Logger：保留编译期格式串与栈上格式化；内部按同步/异步引擎分发。
        logger.template log_macro<Level>(SourceLocData {loc}, fmt, std::forward<Args>(args)...);
    }
    else if constexpr (std::remove_cvref_t<LoggerT>::is_async_engine)
    {
        // 异步引擎：延迟格式化，级别/过滤在引擎入口检查
        logger.template impl<Level>(SourceLocData {loc}, fmt.get(), std::forward<Args>(args)...);
    }
    else if (logger.template should_log<Level>(fmt.get(), SourceLocData {loc}))
    {
        // 同步引擎：先检查再格式化，被过滤的日志不付格式化代价
        dispatch_sync_format<Level>(
            logger, SourceLocData {loc}, fmt, std::forward<Args>(args)...);
    }
}

// 无 logger 形式：分发到全局 console()
template <LogLevel Level, typename... Args>
void log_dispatch(std::string_view loc, std::format_string<Args...> fmt, Args&&... args)
{
    if (console().template should_log<Level>(fmt.get(), SourceLocData {loc}))
    {
        dispatch_sync_format<Level>(
            console(), SourceLocData {loc}, fmt, std::forward<Args>(args)...);
    }
}

// ==========================================
// 日志宏（统一）：编译期源码位置 + 一宏两用 + 类型驱动格式化时机
// 经 log_dispatch 分发；宏不感知同步/异步，由第一个参数的 logger 类型决定
// 格式化时机（同步=调用点格式化/异步=后端延迟格式化）
// ==========================================

#define LOG_IMPL(level, ...)                                                                       \
    do                                                                                             \
    {                                                                                              \
        if constexpr (is_level_active<LogLevel::level>())                                             \
        {                                                                                          \
            static constexpr LocText<loc_text_size(std::source_location::current())> _loc {          \
                std::source_location::current()};                                                   \
            log_dispatch<LogLevel::level>(_loc.view() __VA_OPT__(, ) __VA_ARGS__);                 \
        }                                                                                          \
    }                                                                                              \
    while (0)

#define LOG_TRACE(...) LOG_IMPL(trace, __VA_ARGS__)
#define LOG_DEBUG(...) LOG_IMPL(debug, __VA_ARGS__)
#define LOG_INFO(...) LOG_IMPL(info, __VA_ARGS__)
#define LOG_WARN(...) LOG_IMPL(warn, __VA_ARGS__)
#define LOG_ERROR(...) LOG_IMPL(error, __VA_ARGS__)

// ==========================================
// 限速日志宏（来自 Quill）：高频循环中自动抑制重复输出，避免日志洪泛
// 同样一宏两用：LOG_LIMIT_INFO(min_ms, logger, fmt, ...) 或 LOG_LIMIT_INFO(min_ms, fmt, ...)
//
// LOG_LIMIT_*(min_interval_ms, ...)：距上次输出不足 min_interval_ms 毫秒则跳过
// LOG_EVERY_N_*(n, ...)：每 n 次调用才输出一次
// ==========================================
#define LOG_LIMIT_IMPL(level, min_interval_ms, ...)                                                \
    do                                                                                             \
    {                                                                                              \
        if constexpr (is_level_active<LogLevel::level>())                                             \
        {                                                                                          \
            static thread_local auto _last_log_time = std::chrono::steady_clock::now();            \
            const auto _now = std::chrono::steady_clock::now();                                    \
            if (_now - _last_log_time >= std::chrono::milliseconds(min_interval_ms))               \
            {                                                                                      \
                _last_log_time = _now;                                                             \
                static constexpr LocText<loc_text_size(std::source_location::current())> _loc {     \
                    std::source_location::current()};                                               \
                log_dispatch<LogLevel::level>(_loc.view() __VA_OPT__(, ) __VA_ARGS__);             \
            }                                                                                      \
        }                                                                                          \
    }                                                                                              \
    while (0)

#define LOG_LIMIT_TRACE(min_ms, ...) LOG_LIMIT_IMPL(trace, min_ms, __VA_ARGS__)
#define LOG_LIMIT_DEBUG(min_ms, ...) LOG_LIMIT_IMPL(debug, min_ms, __VA_ARGS__)
#define LOG_LIMIT_INFO(min_ms, ...) LOG_LIMIT_IMPL(info, min_ms, __VA_ARGS__)
#define LOG_LIMIT_WARN(min_ms, ...) LOG_LIMIT_IMPL(warn, min_ms, __VA_ARGS__)
#define LOG_LIMIT_ERROR(min_ms, ...) LOG_LIMIT_IMPL(error, min_ms, __VA_ARGS__)

#define LOG_EVERY_N_IMPL(level, n, ...)                                                            \
    do                                                                                             \
    {                                                                                              \
        if constexpr (is_level_active<LogLevel::level>())                                             \
        {                                                                                          \
            static thread_local std::size_t _log_count = 0;                                        \
            if (++_log_count >= n)                                                                 \
            {                                                                                      \
                _log_count = 0;                                                                    \
                static constexpr LocText<loc_text_size(std::source_location::current())> _loc {     \
                    std::source_location::current()};                                               \
                log_dispatch<LogLevel::level>(_loc.view() __VA_OPT__(, ) __VA_ARGS__);             \
            }                                                                                      \
        }                                                                                          \
    }                                                                                              \
    while (0)

#define LOG_EVERY_N_TRACE(n, ...) LOG_EVERY_N_IMPL(trace, n, __VA_ARGS__)
#define LOG_EVERY_N_DEBUG(n, ...) LOG_EVERY_N_IMPL(debug, n, __VA_ARGS__)
#define LOG_EVERY_N_INFO(n, ...) LOG_EVERY_N_IMPL(info, n, __VA_ARGS__)
#define LOG_EVERY_N_WARN(n, ...) LOG_EVERY_N_IMPL(warn, n, __VA_ARGS__)
#define LOG_EVERY_N_ERROR(n, ...) LOG_EVERY_N_IMPL(error, n, __VA_ARGS__)
