#pragma once

#include <array>
#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
struct LogError : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

// 错误处理回调类型（前向声明，Logger 内部使用）
using ErrorHandler = std::function<void(std::string_view)>;

// 默认错误处理：写入 stderr
inline void default_error_handler(std::string_view msg) noexcept
{
    std::fwrite(msg.data(), 1, msg.size(), stderr);
    std::fwrite("\n", 1, 1, stderr);
    std::fflush(stderr);
}

// 队列满时的行为（异步引擎）
//   Drop : 丢弃新日志并计数（默认；日志不应拖垮业务线程）
//   Block: 阻塞等待后端释放空间（不丢日志，但可能拖慢业务线程）
enum class QueueFullPolicy : unsigned char
{
    Drop,
    Block
};

enum class LogLevel : unsigned char
{
    trace,
    debug,
    info,
    warn,
    error
};

// ==========================================
// 编译期日志级别裁剪
//
// 默认所有级别都编译进来。发布构建可定义 INK_LOG_ACTIVE_LEVEL，让被裁剪的
// 日志语句在调用点彻底消失（连参数都不求值）：
//
//   -DINK_LOG_ACTIVE_LEVEL=2   // 只保留 info/warn/error
//
// 与运行时 MinLevel 的分工：
//   INK_LOG_ACTIVE_LEVEL 是编译期常量，决定代码是否生成；
//   MinLevel 是运行时开关，用于线上临时放开 debug。
// ==========================================
#ifndef INK_LOG_ACTIVE_LEVEL
    #define INK_LOG_ACTIVE_LEVEL 0
#endif

static_assert(INK_LOG_ACTIVE_LEVEL >= 0 && INK_LOG_ACTIVE_LEVEL <= 4,
              "INK_LOG_ACTIVE_LEVEL must be in [0, 4] (trace..error)");

template <LogLevel Level>
[[nodiscard]] constexpr bool is_level_active() noexcept
{
    return static_cast<unsigned>(Level) >= static_cast<unsigned>(INK_LOG_ACTIVE_LEVEL);
}

[[nodiscard]]
constexpr std::string_view level_name(LogLevel lvl) noexcept
{
    static constexpr std::array<std::string_view, 6> level_names =
        {"TRACE", "DEBUG", "INFO", "WARN", "ERROR", "UNKNOWN"};
    const auto idx = std::to_underlying(lvl);
    return idx < level_names.size() - 1 ? level_names[idx] : level_names.back();
}

[[nodiscard]]
constexpr std::string_view level_color(LogLevel lvl) noexcept
{
    static constexpr std::string_view trace = "\033[38;2;128;128;128m"; // 灰色
    static constexpr std::string_view debug = "\033[38;2;147;112;219m"; // 中紫色
    static constexpr std::string_view info = "\033[38;2;0;255;0m";      // 绿色
    static constexpr std::string_view warn = "\033[38;2;255;255;0m";    // 黄色
    static constexpr std::string_view error = "\033[38;2;255;0;0m";     // 红色
    static constexpr std::string_view reset = "\033[0m";

    switch (lvl)
    {
    case LogLevel::trace:
        return trace;
    case LogLevel::debug:
        return debug;
    case LogLevel::info:
        return info;
    case LogLevel::warn:
        return warn;
    case LogLevel::error:
        return error;
    default:
        return reset;
    }
}

[[nodiscard]]
consteval std::string_view color_reset() noexcept
{ return "\033[0m"; }
