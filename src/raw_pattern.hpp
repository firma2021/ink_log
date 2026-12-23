#pragma once

// ==========================================
// Step 08B-1：legacy-compatible raw-only Pattern 安全分类与消息截断 helper
//
// 唯一生产分类来源：
// - 只有“恰好一个 Message 且位于最后 + 前置字段为固定长度安全 header 集合 +
//   header 可在 1024B 预算内容纳”的 Pattern 才允许 raw-only 跳过 format_pattern；
// - legacy raw message 仍保持当前 body_view 去掉尾部换行的逐字节语义；
// - 不引入 raw_message 字段/native 语义；unsafe Pattern 回退完整 Pattern。
// ==========================================

#include "format.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#ifndef INK_LOG_ENABLE_LEGACY_RAW_SKIP
    #define INK_LOG_ENABLE_LEGACY_RAW_SKIP 1
#endif

namespace ink_log_detail
{

inline constexpr bool kRawSkipOptimizationEnabled = INK_LOG_ENABLE_LEGACY_RAW_SKIP != 0;
inline constexpr std::string_view kLegacyRawTruncatedMarker = "...<truncated>";

// 固定长度、无消息/header 依赖且无副作用的 header-safe 字段集合：
// 仅 Literal / LogLevelField / Time。Message 自身长度为 0（仅作为末尾 body）。
template <typename Field>
struct RawHeaderFieldTraits
{
    static constexpr bool safe = false;
    static constexpr std::size_t length(LogLevel) noexcept { return 0; }
};

template <StringLiteral Str>
struct RawHeaderFieldTraits<Literal<Str>>
{
    static constexpr bool safe = true;
    static constexpr std::size_t length(LogLevel) noexcept { return Str.view().size(); }
};

template <>
struct RawHeaderFieldTraits<LogLevelField>
{
    static constexpr bool safe = true;
    static constexpr std::size_t length(LogLevel level) noexcept
    { return level_name(level).size(); }
};

template <>
struct RawHeaderFieldTraits<Message>
{
    static constexpr bool safe = false; // last body，不计入 header
    static constexpr std::size_t length(LogLevel) noexcept { return 0; }
};

template <>
struct RawHeaderFieldTraits<Time>
{
    static constexpr bool safe = true;
    static constexpr std::size_t length(LogLevel) noexcept { return 23; }
};

template <typename... Fields>
struct RawMessageCount;
template <>
struct RawMessageCount<Pattern<>> : std::integral_constant<std::size_t, 0>
{};
template <typename... Fields>
struct RawMessageCount<Pattern<Fields...>>
    : std::integral_constant<std::size_t,
                             ((std::is_same_v<Fields, Message> ? std::size_t {1}
                                                               : std::size_t {0}) +
                              ... + std::size_t {0})>
{};

template <typename PatternT>
struct RawLastFieldIsMessage : std::false_type
{};
template <typename T>
struct RawLastFieldIsMessage<Pattern<T>> : std::is_same<T, Message>
{};
template <typename T, typename... Rest>
struct RawLastFieldIsMessage<Pattern<T, Rest...>> : RawLastFieldIsMessage<Pattern<Rest...>>
{};

template <typename PatternT>
struct RawPrefixFieldsSafe;
template <typename... Fields>
struct RawPrefixFieldsSafe<Pattern<Fields...>>
{
    template <std::size_t... I>
    static constexpr bool check(std::index_sequence<I...>) noexcept
    {
        return (RawHeaderFieldTraits<std::tuple_element_t<I, std::tuple<Fields...>>>::safe && ... &&
                true);
    }

    static constexpr bool get() noexcept
    {
        if constexpr (sizeof...(Fields) <= 1) { return true; }
        else
        {
            return check(std::make_index_sequence<sizeof...(Fields) - 1> {});
        }
    }
};

inline constexpr bool raw_legacy_header_fits(std::size_t header_len) noexcept
{ return header_len <= FormattedMsg::BUFFER_SIZE - 1; }

template <typename PatternType>
struct RawPatternSafety
{
    static constexpr bool legacy_skip_safe = false;
    static constexpr bool pattern_uses_shared_time = pattern_needs_shared_time_v<PatternType>;
    static constexpr std::size_t header_len(LogLevel) noexcept { return 0; }
    template <LogLevel Level>
    static constexpr std::size_t header_len() noexcept
    { return 0; }
    static constexpr std::size_t message_space(LogLevel) noexcept { return 0; }
    template <LogLevel Level>
    static constexpr std::size_t message_space() noexcept
    { return 0; }
    static constexpr bool header_fits(LogLevel) noexcept { return false; }
    template <LogLevel Level>
    static constexpr bool header_fits() noexcept
    { return false; }
    static constexpr bool needs_full_pattern_structurally() noexcept { return true; }
    template <LogLevel Level>
    static constexpr bool legacy_skip_available() noexcept
    { return false; }
    template <LogLevel Level>
    static constexpr bool needs_full_pattern() noexcept
    { return true; }
};

template <typename... Fields>
struct RawPatternSafety<Pattern<Fields...>>
{
    static constexpr bool legacy_skip_safe = RawMessageCount<Pattern<Fields...>>::value == 1 &&
                                             RawLastFieldIsMessage<Pattern<Fields...>>::value &&
                                             RawPrefixFieldsSafe<Pattern<Fields...>>::get();
    static constexpr bool pattern_uses_shared_time =
        pattern_needs_shared_time_v<Pattern<Fields...>>;

    static constexpr std::size_t header_len(LogLevel level) noexcept
    { return (RawHeaderFieldTraits<Fields>::length(level) + ... + std::size_t {0}); }

    template <LogLevel Level>
    static constexpr std::size_t header_len() noexcept
    { return RawPatternSafety::header_len(Level); }

    static constexpr bool header_fits(LogLevel level) noexcept
    { return raw_legacy_header_fits(header_len(level)); }

    template <LogLevel Level>
    static constexpr bool header_fits() noexcept
    { return raw_legacy_header_fits(header_len(Level)); }

    static constexpr std::size_t message_space(LogLevel level) noexcept
    {
        if (!header_fits(level)) { return 0; }
        return (FormattedMsg::BUFFER_SIZE - 1) - header_len(level);
    }

    template <LogLevel Level>
    static constexpr std::size_t message_space() noexcept
    { return message_space(Level); }

    static constexpr bool needs_full_pattern_structurally() noexcept { return !legacy_skip_safe; }

    template <LogLevel Level>
    static constexpr bool legacy_skip_available() noexcept
    { return kRawSkipOptimizationEnabled && legacy_skip_safe && header_fits<Level>(); }

    template <LogLevel Level>
    static constexpr bool needs_full_pattern() noexcept
    { return !legacy_skip_available<Level>(); }
};

template <typename PatternType>
inline constexpr bool raw_pattern_legacy_skip_safe_v =
    RawPatternSafety<PatternType>::legacy_skip_safe;

template <typename PatternType, LogLevel Level>
inline constexpr bool raw_pattern_legacy_skip_available_v =
    RawPatternSafety<PatternType>::template legacy_skip_available<Level>();

template <typename PatternType>
constexpr std::size_t raw_pattern_header_len(LogLevel level) noexcept
{ return RawPatternSafety<PatternType>::header_len(level); }

struct LegacyRawBodyResult
{
    std::size_t size = 0;
    bool truncated = false;
};

// 唯一实现 legacy raw body 截断/尾换行兼容规则：
// - source 指向完整/已截断到 capacity 的正文开头（source == dest 时为就地写入）；
// - total 为完整格式化正文长度；capacity 为 dest 预算；
// - 与旧 Message::format_to + trampoline 尾部换行/body_view 去尾换行逐字节一致。
inline LegacyRawBodyResult legacy_raw_message_finalize(char* dest,
                                                       std::size_t capacity,
                                                       const char* source,
                                                       std::size_t total,
                                                       std::size_t header_len) noexcept
{
    if (dest == nullptr || !raw_legacy_header_fits(header_len)) { return {0, false}; }
    const std::size_t stored = std::min(total, capacity);
    const std::size_t space = (FormattedMsg::BUFFER_SIZE - 1) - header_len;
    if (total <= space)
    {
        if (stored > 0 && source != nullptr && source != dest)
        {
            std::memcpy(dest, source, stored);
        }
        if (header_len + stored == FormattedMsg::BUFFER_SIZE - 1 && stored > 0 &&
            dest[stored - 1] == '\n')
        {
            return {stored - 1, false};
        }
        return {stored, false};
    }
    const std::size_t budget = space > 0 ? space - 1 : 0;
    const std::size_t marker_len = kLegacyRawTruncatedMarker.size();
    const std::size_t keep = budget > marker_len ? budget - marker_len : 0;
    const std::size_t marker_keep = std::min(marker_len, budget - keep);
    if (source != nullptr && source != dest && keep > 0) { std::memcpy(dest, source, keep); }
    if (marker_keep > 0)
    {
        std::memcpy(dest + keep, kLegacyRawTruncatedMarker.data(), marker_keep);
    }
    return {keep + marker_keep, true};
}

// 就地版本：dest 开头已含格式化正文（BoundedCharOutput 写入的前缀），total 为完整长度。
inline LegacyRawBodyResult legacy_raw_message_in_place(char* dest,
                                                       std::size_t capacity,
                                                       std::size_t total,
                                                       std::size_t header_len) noexcept
{ return legacy_raw_message_finalize(dest, capacity, dest, total, header_len); }

// 从完整源消息视图写入最终兼容 body 到 dest。
inline LegacyRawBodyResult legacy_raw_message_from_view(char* dest,
                                                        std::size_t capacity,
                                                        std::string_view source,
                                                        std::size_t header_len) noexcept
{ return legacy_raw_message_finalize(dest, capacity, source.data(), source.size(), header_len); }

} // namespace ink_log_detail
