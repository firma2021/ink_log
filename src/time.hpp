#pragma once

#include "time_backend.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#ifdef __linux__
    #include <pthread.h>
    #include <unistd.h>
#elif defined(__APPLE__) || defined(__unix__)
    #include <unistd.h>
#endif
#ifdef _WIN32
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <process.h>
    #include <windows.h>
#endif
// 已选定的时间后端：Linux libstdc++ / Windows MSVC 保留 std::chrono tzdb；
// Linux/macOS libc++ 使用 POSIX localtime_r（见 time_backend.hpp），不依赖
// libc++ 私有的 tzdb 开关，也不在 POSIX 分支引用 current_zone/zoned_time/get_info。
#if INK_LOG_TIME_BACKEND_CHRONO_TZDB && \
    (!defined(__cpp_lib_chrono) || (__cpp_lib_chrono < 201907L))
    #error "ink_log requires C++23 std::chrono time zone database support (current_zone/zoned_time/get_info); \
the selected chrono-tzdb backend is unavailable for this toolchain/standard library."
#endif

// ==========================================
// 高性能时间格式化（Howard Hinnant 日期算法 + 查表）
// ==========================================

// 高性能时间格式化器
// 核心优化:
//   1. Howard Hinnant 日期算法: 用 era/dayOfEra 纯整数运算替代 calendar 计算，
//      无分支、无浮点，比 std::format("{:%F}") 快约 10 倍
//   2. 秒级缓存: thread_local 缓存日期时间字符串，同一秒内只更新毫秒部分
//   3. 查表法: twoDigits/threeDigits/fourDigits 用预计算表代替 itoa/div
//   4. 时区缓存: thread_local 缓存 sys_info，仅在 DST 变更时重新查询

// 日期（包括星期几）每 400 年精确重复一次
// Howard Hinnant 日期算法
// 参考: http://howardhinnant.github.io/date_algorithms.html
struct TimeFormatter
{
    static void twoDigits(char* buf, int value) noexcept
    {
        static const char digits[] = "00010203040506070809"
                                     "10111213141516171819"
                                     "20212223242526272829"
                                     "30313233343536373839"
                                     "40414243444546474849"
                                     "50515253545556575859"
                                     "60616263646566676869"
                                     "70717273747576777879"
                                     "80818283848586878889"
                                     "90919293949596979899";

        if (value < 0 || value > 99) [[unlikely]]
        {
            buf[0] = buf[1] = '?';
            return;
        }
        std::memcpy(buf, &digits[value * 2], 2);
    }

    static void threeDigits(char* buf, int value) noexcept
    {
        if (value < 0 || value > 999) [[unlikely]]
        {
            buf[0] = buf[1] = buf[2] = '?';
            return;
        }
        buf[0] = '0' + (value / 100);
        twoDigits(buf + 1, value % 100);
    }

    static void fourDigits(char* buf, int value) noexcept
    {
        if (value < 0 || value > 9999) [[unlikely]]
        {
            buf[0] = buf[1] = buf[2] = buf[3] = '?';
            return;
        }
        buf[0] = '0' + (value / 1000);
        buf[1] = '0' + ((value / 100) % 10);
        twoDigits(buf + 2, value % 100);
    }

#if INK_LOG_TIME_BACKEND_CHRONO_TZDB
    static char* format_to(char* pos, std::chrono::system_clock::time_point point) noexcept
    {
        using namespace std::chrono;
        using namespace std::chrono_literals;

        // 时区偏移按小时缓存。
        //
        // 不能像以前那样用 `static const` 只算一次：进程运行期间可能跨过夏令时
        // 切换或时区法规变更，固定偏移会让之后所有日志的时间戳恒定偏差一小时，
        // 直接破坏事故排查时的时间线。
        // 也不能每条都查 current_zone()->get_info()：那是 libstdc++ 的时区库查询，
        // 实测约 200 ns，会让日志慢一个数量级。
        // 折中：按小时粒度缓存。偏移在整点边界才可能变化，最多延迟一小时发现切换，
        // 每天只多 24 次查询。
        static thread_local seconds cached_offset {};
        static thread_local sys_seconds offset_valid_at {sys_seconds::min()};

        const auto sys_duration = point.time_since_epoch();
        const sys_seconds sys_secs {duration_cast<seconds>(sys_duration)};

        if (sys_secs < offset_valid_at || sys_secs >= offset_valid_at + 1h) [[unlikely]]
        {
            cached_offset = duration_cast<seconds>(current_zone()->get_info(point).offset);
            offset_valid_at = floor<hours>(sys_secs);
        }

        static thread_local char timeString[24] = "1970-01-01 00:00:00.000";
        static thread_local seconds last_hour_base {};
        static thread_local seconds last_secs {};

        // 下游统一按 duration 运算
        const auto local_secs = sys_secs.time_since_epoch() + cached_offset;
        const auto local_ms =
            duration_cast<milliseconds>(sys_duration) + duration_cast<milliseconds>(cached_offset);

        if (local_secs < last_hour_base || local_secs >= last_hour_base + 3600s) [[unlikely]]
        {
            last_hour_base = duration_cast<seconds>(duration_cast<hours>(local_secs));
            last_secs = local_secs;

            const auto days_part = floor<days>(local_secs);
            const year_month_day ymd {local_days {days_part}};
            const hh_mm_ss hms {local_secs - days_part};

            fourDigits(timeString, static_cast<int>(ymd.year()));
            timeString[4] = '-';
            twoDigits(timeString + 5, static_cast<unsigned>(ymd.month()));
            timeString[7] = '-';
            twoDigits(timeString + 8, static_cast<unsigned>(ymd.day()));
            timeString[10] = ' ';
            twoDigits(timeString + 11, hms.hours().count());
            timeString[13] = ':';
            twoDigits(timeString + 14, hms.minutes().count());
            timeString[16] = ':';
            twoDigits(timeString + 17, hms.seconds().count());
            timeString[19] = '.';
        }
        else if (local_secs != last_secs) [[unlikely]]
        {
            last_secs = local_secs;

            const auto days_part = floor<days>(local_secs);
            const hh_mm_ss hms {local_secs - days_part};
            twoDigits(timeString + 14, hms.minutes().count());
            twoDigits(timeString + 17, hms.seconds().count());
        }

        const int millisecond = static_cast<int>((local_ms - local_secs).count());
        threeDigits(timeString + 20, millisecond);

        std::memcpy(pos, timeString, 23);
        return pos + 23;
    }
#else
    static char* format_to(char* pos, std::chrono::system_clock::time_point point) noexcept
    {
        using namespace std::chrono;
        static thread_local seconds cached_secs {seconds::min()};
        static thread_local bool cache_valid = false;
        static thread_local char timeString[24] = "1970-01-01 00:00:00.000";

        const auto floored = floor<seconds>(point);
        const seconds secs = floored.time_since_epoch();
        if (!cache_valid || secs != cached_secs) [[unlikely]]
        {
            ink_log_time_detail::LocalTimeParts parts {};
            if (!ink_log_time_detail::local_time_parts(point, parts))
            {
                cache_valid = false;
                cached_secs = seconds::min();
                std::memcpy(pos, ink_log_time_detail::kInvalidFormattedTime, 23);
                return pos + 23;
            }

            fourDigits(timeString, parts.year);
            timeString[4] = '-';
            twoDigits(timeString + 5, static_cast<int>(parts.month));
            timeString[7] = '-';
            twoDigits(timeString + 8, static_cast<int>(parts.day));
            timeString[10] = ' ';
            twoDigits(timeString + 11, static_cast<int>(parts.hour));
            timeString[13] = ':';
            twoDigits(timeString + 14, static_cast<int>(parts.minute));
            timeString[16] = ':';
            twoDigits(timeString + 17, static_cast<int>(parts.second));
            timeString[19] = '.';
            cached_secs = secs;
            cache_valid = true;
        }

        const auto subsecond = duration_cast<milliseconds>(point - floored).count();
        if (subsecond < 0 || subsecond > 999) [[unlikely]]
        {
            std::memcpy(pos, ink_log_time_detail::kInvalidFormattedTime, 23);
            return pos + 23;
        }
        threeDigits(timeString + 20, static_cast<int>(subsecond));

        std::memcpy(pos, timeString, 23);
        return pos + 23;
    }
#endif
};


inline int process_id()
{
#ifdef __linux__
    return ::getpid();
#elif defined(_WIN32)
    return ::_getpid();
#elif defined(__APPLE__) || defined(__unix__)
    return ::getpid();
#else
    return 0;
#endif
}

/// 线程 ID 缓存：每线程只格式化一次，后续零开销
/// Linux 优先使用 gettid()（内核级 TID），否则回退到 std::thread::id
/// 使用固定大小 char 数组避免堆分配
inline std::string_view thread_id() noexcept
{
#ifdef __linux__
    static thread_local char tid_buf[16];
    static thread_local std::string_view tid = []()
    {
        auto [ptr, ec] = std::to_chars(tid_buf, tid_buf + sizeof(tid_buf), ::gettid());
        return std::string_view {tid_buf, static_cast<std::size_t>(ptr - tid_buf)};
    }();
    return tid;
#else
    static thread_local const std::string tid = []
    {
        std::ostringstream oss;
        oss << std::this_thread::get_id();
        return std::move(oss).str();
    }();
    return tid;
#endif
}

/// 数值型线程 ID（仅生产者元数据快照使用）；每线程只取一次 gettid/hash。
inline std::uint64_t thread_numeric_id() noexcept
{
#ifdef __linux__
    static thread_local const std::uint64_t tid = static_cast<std::uint64_t>(::gettid());
    return tid;
#else
    static thread_local const std::uint64_t tid =
        static_cast<std::uint64_t>(std::hash<std::thread::id> {}(std::this_thread::get_id()));
    return tid;
#endif
}

// ==========================================
// 线程名：排查多线程问题时，“哪个线程”比线程 id 有用得多。
//
//   ink_log::set_thread_name("io-worker");
//   TotalPattern 里的 ThreadName 字段会输出它。
//
// 线程名按线程存储，固定长度，不分配内存；同时尽力同步到 OS
// （Linux pthread_setname_np 上限 15 字节）。
// ==========================================
namespace ink_log
{

inline constexpr std::size_t kThreadNameCapacity = 32;

namespace detail
{

// 每个线程一块固定缓冲；读写共享同一份存储。
inline char* thread_name_buffer() noexcept
{
    static thread_local char buffer[kThreadNameCapacity] {};
    return buffer;
}

} // namespace detail

// 当前线程名；未命名时为空字符串。
inline std::string_view thread_name() noexcept
{
    const auto* buffer = detail::thread_name_buffer();
    return {buffer, std::char_traits<char>::length(buffer)};
}

inline void set_thread_name(std::string_view name) noexcept
{
    auto* buffer = detail::thread_name_buffer();
    const auto n = std::min(name.size(), kThreadNameCapacity - 1);
    if (n > 0) { std::memcpy(buffer, name.data(), n); }
    buffer[n] = '\0';

#ifdef __linux__
    // Linux 内核限制 16 字节（含结尾 NUL），超出会被截断
    ::pthread_setname_np(::pthread_self(), buffer);
#elif defined(_WIN32)
    // Windows 10 1607+：动态解析 SetThreadDescription，缺失时静默退化为仅 TLS 缓冲。
    // 使用 UTF-8 → UTF-16 转换；函数不可用时不影响日志线程名语义。
    wchar_t wide[kThreadNameCapacity];
    const int wide_len =
        ::MultiByteToWideChar(CP_UTF8, 0, buffer, -1, wide, static_cast<int>(kThreadNameCapacity));
    if (wide_len > 0)
    {
        using SetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
        static const auto set_thread_description = []() noexcept -> SetThreadDescriptionFn
        {
            HMODULE const module = ::GetModuleHandleW(L"kernel32.dll");
            if (module == nullptr) { return nullptr; }
            return reinterpret_cast<SetThreadDescriptionFn>(
                ::GetProcAddress(module, "SetThreadDescription"));
        }();
        if (set_thread_description != nullptr)
        {
            (void)set_thread_description(::GetCurrentThread(), wide);
        }
    }
#endif
}

} // namespace ink_log
