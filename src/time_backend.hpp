#pragma once

#include <chrono>
#include <cstdint>
#include <ctime>
#include <limits>
#include <utility>
#include <version>
#ifdef INK_LOG_TIME_TEST_HOOKS
    #include <atomic>
#endif

// Compile-time time backend selection. Known Linux libstdc++ and Windows MSVC
// keep the std::chrono tzdb path; Linux/macOS with libc++ use POSIX localtime_r
// because libc++ does not ship the C++23 tzdb implementation required by
// current_zone/zoned_time/get_info. Selection uses the standard library version
// macro from <version>, never a compiler-only __clang__ check.
#ifndef INK_LOG_TIME_FORCE_POSIX
    #define INK_LOG_TIME_FORCE_POSIX 0
#endif

#if INK_LOG_TIME_FORCE_POSIX || \
    (defined(__linux__) && defined(_LIBCPP_VERSION)) || \
    (defined(__APPLE__) && defined(_LIBCPP_VERSION))
    #define INK_LOG_TIME_BACKEND_POSIX 1
    #define INK_LOG_TIME_BACKEND_CHRONO_TZDB 0
#else
    #define INK_LOG_TIME_BACKEND_POSIX 0
    #define INK_LOG_TIME_BACKEND_CHRONO_TZDB 1
#endif

#ifdef INK_LOG_TIME_TEST_HOOKS
namespace ink_log_time_test_hook
{
inline std::atomic<int> fail_next_conversion_count {0};

inline void fail_next_conversion_once() noexcept
{
    fail_next_conversion_count.store(1, std::memory_order_relaxed);
}

inline void clear_conversion_failures() noexcept
{
    fail_next_conversion_count.store(0, std::memory_order_relaxed);
}

inline bool consume_conversion_failure() noexcept
{
    int expected = 1;
    return fail_next_conversion_count.compare_exchange_strong(expected,
                                                              0,
                                                              std::memory_order_relaxed,
                                                              std::memory_order_relaxed);
}
} // namespace ink_log_time_test_hook
#endif

namespace ink_log_time_detail
{

inline constexpr const char* backend_name() noexcept
{
#if INK_LOG_TIME_BACKEND_POSIX
    return "posix-localtime_r";
#else
    return "chrono-tzdb";
#endif
}

// Fixed 23-byte invalid timestamp sentinel for the noexcept TimeFormatter
// interface. It is distinguishable from every valid YYYY-MM-DD HH:MM:SS.mmm
// value and never throws.
inline constexpr char kInvalidFormattedTime[24] = "INVALID-TIME-VALUE-0000";
static_assert(sizeof(kInvalidFormattedTime) == 24);

struct LocalTimeParts
{
    int year = 0;
    unsigned month = 0;
    unsigned day = 0;
    unsigned hour = 0;
    unsigned minute = 0;
    unsigned second = 0;
    std::chrono::milliseconds subsecond {0};
};

#if INK_LOG_TIME_BACKEND_POSIX

inline bool local_time_parts(std::chrono::system_clock::time_point point,
                             LocalTimeParts& out) noexcept
{
    using namespace std::chrono;
#ifdef INK_LOG_TIME_TEST_HOOKS
    if (ink_log_time_test_hook::consume_conversion_failure()) { return false; }
#endif

    const auto floored = floor<seconds>(point);
    const auto raw_count = floored.time_since_epoch().count();
    if (std::cmp_less(raw_count, (std::numeric_limits<time_t>::min)()) ||
        std::cmp_greater(raw_count, (std::numeric_limits<time_t>::max)()))
    {
        return false;
    }

    const time_t native_time = static_cast<time_t>(raw_count);
    std::tm tm {};
    if (::localtime_r(&native_time, &tm) == nullptr) { return false; }

    // Validate fields before converting to calendar types / 4-digit formatting.
    if (tm.tm_year < -1900 || tm.tm_year > 8099 || tm.tm_mon < 0 || tm.tm_mon > 11 ||
        tm.tm_mday < 1 || tm.tm_mday > 31 || tm.tm_hour < 0 || tm.tm_hour > 23 ||
        tm.tm_min < 0 || tm.tm_min > 59 || tm.tm_sec < 0 || tm.tm_sec > 60)
    {
        return false;
    }

    const int year = tm.tm_year + 1900;
    const auto month_value = static_cast<unsigned>(tm.tm_mon + 1);
    const auto day_value = static_cast<unsigned>(tm.tm_mday);
    const year_month_day ymd {std::chrono::year {year},
                              std::chrono::month {month_value},
                              std::chrono::day {day_value}};
    if (!ymd.ok()) { return false; }

    const auto remainder = point - floored;
    if (remainder < decltype(remainder)::zero()) { return false; }
    const auto ms = duration_cast<milliseconds>(remainder);
    if (ms < milliseconds::zero() || ms >= milliseconds {1000}) { return false; }

    out.year = year;
    out.month = month_value;
    out.day = day_value;
    out.hour = static_cast<unsigned>(tm.tm_hour);
    out.minute = static_cast<unsigned>(tm.tm_min);
    out.second = static_cast<unsigned>(tm.tm_sec);
    out.subsecond = ms;
    return true;
}

inline bool local_date_from_time_point(std::chrono::system_clock::time_point point,
                                       std::chrono::local_days& out) noexcept
{
    LocalTimeParts parts {};
    if (!local_time_parts(point, parts)) { return false; }
    const std::chrono::year_month_day ymd {
        std::chrono::year {parts.year},
        std::chrono::month {parts.month},
        std::chrono::day {parts.day}};
    if (!ymd.ok()) { return false; }
    const std::chrono::sys_days sd {ymd};
    out = std::chrono::local_days {sd.time_since_epoch()};
    return true;
}

#else

inline bool local_date_from_time_point(std::chrono::system_clock::time_point point,
                                       std::chrono::local_days& out) noexcept
{
    try
    {
        out = std::chrono::floor<std::chrono::days>(
            std::chrono::zoned_time {std::chrono::current_zone(), point}.get_local_time());
        return true;
    }
    catch (...)
    {
        return false;
    }
}

#endif

} // namespace ink_log_time_detail
