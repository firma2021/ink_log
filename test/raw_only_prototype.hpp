#pragma once

// Step 08A/08B-1：测试/基准专用 raw-only 语义与 benchmark 原型。
// Pattern 安全分类与 legacy 截断公式已统一委托生产 ink_log_detail::RawPatternSafety /
// legacy_raw_message_*（不再保留测试分类器副本）；native raw_message 语义仅为本阶段
// 语义对照实验，不进入生产 API。

#include "../log.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <string_view>
#include <type_traits>

namespace raw_only_proto
{

inline constexpr std::string_view kTruncatedMarker = ink_log_detail::kLegacyRawTruncatedMarker;
inline constexpr std::size_t kNativeRawMessageCapacity = FormattedMsg::BUFFER_SIZE - 1;

template <typename PatternT>
inline constexpr bool legacy_skip_safe_v = ink_log_detail::raw_pattern_legacy_skip_safe_v<PatternT>;

template <typename PatternT>
constexpr std::size_t pattern_header_len(LogLevel level) noexcept
{ return ink_log_detail::raw_pattern_header_len<PatternT>(level); }

constexpr bool legacy_header_fits(std::size_t header_len) noexcept
{ return ink_log_detail::raw_legacy_header_fits(header_len); }

struct RawMessageResult
{
    std::string_view message {};
    std::size_t total = 0;
    bool truncated = false;
};

// 与当前 Message::format_to + trampoline 换行/body_view 规则相同（性能原型测试用）。
template <typename... Args>
RawMessageResult format_legacy_message(char* scratch,
                                       std::size_t capacity,
                                       std::string_view fmt,
                                       std::size_t header_len,
                                       Args&&... args)
{
    ink_log_detail::BoundedCharOutput out {scratch, capacity};
    const auto result = std::vformat_to(out, fmt, std::make_format_args(args...));
    const std::size_t total = static_cast<std::size_t>(result.total);
    if (!legacy_header_fits(header_len)) { return {{}, total, false}; }
    const auto body =
        ink_log_detail::legacy_raw_message_in_place(scratch, capacity, total, header_len);
    return {
        std::string_view {scratch, body.size},
        total,
        body.truncated
    };
}

template <typename... Args>
RawMessageResult format_legacy_message_format(char* scratch,
                                              std::size_t capacity,
                                              std::format_string<Args...> fmt,
                                              std::size_t header_len,
                                              Args&&... args)
{
    const auto formatted = std::format_to_n(scratch,
                                            static_cast<std::ptrdiff_t>(capacity),
                                            fmt,
                                            std::forward<Args>(args)...);
    const std::size_t total = static_cast<std::size_t>(formatted.size);
    if (!legacy_header_fits(header_len)) { return {{}, total, false}; }
    const auto body =
        ink_log_detail::legacy_raw_message_in_place(scratch, capacity, total, header_len);
    return {
        std::string_view {scratch, body.size},
        total,
        body.truncated
    };
}

// Step 08A 对照用 native raw 语义：只格式化 format string + 参数；独立容量 1023、
// 超长使用同一 marker，不依赖 Pattern/header。Step 08B-1 不进入正式 API。
template <typename... Args>
RawMessageResult format_native_message(char* scratch,
                                       std::size_t capacity,
                                       std::string_view fmt,
                                       Args&&... args)
{
    ink_log_detail::BoundedCharOutput out {scratch, capacity};
    const auto result = std::vformat_to(out, fmt, std::make_format_args(args...));
    const std::size_t total = static_cast<std::size_t>(result.total);
    if (total <= kNativeRawMessageCapacity)
    {
        return {
            std::string_view {scratch, total},
            total,
            false
        };
    }
    const std::size_t keep = kNativeRawMessageCapacity - kTruncatedMarker.size();
    std::memcpy(scratch + keep, kTruncatedMarker.data(), kTruncatedMarker.size());
    return {
        std::string_view {scratch, kNativeRawMessageCapacity},
        total,
        true
    };
}

enum class PatternDisposition
{
    native_skip_always,
    legacy_skip_compatible,
    fallback_full_pattern,
};

template <typename PatternT>
constexpr PatternDisposition classify_legacy_pattern() noexcept
{
    if constexpr (legacy_skip_safe_v<PatternT>)
    {
        return PatternDisposition::legacy_skip_compatible;
    }
    else
    {
        return PatternDisposition::fallback_full_pattern;
    }
}

} // namespace raw_only_proto
