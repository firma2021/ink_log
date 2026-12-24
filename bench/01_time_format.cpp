#include "log.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>

using namespace std::chrono;

// ==========================================
// 方式1: TimeFormatter::format_to（Hinnant算法 + 查表 + 时区缓存）
// ==========================================
static void bench_time_formatter()
{
    constexpr int N = 1'000'000;
    char buf[64];

    auto start = system_clock::now();
    for (int i = 0; i < N; ++i)
    {
        auto now = system_clock::now();
        TimeFormatter::format_to(buf, now);
    }
    auto end = system_clock::now();

    auto ms = duration_cast<milliseconds>(end - start).count();
    printf("TimeFormatter::format_to  : %4lld ms  (%s)\n", ms, buf);
}

// ==========================================
// 方式2: 纯 std::format_to chrono 格式化
// ==========================================
static void bench_format_to_chrono()
{
    constexpr int N = 1'000'000;
    char buf[64];

    auto start = system_clock::now();
    for (int i = 0; i < N; ++i)
    {
        auto now = system_clock::now();
        auto pos = std::format_to(buf, "{:%Y-%m-%d %H:%M:%S}", now);
        *pos = '\0';
    }
    auto end = system_clock::now();

    auto ms = duration_cast<milliseconds>(end - start).count();
    printf("std::format_to chrono     : %4lld ms  (%s)\n", ms, buf);
}

// ==========================================
// 方式3: std::format_to + zoned_time（本地时区）
// 独立依赖：仅 chrono-tzdb 时间后端可用；Linux/macOS libc++ 的 POSIX
// localtime_r 后端没有 tzdb API，本对比方法在可选 benchmark 中跳过。
// ==========================================
#if INK_LOG_TIME_BACKEND_CHRONO_TZDB
static void bench_format_to_zoned()
{
    constexpr int N = 1'000'000;
    char buf[64];
    static const auto* zone = current_zone();

    auto start = system_clock::now();
    for (int i = 0; i < N; ++i)
    {
        auto now = system_clock::now();
        auto pos = std::format_to(buf, "{:%Y-%m-%d %H:%M:%S}", zoned_time{zone, now});
        *pos = '\0';
    }
    auto end = system_clock::now();

    auto ms = duration_cast<milliseconds>(end - start).count();
    printf("std::format_to zoned_time : %4lld ms  (%s)\n", ms, buf);
}
#endif

// ==========================================
// 方式4: TimeFormatter UTC（无时区偏移，作为基线）
// ==========================================
static void bench_time_formatter_utc()
{
    constexpr int N = 1'000'000;
    char buf[64];

    auto start = system_clock::now();
    for (int i = 0; i < N; ++i)
    {
        auto now = system_clock::now();
        // UTC 基线：从 time_point 直接分解，不经时区转换
        const auto day_point = floor<days>(now);
        const year_month_day ymd {day_point};
        const hh_mm_ss hms {now - day_point};
        const auto millisecond = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;

        TimeFormatter::fourDigits(buf, static_cast<int>(ymd.year()));
        buf[4] = '-';
        TimeFormatter::twoDigits(buf + 5, static_cast<unsigned>(ymd.month()));
        buf[7] = '-';
        TimeFormatter::twoDigits(buf + 8, static_cast<unsigned>(ymd.day()));
        buf[10] = ' ';
        TimeFormatter::twoDigits(buf + 11, static_cast<int>(hms.hours().count()));
        buf[13] = ':';
        TimeFormatter::twoDigits(buf + 14, static_cast<int>(hms.minutes().count()));
        buf[16] = ':';
        TimeFormatter::twoDigits(buf + 17, static_cast<int>(hms.seconds().count()));
        buf[19] = '.';
        TimeFormatter::threeDigits(buf + 20, static_cast<int>(millisecond));
        buf[23] = '\0';
    }
    auto end = system_clock::now();

    auto ms = duration_cast<milliseconds>(end - start).count();
    printf("TimeFormatter UTC (no tz) : %4lld ms  (%s)\n", ms, buf);
}

int main()
{
    // 预热
    {
        char buf[64];
        auto now = system_clock::now();
        TimeFormatter::format_to(buf, now);
        std::format_to(buf, "{:%Y-%m-%d %H:%M:%S}", now);
#if INK_LOG_TIME_BACKEND_CHRONO_TZDB
        std::format_to(buf, "{:%Y-%m-%d %H:%M:%S}", zoned_time{current_zone(), now});
#endif
    }

    printf("=== 日期时间格式化性能对比 (1,000,000 次) ===\n\n");

    bench_time_formatter_utc();
    bench_time_formatter();
    bench_format_to_chrono();
#if INK_LOG_TIME_BACKEND_CHRONO_TZDB
    bench_format_to_zoned();
#else
    printf("std::format_to zoned_time : unavailable on %s backend (skipped independent chrono-tzdb dependency)\n",
           ink_log_time_detail::backend_name());
#endif

    return 0;
}
