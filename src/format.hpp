#pragma once

#include "common.hpp"
#include "source_location.hpp"
#include "time.hpp"
#include <algorithm>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <format>
#include <source_location>
#include <string>
#include <string_view>
#ifdef INK_LOG_ASYNC_TEST_HOOKS
    #include <atomic>
    #include <cstdint>
#endif
#ifdef INK_LOG_ASYNC_TEST_HOOKS
namespace ink_log_test_hook
{
inline std::atomic<void (*)()> on_pattern_format_collect {nullptr};
} // namespace ink_log_test_hook
#endif

// ==========================================
// 格式化上下文：所有 Field::format_to 共享的状态
// ==========================================
struct FormatContext
{
    char* base;
    char* buf_end;
    LogLevel level;
    std::string_view level_name; // 调用方预计算，保留编译期常量折叠
    std::string_view msg;
    SourceLocData loc;           // 双模：宏路径用 preformatted，无宏路径逐段格式化
    std::string_view logger_name;
    int& header_len;

    // 非空时复用它作为日志时间，避免每条消息都调用 system_clock::now()。
    // 后端批量消费时同一轮共用（时间差微秒级，日志精度毫秒，语义无损）；
    // 同步路径置空，退回逐条取时。
    const std::chrono::system_clock::time_point* shared_time = nullptr;
};

// ==========================================
// Field 类型：每个类型只需知道如何格式化自己
// ==========================================

template <StringLiteral Str>
struct Literal
{
    static constexpr std::string_view text = Str.view();

    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        const auto n = std::min(static_cast<std::ptrdiff_t>(text.size()), ctx.buf_end - pos);
        if (n > 0) { std::memcpy(pos, text.data(), n); }
        return pos + n;
    }
};

struct LogLevelField
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        const auto n =
            std::min(static_cast<std::ptrdiff_t>(ctx.level_name.size()), ctx.buf_end - pos);
        if (n > 0) { std::memcpy(pos, ctx.level_name.data(), n); }
        return pos + n;
    }
};

struct Time
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        if (ctx.buf_end - pos >= 23)
        {
            const auto now =
                ctx.shared_time != nullptr ? *ctx.shared_time : std::chrono::system_clock::now();
            return TimeFormatter::format_to(pos, now);
        }
        return pos;
    }
};

template <StringLiteral Format>
struct TimeFmt
{
    static constexpr std::string_view fmt = Format.view();

    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        auto now = std::chrono::system_clock::now();
        auto formatted = std::vformat(fmt, std::make_format_args(now));
        const auto n = std::min(static_cast<std::ptrdiff_t>(formatted.size()), ctx.buf_end - pos);
        if (n > 0) { std::memcpy(pos, formatted.data(), n); }
        return pos + n;
    }
};

struct SourceLocation
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        if (ctx.loc.is_preformatted())
        {
            // 宏路径：直接 memcpy 编译期常量字符串
            const auto n = std::min(static_cast<std::ptrdiff_t>(ctx.loc.preformatted.size()),
                                    ctx.buf_end - pos);
            if (n > 0) { std::memcpy(pos, ctx.loc.preformatted.data(), n); }
            return pos + n;
        }
        // 无宏路径：逐段格式化，零 heap allocation
        return format_from_source_location(pos, ctx.buf_end, ctx.loc.loc);
    }
};

struct SourceLocationFull
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        if (ctx.loc.is_preformatted())
        {
            // 宏路径：直接 memcpy 编译期常量字符串
            const auto n = std::min(static_cast<std::ptrdiff_t>(ctx.loc.preformatted.size()),
                                    ctx.buf_end - pos);
            if (n > 0) { std::memcpy(pos, ctx.loc.preformatted.data(), n); }
            return pos + n;
        }
        // 无宏路径：逐段格式化，零 heap allocation
        return format_from_source_location(pos, ctx.buf_end, ctx.loc.loc);
    }
};

struct ThreadId
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        auto tid = thread_id();
        const auto n = std::min(static_cast<std::ptrdiff_t>(tid.size()), ctx.buf_end - pos);
        if (n > 0) { std::memcpy(pos, tid.data(), n); }
        return pos + n;
    }
};

// 线程名字段：未设置线程名时输出 "-"，保证字段对齐不塌陷。
struct ThreadName
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        auto name = ink_log::thread_name();
        if (name.empty()) { name = "-"; }
        const auto n = std::min(static_cast<std::ptrdiff_t>(name.size()), ctx.buf_end - pos);
        if (n > 0) { std::memcpy(pos, name.data(), n); }
        return pos + n;
    }
};

struct ProcessId
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        auto result = std::format_to_n(pos, ctx.buf_end - pos, "{}", process_id());
        return result.out;
    }
};

template <StringLiteral N>
struct LoggerName
{
    static constexpr std::string_view name = N.view();

    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        const auto n =
            std::min(static_cast<std::ptrdiff_t>(ctx.logger_name.size()), ctx.buf_end - pos);
        if (n > 0) { std::memcpy(pos, ctx.logger_name.data(), n); }
        return pos + n;
    }
};

struct Message
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        ctx.header_len = static_cast<int>(pos - ctx.base);

        const auto space = ctx.buf_end - pos;
        const auto needed = static_cast<std::ptrdiff_t>(ctx.msg.size());

        if (needed <= space)
        {
            if (needed > 0) { std::memcpy(pos, ctx.msg.data(), needed); }
            return pos + needed;
        }

        // 超长消息：保留能放下的前缀，并在末尾写入截断标记，
        // 而不是静默截断（调用者会误以为拿到了完整内容）。
        // 末尾预留 1 字节给调用方追加的换行符，否则下一条日志会与本条粘连。
        constexpr std::string_view marker = "...<truncated>";
        const auto budget = std::max<std::ptrdiff_t>(0, space - 1);
        const auto keep =
            std::max<std::ptrdiff_t>(0, budget - static_cast<std::ptrdiff_t>(marker.size()));
        if (keep > 0) { std::memcpy(pos, ctx.msg.data(), static_cast<std::size_t>(keep)); }
        pos += keep;

        const auto marker_len = std::min(static_cast<std::ptrdiff_t>(marker.size()), budget - keep);
        if (marker_len > 0)
        {
            std::memcpy(pos, marker.data(), static_cast<std::size_t>(marker_len));
        }

        return pos + marker_len;
    }
};

// Concept：可格式化的字段
template <typename T>
concept FormatField = requires (char* pos, FormatContext& ctx) {
    { T::format_to(pos, ctx) } -> std::same_as<char*>;
};

template <typename... Fields>
struct Pattern
{};

// ==========================================
// format_pattern：折叠表达式遍历所有 Field，调用 format_to
// header_len 由 Message::format_to 内部设置
// ==========================================
template <typename... Fields>
char* format_pattern(char* pos, FormatContext& ctx, Pattern<Fields...>) noexcept
{
#ifdef INK_LOG_ASYNC_TEST_HOOKS
    if (auto* hook = ink_log_test_hook::on_pattern_format_collect.load(std::memory_order_relaxed))
    {
        hook();
    }
#endif
    ctx.base = pos;
    ctx.header_len = 0;
    ((pos = Fields::format_to(pos, ctx)), ...);
    return pos;
}

using MinimalPattern = Pattern<LogLevelField, Literal<": ">, Message>;
using DefaultPattern =
    Pattern<Literal<"[">, Time, Literal<"] [">, LogLevelField, Literal<"] ">, Message>;

// 多线程排查常用：时间 + 级别 + 线程名 + 消息。
// 线程名未设置时显示 "-"，仍可用，不需要强制命名。
using ThreadedPattern = Pattern<Literal<"[">,
                                Time,
                                Literal<"] [">,
                                LogLevelField,
                                Literal<"] [">,
                                ThreadName,
                                Literal<"] ">,
                                Message>;

using FullPattern = Pattern<Literal<"[">,
                            Time,
                            Literal<"] [">,
                            LogLevelField,
                            Literal<"] [">,
                            ThreadId,
                            Literal<"] ">,
                            SourceLocation,
                            Literal<": ">,
                            Message>;


// ==========================================
// Step 06A：编译期字段需求（FieldMask / PatternRequirements）
//
// 仅描述 Pattern 的字段依赖；未知自定义 Field 采用保守策略：声明需要全部
// 可用上下文字段（含 time 与 message），避免错误省略时间或消息。
// 这是内部协议，不是公开 API 承诺；后续 Step 06B 可在其基础上扩展 Sink 需求。
// ==========================================
enum class LogField : std::uint32_t
{
    none = 0,
    time = 1u << 0,
    thread_id = 1u << 1,
    thread_name = 1u << 2,
    source_location = 1u << 3,
    process_id = 1u << 4,
    logger_name = 1u << 5,
    message = 1u << 6,
};

using FieldMask = std::underlying_type_t<LogField>;

constexpr FieldMask field_bit(LogField field) noexcept
{ return static_cast<FieldMask>(field); }

constexpr FieldMask operator|(FieldMask a, LogField b) noexcept
{ return a | field_bit(b); }

constexpr FieldMask operator|(LogField a, FieldMask b) noexcept
{ return field_bit(a) | b; }

constexpr FieldMask operator|(LogField a, LogField b) noexcept
{ return field_bit(a) | field_bit(b); }

constexpr bool field_required(FieldMask mask, LogField field) noexcept
{ return (mask & field_bit(field)) != 0; }

inline constexpr FieldMask all_fields_mask =
    field_bit(LogField::time) | field_bit(LogField::thread_id) | field_bit(LogField::thread_name) |
    field_bit(LogField::source_location) | field_bit(LogField::process_id) |
    field_bit(LogField::logger_name) | field_bit(LogField::message);

// 每个内置 Field 需要的数据；未知类型默认走保守分支（所有字段）。
template <typename Field>
struct FieldRequirements
{
    static constexpr FieldMask fields = all_fields_mask;
    static constexpr bool known = false;
};

template <StringLiteral Str>
struct FieldRequirements<Literal<Str>>
{
    static constexpr FieldMask fields = 0;
    static constexpr bool known = true;
};

template <>
struct FieldRequirements<LogLevelField>
{
    static constexpr FieldMask fields = 0;
    static constexpr bool known = true;
};

template <>
struct FieldRequirements<Time>
{
    static constexpr FieldMask fields = field_bit(LogField::time);
    static constexpr bool known = true;
};

template <StringLiteral Format>
struct FieldRequirements<TimeFmt<Format>>
{
    // TimeFmt 目前自行调用 system_clock::now()；需求仍标记 time，避免 Pattern
    // 级时间语义被错误地视为“不需要时间”（Step 06A 不改变 TimeFmt 输出语义）。
    static constexpr FieldMask fields = field_bit(LogField::time);
    static constexpr bool known = true;
};

template <>
struct FieldRequirements<SourceLocation>
{
    static constexpr FieldMask fields = field_bit(LogField::source_location);
    static constexpr bool known = true;
};

template <>
struct FieldRequirements<SourceLocationFull>
{
    static constexpr FieldMask fields = field_bit(LogField::source_location);
    static constexpr bool known = true;
};

template <>
struct FieldRequirements<ThreadId>
{
    static constexpr FieldMask fields = field_bit(LogField::thread_id);
    static constexpr bool known = true;
};

template <>
struct FieldRequirements<ThreadName>
{
    static constexpr FieldMask fields = field_bit(LogField::thread_name);
    static constexpr bool known = true;
};

template <>
struct FieldRequirements<ProcessId>
{
    static constexpr FieldMask fields = field_bit(LogField::process_id);
    static constexpr bool known = true;
};

template <StringLiteral N>
struct FieldRequirements<LoggerName<N>>
{
    static constexpr FieldMask fields = field_bit(LogField::logger_name);
    static constexpr bool known = true;
};

template <>
struct FieldRequirements<Message>
{
    static constexpr FieldMask fields = field_bit(LogField::message);
    static constexpr bool known = true;
};

template <typename PatternType>
struct PatternRequirements
{
    static constexpr FieldMask fields = all_fields_mask;
    static constexpr bool known = false;
};

template <typename... Fields>
struct PatternRequirements<Pattern<Fields...>>
{
    static constexpr FieldMask fields = (FieldRequirements<Fields>::fields | ... | FieldMask {0});
    static constexpr bool known = (true && ... && FieldRequirements<Fields>::known);
};

template <typename PatternType>
inline constexpr FieldMask pattern_fields_v = PatternRequirements<PatternType>::fields;

template <typename PatternType>
inline constexpr bool pattern_fields_known_v = PatternRequirements<PatternType>::known;

template <typename PatternType>
inline constexpr bool pattern_needs_shared_time_v =
    field_required(pattern_fields_v<PatternType>, LogField::time);

// ==========================================
// 格式化输出：纯文本 + 结构元数据
// Formatter 产出纯文本，Sink 按需着色
// ==========================================
struct FormattedMsg
{
    static constexpr std::size_t BUFFER_SIZE = 1024;

    char buf[BUFFER_SIZE];
    int total_len = 0;
    int header_len = 0; // Message 字段的起始偏移，Sink 可据此部分着色
    LogLevel level = LogLevel::trace;

    [[nodiscard]] std::string_view view() const noexcept
    { return {buf, static_cast<std::size_t>(total_len)}; }

    [[nodiscard]] std::string_view header_view() const noexcept
    { return {buf, static_cast<std::size_t>(header_len)}; }

    [[nodiscard]] std::string_view body_view() const noexcept
    { return {buf + header_len, static_cast<std::size_t>(total_len - header_len)}; }
};
