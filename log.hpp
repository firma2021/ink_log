// ============================================================================
//  单一头文件，由 amalgamate.py 自动生成。
//  请勿直接编辑——请修改模块化源码后重新生成。
//  主头文件: src/log.hpp
// ============================================================================

#pragma once


// ink_log modular source tree. Regenerate the single-header
// log.hpp with:  python3 amalgamate.py src/log.hpp -o log.hpp
//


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

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <source_location>
#include <string>
#include <string_view>
template <size_t N>
struct StringLiteral
{
    char data[N] {};
    constexpr StringLiteral(const char (&str)[N]) noexcept { std::copy_n(str, N, data); }
    [[nodiscard]] constexpr std::string_view view() const noexcept { return {data, N - 1}; }
};

// ==========================================
// 位置文本的编译期构造
//
// 宏路径要把 "file:line in function" 在调用点拼成静态字符串。这里不用
// 固定大小的缓冲区，而是先算出精确长度，再用正好那么大的数组（LocText<N>）。
//
// 为什么不能用一个固定容量（如 128/512）的缓冲区：
//   static constexpr 对象有完整对象表示，且 view() 返回指向其内部的 string_view，
//   编译器必须把整个数组连同零填充发射进 .rodata。
//   实测 512 字节缓冲区 → 每个 LOG_* 调用点占 544 字节 .rodata；
//   128 → 160 字节；而定长精确版本只占 实际文本长度 + 对齐（实测 30~40 字节）。
//   GCC/Clang 在 -O1/-O2/-O3/-Os 下都不会只发射有效前缀。
//
// 为什么不用"存指针 + 编译期算好的偏移量"（Quill 的做法）：
//   那样每次日志都要逐段 memcpy + 两次整数转字符；而定长文本只需一次 memcpy。
//   实测 8 调用点轮换：逐段格式化 ~21 ns，定长文本 ~1.5 ns。
//   Quill 能那样做是因为它本来就要为每个调用点存 MacroMetadata（格式串/level/tags），
//   位置信息只是搭了顺风车；本库没有这样的额外对象。
// ==========================================
namespace detail {
// 十进制位数（行号），编译期用
constexpr std::size_t digits10(std::size_t value) noexcept
{
    std::size_t n = 1;
    while (value >= 10)
    {
        value /= 10;
        ++n;
    }
    return n;
}

// 位置文本的各个组成部分。constexpr 版本供编译期使用；
// 运行期路径用下面的 source_file_basename（strrchr 更快）。
//
// 不包含列号（std::source_location::column()）：
//   1. 规范只保证它是 "An implementation-defined value denoting some offset
//      from the start of the line"，未要求 1-based，也未要求指向具体 token；
//      不同编译器给出的数字含义可以不同，跨编译器/跨版本不可比。
//   2. 人类阅读时用不到：看到 foo.cpp:142 就能跳转，不需要列。
//   3. 工具链不消费：IDE、编译器诊断、日志分析工具都按 file:line 索引。
//   4. 主流库也都不输出列号（Quill/spdlog/haclog/xtr 的位置字段均只有
//      file/function/line），列号没有 __LINE__ 那样的标准宏对应物。
struct LocParts
{
    std::string_view basename;
    const char* function;
    std::size_t function_len;
    std::uint32_t line;
};

constexpr LocParts loc_parts(std::source_location loc) noexcept
{
    const char* file = loc.file_name();
    std::size_t len = 0;
    while (file[len] != '\0') { ++len; }

    std::size_t i = len;
    while (i > 0)
    {
        const char c = file[i - 1];
        if (c == '/' || c == '\\') { break; }
        --i;
    }

    const char* func = loc.function_name();
    std::size_t func_len = 0;
    if (func != nullptr)
    {
        while (func[func_len] != '\0') { ++func_len; }
    }

    return {std::string_view {file + i, len - i},
            func,
            func_len,
            static_cast<std::uint32_t>(loc.line())};
}

// "basename:line in function" 的精确字符数
constexpr std::size_t loc_text_length(const LocParts& p) noexcept
{
    return p.basename.size() + 1 + digits10(p.line) + 4 + p.function_len;
}
} // namespace detail

// 编译期求出该调用点位置文本的精确长度，用作 LocText 的模板实参
consteval std::size_t loc_text_size(std::source_location loc) noexcept
{
    return detail::loc_text_length(detail::loc_parts(loc));
}

// 定长位置文本：N 就是实际文本长度，没有零填充、没有截断上限
template <std::size_t N>
struct LocText
{
    char data[N] {};

    consteval explicit LocText(std::source_location loc)
    {
        const auto parts = detail::loc_parts(loc);
        std::size_t k = 0;

        for (char c : parts.basename) { data[k++] = c; }
        data[k++] = ':';

        // 手写十进制：位数已知，直接按高位到低位写入
        auto put_num = [&](std::uint32_t value)
        {
            const std::size_t n = detail::digits10(value);
            for (std::size_t d = 0; d < n; ++d)
            {
                const std::size_t remaining = n - 1 - d;
                std::uint32_t divisor = 1;
                for (std::size_t j = 0; j < remaining; ++j) { divisor *= 10; }
                data[k++] = static_cast<char>('0' + (value / divisor) % 10);
            }
        };
        put_num(parts.line);
        data[k++] = ' ';
        data[k++] = 'i';
        data[k++] = 'n';
        data[k++] = ' ';
        for (std::size_t i = 0; i < parts.function_len; ++i) { data[k++] = parts.function[i]; }

        // 编译期自检：写入长度必须恰好等于 N。
        // 若 loc_text_size 与这里的拼法不一致，常量求值失败 → 编译错误，
        // 而不是运行期越界。
        if (k != N) { throw "LocText: size mismatch"; }
    }

    [[nodiscard]] constexpr std::string_view view() const noexcept { return {data, N}; }
};

// ==========================================
// SourceLocData：双模源位置数据
// 宏路径：预格式化的 string_view（编译期常量，零运行时开销）
// 无宏路径：std::source_location（运行时逐段格式化，零 heap allocation）
// ==========================================
struct SourceLocData
{
    std::string_view preformatted {}; // 宏路径：直接 memcpy
    std::source_location loc {};      // 无宏路径：逐段格式化

    // 宏路径构造：预格式化字符串（来自 consteval LocText<N>）
    constexpr SourceLocData(std::string_view sv) noexcept : preformatted(sv), loc() {}

    // 无宏路径构造：原始 source_location（运行时逐段格式化）
    constexpr SourceLocData(std::source_location l) noexcept : preformatted(), loc(l) {}

    [[nodiscard]] bool is_preformatted() const noexcept { return !preformatted.empty(); }
};

// ==========================================
// format_from_source_location：将 source_location 逐段格式化到输出缓冲区
// 无中间 std::string 分配，零 heap allocation
// 格式与 LocText<N> 一致：filename:line in function
// ==========================================
// 有界输出游标：每段写入都裁剪到剩余空间，尾部空间不足时安全截断
struct SourceLocWriter
{
    char* pos;
    std::ptrdiff_t remaining;

    void put(const char* src, std::size_t len) noexcept
    {
        const auto n = std::min(static_cast<std::ptrdiff_t>(len), remaining);
        if (n > 0)
        {
            std::memcpy(pos, src, static_cast<std::size_t>(n));
            pos += n;
            remaining -= n;
        }
    }

    void put(std::string_view sv) noexcept { put(sv.data(), sv.size()); }

    // 手写十进制：行号是 1..99999 量级的小整数，
    // to_chars 的通用实现比这里的倒序取模略慢（bench 实测约 3~4 ns/条）。
    void put_num(std::uint_least32_t value) noexcept
    {
        char tmp[10];
        int len = 0;
        do
        {
            tmp[len++] = static_cast<char>('0' + value % 10);
            value /= 10;
        } while (value != 0);
        // tmp 是倒序的；截断时必须保留高位数字，与逐段 memcpy 的语义一致
        const int keep = std::min(len, static_cast<int>(remaining));
        for (int i = 0; i < keep; ++i) { pos[i] = tmp[len - 1 - i]; }
        pos += keep;
        remaining -= keep;
    }
};

// 取路径最后一段。
//
// 为什么不用 std::filesystem::path：构造 path 对象 + preferred_separator 分支，
// bench 实测比这里慢约 6 ns/条。
//
// 为什么用 strrchr 而不是 "strlen + 反向扫描"：strrchr 由 libc 按机器字优化，
// 且不需要先算出总长度，实测快约 2 ns。
//
// 分隔符的处理：只在当前平台认自己的分隔符，而不是每次都同时查 '/' 和 '\\'。
//   - 每次多查一个字符要额外一次整串扫描，实测 +5 ns（6.8 → 12.0 ns）
//   - 编译器给出的 file_name() 一定是本机风格，不会跨平台混用
//   - Windows 用 '\\'（也接受 '/'，因为 MSVC 两种都认），POSIX 只用 '/'
// 若把两个 strrchr 的返回值直接比较（fwd > back）则在其中一个为 nullptr 时
// 违反 [expr.rel]/4（两指针须指向同一数组），是未定义行为 —— ASan 会报
// invalid-pointer-pair。这里改为编译期分支，既避免 UB 又不付运行时成本。
inline std::string_view source_file_basename(const char* file) noexcept
{
    if (file == nullptr) { return {}; }
#if defined(_WIN32)
    const char* sep = std::strrchr(file, '\\');
    if (const char* alt = std::strrchr(file, '/'); alt != nullptr && (sep == nullptr || alt > sep))
    {
        sep = alt;
    }
#else
    const char* sep = std::strrchr(file, '/');
#endif
    const char* base = sep != nullptr ? sep + 1 : file; // 无分隔符：整个串就是文件名
    return {base, std::char_traits<char>::length(base)};
}

inline char* format_from_source_location(char* pos, char* end, std::source_location loc) noexcept
{
    SourceLocWriter out {pos, end - pos};

    out.put(source_file_basename(loc.file_name()));
    out.put(":", 1);
    out.put_num(loc.line());
    out.put(" in ", 4);
    if (const char* func = loc.function_name(); func != nullptr)
    {
        out.put(func, std::char_traits<char>::length(func));
    }

    return out.pos;
}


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

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

// Step 06C-1：可选异步帧元数据（事件时间 + 生产者线程快照）与消费端视图。
// 仅在编译期 Sinks 需求启用时写入帧；未启用路径帧布局与旧布局逐字节一致。
struct RecordMetadataView
{
    std::chrono::system_clock::time_point event_time {};
    bool has_event_time = false;
    std::uint64_t producer_thread_id = 0;
    std::string_view producer_thread_name {};
};

// Step 06B/06C-2：非拥有的单条已消费消息视图。
// - message / logger_name / producer_thread_name 是不拥有内存的 string_view；
// - source 含 source_location 或指向静态文本的 preformatted view；
// - event_time 指向当前消息元数据中的事件时间（若记录计划不需要则可为 nullptr）；
// - valid=false 表示格式化异常，raw-record Sink 不得写出半条/空壳记录；
// - 只在当前消息分发期间有效，禁止放入 SPSC / Sink 成员 / 跨消息保存。
struct LogRecordView
{
    LogLevel level = LogLevel::trace;
    std::string_view message {};
    SourceLocData source {std::string_view {}};
    std::string_view logger_name {};
    std::chrono::system_clock::time_point const* event_time = nullptr;
    std::string_view producer_thread_name {};
    std::uint64_t producer_thread_id = 0;
    bool valid = true;
};

// 生产者线程名快照容量与 ink_log::kThreadNameCapacity 一致（32B，含 NUL）。
inline constexpr std::size_t kRecordProducerThreadNameCapacity = 32;

template <bool WithEventTime, bool WithProducerThread>
struct FrameMetadataLayout
{
    static constexpr std::size_t event_time_bytes =
        WithEventTime ? sizeof(std::chrono::system_clock::time_point) : 0;
    static_assert(!WithEventTime ||
                  (sizeof(std::chrono::system_clock::time_point) <= 8 &&
                   std::is_trivially_copyable_v<std::chrono::system_clock::time_point>));
    static constexpr std::size_t producer_thread_id_bytes =
        WithProducerThread ? sizeof(std::uint64_t) : 0;
    static constexpr std::size_t producer_thread_name_bytes =
        WithProducerThread ? kRecordProducerThreadNameCapacity : 0;
    static constexpr std::size_t producer_thread_id_offset = event_time_bytes;
    static constexpr std::size_t producer_thread_name_offset =
        event_time_bytes + producer_thread_id_bytes;
    static constexpr std::size_t size =
        event_time_bytes + producer_thread_id_bytes + producer_thread_name_bytes;
};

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

// ==========================================
// Step 08B-1：legacy-compatible raw-only Pattern 安全分类与消息截断 helper
//
// 唯一生产分类来源：
// - 只有“恰好一个 Message 且位于最后 + 前置字段为固定长度安全 header 集合 +
//   header 可在 1024B 预算内容纳”的 Pattern 才允许 raw-only 跳过 format_pattern；
// - legacy raw message 仍保持当前 body_view 去掉尾部换行的逐字节语义；
// - 不引入 raw_message 字段/native 语义；unsafe Pattern 回退完整 Pattern。
// ==========================================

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

#include <cstring>
#include <string_view>
// ==========================================
// 多行消息的行前缀重放
//
// 日志消息可能包含换行（异常堆栈、格式化后的多行文本）。若只输出一次
// header，后续行就没有时间/级别/位置前缀，排查时难以归属到具体记录。
// 因此首行输出完整消息，之后每一行都重新加上 header 前缀。
//
// ConsoleSink 与 FileSink 都需要这套逻辑，差异仅在于"如何写一段字节"
// （前者要按颜色逐段包裹，后者用无锁 fwrite）。这里把差异收敛成一个
// 写入回调，循环本身只保留一份。
// ==========================================
namespace detail
{

// 判断消息体是否含任意换行（保留给直接调用/单测的诊断语义）。
[[nodiscard]] inline bool body_has_newline(const FormattedMsg& msg) noexcept
{
    if (msg.header_len <= 0) { return false; }
    const auto* body = msg.buf + msg.header_len;
    const auto body_len = static_cast<std::size_t>(msg.total_len - msg.header_len);
    return std::memchr(body, '\n', body_len) != nullptr;
}

// 是否需要在多行路径中重放后续行：正文末尾的单个换行只是行终止符，不会产生
// 额外的一行（replay_body_lines 对单独尾换行不写出任何后续行）。忽略该终止
// 换行后仍存在内部换行时才需要拆分 header/body 分多次写入，避免所有普通
// 单行日志都走多行路径从而每条额外多一次 fwrite。
[[nodiscard]] inline bool body_has_replayable_newline(const FormattedMsg& msg) noexcept
{
    if (msg.header_len <= 0 || msg.total_len <= msg.header_len) { return false; }
    const auto* body = msg.buf + msg.header_len;
    auto body_len = static_cast<std::size_t>(msg.total_len - msg.header_len);
    if (body_len > 0 && body[body_len - 1] == '\n') { --body_len; }
    return body_len > 0 && std::memchr(body, '\n', body_len) != nullptr;
}

// 逐行重放。
//
// write_line(header, line) 每遇到 body 中一个换行之后的"下一行"调用一次：
//   - header 为本条消息的前缀视图
//   - line 为本行内容，含行尾换行符（若有）
//
// 语义：
//   - 只处理 body（header_len 之后的部分）
//   - 末尾若是单独一个换行，不产生空行
//   - 行长度包含该行的 '\n'，保证换行符原样保留
//   - 每一行恰好被重放一次，不跳行、不重复
template <typename WriteLine>
void replay_body_lines(const FormattedMsg& msg, WriteLine&& write_line)
{
    const auto header = msg.header_view();
    const auto body = msg.body_view();

    std::size_t line_begin = 0;
    while (line_begin < body.size())
    {
        const auto nl = body.find('\n', line_begin);
        if (nl == std::string_view::npos) { break; } // 最后一行没有换行符：它已随首行输出

        line_begin = nl + 1;
        if (line_begin >= body.size()) { break; } // 末尾换行，没有后续行

        const auto line_end_nl = body.find('\n', line_begin);
        const std::size_t line_len = (line_end_nl == std::string_view::npos)
                                         ? body.size() - line_begin
                                         : line_end_nl - line_begin + 1;
        write_line(header, body.substr(line_begin, line_len));

        // 下一次从本行之后开始；若本行没有换行符，说明已是最后一行
        if (line_end_nl == std::string_view::npos) { break; }
        line_begin = line_end_nl; // 下次循环的 find 会从这里的 '\n' 重新开始
    }
}

// 首行内容：body 到第一个换行（含）为止。
//
// 多行输出必须只写首行：后续行由 replay_body_lines 单独加前缀重放。
// 若这里写整个 body，其余行会出现两次。
[[nodiscard]] inline std::string_view first_body_line(const FormattedMsg& msg) noexcept
{
    const auto body = msg.body_view();
    const auto nl = body.find('\n');
    return (nl == std::string_view::npos) ? body : body.substr(0, nl + 1);
}

} // namespace detail

#include <charconv>
#include <concepts>
#include <cstdio>
#include <format>
#include <iterator>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

// ==========================================
// ink_log::echo —— console.log 风格的最小打印接口
//
//   ink_log::echo("hello", 42, 3.14);
//   // hello 42 3.14
//
// 语义：
//   - 参数之间一个空格
//   - 末尾一个换行
//   - 每个参数按 std::format("{}") 格式化
//
// 命名：不用 print，避免与 C++23 的 std::print 在 `using namespace ink_log`
// 之后产生歧义；echo 与 shell 的 echo 语义一致。
//
// 格式化分派（按成本从低到高）：
//   1. 字符串类（string / string_view / const char*）：直接 append，零解析
//   2. 整数、浮点：to_chars 到栈缓冲，无堆分配、无格式串解析
//   3. 其他可格式化类型（容器、自定义 formatter）：退回 std::format_to
//
// 为什么值得分派：变参接口无法用编译期格式串，每个参数都要单独格式化。
// 实测纯 std::format_to 路径 55–105 ns/参数，to_chars 路径 11.5 ns，
// 而字符串参数占日志参数的大多数。
//
// 容器支持：
//   GCC 14+ / libstdc++ 的 std::format 原生支持 range，
//   `std::format("{}", std::vector<int>{1,2,3})` 直接产出 "[1, 2, 3]"，
//   走上面第 3 条路径（退回 std::format_to）。
// ==========================================

namespace ink_log {

namespace detail {

template <typename T>
inline constexpr bool is_formattable_v = std::formattable<std::remove_cvref_t<T>, char>;

template <typename T>
inline constexpr bool is_string_like_v =
    std::is_same_v<std::remove_cvref_t<T>, std::string> ||
    std::is_same_v<std::remove_cvref_t<T>, std::string_view>;

template <typename T>
inline constexpr bool is_c_string_v =
    std::is_pointer_v<std::decay_t<T>> &&
    std::is_same_v<char, std::remove_cv_t<std::remove_pointer_t<std::decay_t<T>>>>;

template <typename T>
inline constexpr bool is_char_array_v =
    std::is_array_v<std::remove_cvref_t<T>> &&
    std::is_same_v<char, std::remove_cv_t<std::remove_extent_t<std::remove_cvref_t<T>>>>;

// 整数 / 浮点：走 to_chars（无格式串解析）
template <typename T>
inline constexpr bool use_to_chars_v =
    (std::is_integral_v<std::remove_cvref_t<T>> &&
     !std::is_same_v<std::remove_cvref_t<T>, bool> &&
     !std::is_same_v<std::remove_cvref_t<T>, char>) ||
    std::is_floating_point_v<std::remove_cvref_t<T>>;

// 追加一个参数到 out
template <typename T>
void append_one(std::string& out, T&& value)
{
    using D = std::remove_cvref_t<T>;

    if constexpr (is_c_string_v<T>)
    {
        if (value == nullptr) { out += "(null)"; }
        else { out += value; }
    }
    else if constexpr (is_char_array_v<T>)
    {
        // 字面量：长度编译期已知，直接 append，避免 strlen
        constexpr auto extent = std::extent_v<std::remove_cvref_t<T>>;
        std::size_t len = 0;
        while (len < extent && value[len] != '\0') { ++len; }
        out.append(value, len);
    }
    else if constexpr (is_string_like_v<T>)
    {
        out += value;
    }
    else if constexpr (std::is_same_v<D, bool>)
    {
        out += value ? "true" : "false";
    }
    else if constexpr (std::is_same_v<D, char>)
    {
        out.push_back(value);
    }
    else if constexpr (use_to_chars_v<D>)
    {
        char buffer[64];
        const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
        if (result.ec == std::errc {}) { out.append(buffer, result.ptr); }
        else
        {
            // 理论不可达（to_chars 对内置数值类型要么成功，要么缓冲不足）
            std::format_to(std::back_inserter(out), "{}", value);
        }
    }
    else if constexpr (is_formattable_v<D>)
    {
        std::format_to(std::back_inserter(out), "{}", std::forward<T>(value));
    }
    else
    {
        out += "<unformattable>";
    }
}

} // namespace detail

// 把参数用空格连接，末尾不加换行
template <typename... Args>
std::string to_line(Args&&... args)
{
    std::string out;
    // 粗估容量：每参数 8 字节 + 空格，减少中途扩容
    out.reserve(sizeof...(Args) * 9);

    bool first = true;
    auto one = [&](auto&& value)
    {
        if (!first) { out.push_back(' '); }
        first = false;
        detail::append_one(out, std::forward<decltype(value)>(value));
    };

    (one(std::forward<Args>(args)), ...);
    return out;
}

// 输出到 stdout
template <typename... Args>
void echo(Args&&... args)
{
    auto line = to_line(std::forward<Args>(args)...);
    line.push_back('\n');
    std::fwrite(line.data(), 1, line.size(), stdout);
}

// 输出到 stderr（立即 flush，保证崩溃前的错误可见）
template <typename... Args>
void eecho(Args&&... args)
{
    auto line = to_line(std::forward<Args>(args)...);
    line.push_back('\n');
    std::fwrite(line.data(), 1, line.size(), stderr);
    std::fflush(stderr);
}

} // namespace ink_log

#include <tuple>
#include <type_traits>
// ==========================================
// SinkList：编译期 Sink 类型列表
// 用法: SinkList<ConsoleSink>, SinkList<ConsoleSink, FileSink>
// ==========================================
template <typename... SinkTypes>
struct SinkList
{};

// 从 SinkList 提取 std::tuple 类型
template <typename SinkListType>
struct SinkTupleOf;

template <typename... SinkTypes>
struct SinkTupleOf<SinkList<SinkTypes...>>
{
    using type = std::tuple<SinkTypes...>;
};

template <typename SinkListType>
using SinkTuple_t = typename SinkTupleOf<SinkListType>::type;

// 编译期写单个 Sink：优先匹配 write<Level>(msg, handler) 模板，否则退化为 write(msg, handler)
template <LogLevel Level, typename Sink>
void sink_write(Sink& sink, const FormattedMsg& msg, ErrorHandler const& handler)
{
    if constexpr (requires { sink.template write<Level>(msg, handler); })
    {
        sink.template write<Level>(msg, handler);
    }
    else
    {
        sink.write(msg, handler);
    }
}

template <LogLevel Level, typename Tuple>
void write_all_sinks(Tuple& sinks, const FormattedMsg& msg, ErrorHandler const& handler)
{
    std::apply([&](auto&... s) { (sink_write<Level>(s, msg, handler), ...); }, sinks);
}

template <typename Tuple>
void write_all_sinks_runtime(Tuple& sinks, const FormattedMsg& msg, ErrorHandler const& handler)
{
    std::apply([&](auto&... s) { (s.write(msg, handler), ...); }, sinks);
}

// Step 06C-1：事件元数据感知的 Sink（显式提供 write(meta, msg, handler)）优先接收
// RecordMetadataView；其他 Sink 保持旧 write(FormattedMsg, handler) 调用方式。
template <typename SinkType>
concept RecordMetadataSink = requires (SinkType& sink,
                                      const RecordMetadataView& meta,
                                      const FormattedMsg& msg,
                                      ErrorHandler const& handler) {
    { sink.write(meta, msg, handler) } -> std::same_as<void>;
};

template <typename Tuple>
struct TupleHasRecordMetadataSink;

template <typename... SinkTypes>
struct TupleHasRecordMetadataSink<std::tuple<SinkTypes...>>
    : std::bool_constant<(RecordMetadataSink<SinkTypes> || ...)>
{};

template <typename Tuple>
inline constexpr bool tuple_has_record_metadata_sink_v =
    TupleHasRecordMetadataSink<Tuple>::value;

template <typename SinkType>
void sink_write_runtime_meta(SinkType& sink,
                             const FormattedMsg& msg,
                             const RecordMetadataView& meta,
                             ErrorHandler const& handler)
{
    if constexpr (RecordMetadataSink<SinkType>) { sink.write(meta, msg, handler); }
    else { sink.write(msg, handler); }
}

template <typename Tuple>
void write_all_sinks_runtime(Tuple& sinks,
                             const FormattedMsg& msg,
                             const RecordMetadataView& meta,
                             ErrorHandler const& handler)
{
    std::apply([&](auto&... s) { (sink_write_runtime_meta(s, msg, meta, handler), ...); },
               sinks);
}

template <typename Tuple>
void flush_all_sinks(Tuple& sinks, ErrorHandler const& handler)
{
    std::apply([&](auto&... s) { (s.flush(handler), ...); }, sinks);
}

// Step 07A：sync 优先调用 Sink::sync(handler)，旧 Sink 仅实现 flush 时退化为 flush。
template <typename SinkType>
void sink_sync(SinkType& sink, ErrorHandler const& handler)
{
    if constexpr (requires { sink.sync(handler); })
    {
        sink.sync(handler);
    }
    else
    {
        sink.flush(handler);
    }
}

template <typename Tuple>
void sync_all_sinks(Tuple& sinks, ErrorHandler const& handler)
{
    std::apply([&](auto&... s) { (sink_sync(s, handler), ...); }, sinks);
}

// 前向声明
class ConsoleSink;
class FileSink;

// 默认 Sink 列表：仅 ConsoleSink
using DefaultSinks = SinkList<ConsoleSink>;

// ==========================================
// Sink concept：任何具有 write(msg) / flush() 的类型都是 Sink
// ==========================================
// Sink concept：任何具有 write(msg, handler) / flush(handler) 的类型都是 Sink
// ==========================================
template <typename SinkType>
concept Sink = requires (SinkType sink, const FormattedMsg& msg, ErrorHandler const& handler) {
    { sink.write(msg, handler) } -> std::same_as<void>;
    { sink.flush(handler) } -> std::same_as<void>;
};

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <format>
#include <utility>
#ifdef _WIN32
    #include <io.h>
#else
    #include <unistd.h>
#endif
// noexcept 安全写入：失败时调用错误回调，绝不抛异常
inline void write_stream(const void* ptr,
                         std::size_t size,
                         std::size_t count,
                         FILE* stream,
                         ErrorHandler const& error_handler) noexcept
{
    const std::size_t total_bytes = size * count;
    std::size_t bytes_written = 0;

    while (bytes_written < total_bytes)
    {
        const auto* current_ptr = static_cast<const char*>(ptr) + bytes_written;
        const std::size_t remaining = total_bytes - bytes_written;
        const std::size_t written = std::fwrite(current_ptr, 1, remaining, stream);

        if (written < remaining) [[unlikely]]
        {
            if (std::ferror(stream))
            {
                const int saved_errno = errno;
                std::clearerr(stream);
                if (error_handler)
                {
                    error_handler(std::format("fwrite failed errno: {}, error: {}",
                                              saved_errno,
                                              std::strerror(saved_errno)));
                }
                return;
            }
            if (written == 0)
            {
                std::clearerr(stream);
                if (error_handler)
                {
                    error_handler("fwrite returned 0 bytes written without error");
                }
                return;
            }
        }

        bytes_written += written;
    }
}

// noexcept 安全刷新：失败时调用错误回调，绝不抛异常
inline void flush_stream(FILE* stream, ErrorHandler const& error_handler) noexcept
{
    if (std::fflush(stream) == EOF) [[unlikely]]
    {
        const int saved_errno {errno};
        std::clearerr(stream);
        if (error_handler)
        {
            error_handler(std::format("fflush failed errno: {}, error: {}",
                                      saved_errno,
                                      std::strerror(saved_errno)));
        }
    }
}

// ==========================================
// 无锁 I/O（来自 Chronicle）
// 后端消费者线程和 FileSink 的 FILE* 均为单写者，
// FILE* 内部锁完全是冗余开销，跳过可显著减少系统调用耗时
// Linux: fwrite_unlocked / fflush_unlocked (glibc)
// Windows: _fwrite_nolock / _fflush_nolock (MSVC)
// ==========================================
inline void write_stream_unlocked(const void* ptr,
                                  std::size_t size,
                                  std::size_t count,
                                  FILE* stream,
                                  ErrorHandler const& error_handler) noexcept
{
    const std::size_t total_bytes = size * count;
    std::size_t bytes_written = 0;

    while (bytes_written < total_bytes)
    {
        const auto* current_ptr = static_cast<const char*>(ptr) + bytes_written;
        const std::size_t remaining = total_bytes - bytes_written;
#if defined(__linux__) && defined(__GLIBC__)
        const std::size_t written = ::fwrite_unlocked(current_ptr, 1, remaining, stream);
#elif defined(_WIN32)
        const std::size_t written = ::_fwrite_nolock(current_ptr, 1, remaining, stream);
#else
        const std::size_t written = std::fwrite(current_ptr, 1, remaining, stream);
#endif
        if (written < remaining) [[unlikely]]
        {
            if (std::ferror(stream))
            {
                const int saved_errno = errno;
                std::clearerr(stream);
                if (error_handler)
                {
                    error_handler(std::format("fwrite_unlocked failed errno: {}, error: {}",
                                              saved_errno,
                                              std::strerror(saved_errno)));
                }
                return;
            }
            if (written == 0)
            {
                std::clearerr(stream);
                if (error_handler)
                {
                    error_handler("fwrite_unlocked returned 0 bytes written without error");
                }
                return;
            }
        }
        bytes_written += written;
    }
}

inline void flush_stream_unlocked(FILE* stream, ErrorHandler const& error_handler) noexcept
{
#if defined(__linux__) && defined(__GLIBC__)
    if (::fflush_unlocked(stream) == EOF) [[unlikely]]
#elif defined(_WIN32)
    if (::_fflush_nolock(stream) == EOF) [[unlikely]]
#else
    if (std::fflush(stream) == EOF) [[unlikely]]
#endif
    {
        const int saved_errno {errno};
        std::clearerr(stream);
        if (error_handler)
        {
            error_handler(std::format("fflush_unlocked failed errno: {}, error: {}",
                                      saved_errno,
                                      std::strerror(saved_errno)));
        }
    }
}

// Step 07A：把已 flush 的 FILE* 持久化到存储。调用方必须先完成 flush，并保证
// 没有并发的无锁写者（后台消费线程或 SyncLogger 互斥区内）。
inline void sync_file_stream(FILE* stream, ErrorHandler const& error_handler) noexcept
{
    if (stream == nullptr) { return; }
#if defined(_WIN32)
    const int fd = ::_fileno(stream);
    if (fd < 0) { return; }
    if (::_commit(fd) != 0) [[unlikely]]
    {
        const int saved_errno {errno};
        if (error_handler)
        {
            error_handler(std::format("_commit failed errno: {}, error: {}",
                                      saved_errno,
                                      std::strerror(saved_errno)));
        }
    }
#elif defined(__unix__) || defined(__APPLE__)
    const int fd = ::fileno(stream);
    if (fd < 0) { return; }
    if (::fsync(fd) != 0) [[unlikely]]
    {
        const int saved_errno {errno};
        if (error_handler)
        {
            error_handler(std::format("fsync failed errno: {}, error: {}",
                                      saved_errno,
                                      std::strerror(saved_errno)));
        }
    }
#else
    (void)error_handler;
#endif
}

#include <cstdio>
#include <cstring>
#include <string_view>
#ifdef _WIN32
    #include <io.h>
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
    #include <unistd.h>
#endif
class ConsoleSink
{
public:
    enum class ColorMode
    {
        Always, // 总是加颜色
        Auto,   // 自动检测终端（默认）
        Never   // 永远不加颜色
    };

    enum class ColorStyle
    {
        WholeLine, // 整行按级别着色（默认，quill 风格）
        HeaderOnly // 只着色 header，message 保持默认色（spdlog %^...%$ 风格）
    };

    explicit ConsoleSink(ColorMode color_mode = ColorMode::Auto,
                         ColorStyle color_style = ColorStyle::HeaderOnly)
        : color_mode(color_mode), color_style(color_style)
    { detect_color(); }

    // 编译期流选择：if constexpr 消除分支
    template <LogLevel Level>
    static FILE* stream() noexcept
    {
        if constexpr (Level <= LogLevel::warn) { return stdout; }
        else
        {
            return stderr;
        }
    }

    // 值参数流选择：异步消费端无法使用模板参数，改用运行时值选择 stdout/stderr
    static FILE* stream(LogLevel lvl) noexcept { return (lvl <= LogLevel::warn) ? stdout : stderr; }

    // 编译期版本：模板参数 Level 已知，if constexpr 直接内联
    template <LogLevel Level>
    void write(const FormattedMsg& msg, const ErrorHandler& error_handler)
    { write_impl(stream<Level>(), msg, error_handler); }

    // 异步消费端：Level 只能从 msg.level 运行时获取，用于 stdout/stderr 流选择
    void write(const FormattedMsg& msg, const ErrorHandler& error_handler)
    { write_impl(stream(msg.level), msg, error_handler); }

    void flush(const ErrorHandler& error_handler) noexcept
    {
        flush_stream(stdout, error_handler);
        flush_stream(stderr, error_handler);
    }

private:
    static bool is_terminal(FILE* fp) noexcept
    {
#if defined(_WIN32)
        return ::_isatty(::_fileno(fp)) != 0;
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
        return ::isatty(::fileno(fp)) != 0;
#else
        (void)fp;
        return false;
#endif
    }

    void detect_color()
    {
        if (color_mode == ColorMode::Auto)
        {
            color_stdout = is_terminal(stdout);
            color_stderr = is_terminal(stderr);
        }
        else
        {
            color_stdout = (color_mode == ColorMode::Always);
            color_stderr = (color_mode == ColorMode::Always);
        }
    }

    void write_impl(FILE* fp, const FormattedMsg& msg, const ErrorHandler& error_handler) const
    {
        const bool use_color = (fp == stdout) ? color_stdout : color_stderr;

        // 多行日志元数据追加（来自 Quill）
        // 当消息包含换行时，每个后续行前追加 header（时间戳+级别等）
        // 对 stack trace 等多行消息极为重要
        if (detail::body_has_replayable_newline(msg))
        {
            write_multiline(fp, msg, error_handler);
            return;
        }

        if (!use_color)
        {
            write_stream(msg.buf, 1, static_cast<std::size_t>(msg.total_len), fp, error_handler);
            return;
        }

        const auto color = level_color(msg.level);

        if (color_style == ColorStyle::WholeLine || msg.header_len == 0)
        {
            write_stream(color.data(), 1, color.size(), fp, error_handler);
            write_stream(msg.buf, 1, static_cast<std::size_t>(msg.total_len), fp, error_handler);
            constexpr auto r = color_reset();
            write_stream(r.data(), 1, r.size(), fp, error_handler);
        }
        else
        {
            write_stream(color.data(), 1, color.size(), fp, error_handler);
            write_stream(msg.buf, 1, static_cast<std::size_t>(msg.header_len), fp, error_handler);
            constexpr auto r = color_reset();
            write_stream(r.data(), 1, r.size(), fp, error_handler);
            write_stream(msg.buf + msg.header_len,
                         1,
                         static_cast<std::size_t>(msg.total_len - msg.header_len),
                         fp,
                         error_handler);
        }
    }

    // 多行消息：每行都添加 header 前缀 + 行内容（来自 Quill）
    void write_multiline(FILE* fp, const FormattedMsg& msg, const ErrorHandler& error_handler) const
    {
        const auto header_sv = msg.header_view();
        const auto body_sv = msg.body_view();
        const auto color = level_color(msg.level);
        const bool use_color = (fp == stdout) ? color_stdout : color_stderr;
        constexpr auto reset = color_reset();

        // 首行只写 body 的第一行，其余行交给 replay_body_lines 加前缀重放
        const auto first_body = detail::first_body_line(msg);

        if (use_color && color_style == ColorStyle::HeaderOnly)
        {
            write_stream(color.data(), 1, color.size(), fp, error_handler);
            write_stream(header_sv.data(), 1, header_sv.size(), fp, error_handler);
            write_stream(reset.data(), 1, reset.size(), fp, error_handler);
            write_stream(first_body.data(), 1, first_body.size(), fp, error_handler);
        }
        else if (use_color)
        {
            write_stream(color.data(), 1, color.size(), fp, error_handler);
            write_stream(header_sv.data(), 1, header_sv.size(), fp, error_handler);
            write_stream(first_body.data(), 1, first_body.size(), fp, error_handler);
            write_stream(reset.data(), 1, reset.size(), fp, error_handler);
        }
        else
        {
            write_stream(header_sv.data(), 1, header_sv.size(), fp, error_handler);
            write_stream(first_body.data(), 1, first_body.size(), fp, error_handler);
        }

        // 后续行：header 前缀 + 行内容。行拆分逻辑与 FileSink 共用。
        detail::replay_body_lines(
            msg,
            [&](std::string_view header, std::string_view line)
            {
                if (use_color && color_style == ColorStyle::HeaderOnly)
                {
                    write_stream(color.data(), 1, color.size(), fp, error_handler);
                    write_stream(header.data(), 1, header.size(), fp, error_handler);
                    write_stream(reset.data(), 1, reset.size(), fp, error_handler);
                    write_stream(line.data(), 1, line.size(), fp, error_handler);
                }
                else if (use_color)
                {
                    write_stream(color.data(), 1, color.size(), fp, error_handler);
                    write_stream(header.data(), 1, header.size(), fp, error_handler);
                    write_stream(line.data(), 1, line.size(), fp, error_handler);
                    write_stream(reset.data(), 1, reset.size(), fp, error_handler);
                }
                else
                {
                    write_stream(header.data(), 1, header.size(), fp, error_handler);
                    write_stream(line.data(), 1, line.size(), fp, error_handler);
                }
            });
    }


    ColorMode color_mode;
    ColorStyle color_style;
    bool color_stdout = false;
    bool color_stderr = false;
};

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>
// ==========================================
// FileSink：文件输出，永远不加颜色
//
// 构造失败语义：打不开文件时抛 LogError（含 errno 与 strerror）。
// 注意管道是惰性物化的——Sink 在首次日志调用时才构造，
// 因此异常会从那条 LOG_* 语句抛出。需要在启动时尽早发现配置错误的话，
// 请在初始化阶段显式构造一次 FileSink，或把首次日志调用放到 try 中。
// ==========================================
class FileSink
{
public:
    enum class Mode
    {
        Append, // 追加（默认）
        Trunc   // 截断（清空文件后写入）
    };

    explicit FileSink(const char* path, Mode mode = Mode::Append)
        : file(std::fopen(path, mode == Mode::Append ? "ab" : "wb"))
    {
        if (!file)
        {
            throw LogError {std::string {"FileSink: failed to open file '"} + path + "' errno: " +
                            std::to_string(errno) + " error: " + std::strerror(errno)};
        }
    }

    explicit FileSink(const std::filesystem::path& path, Mode mode = Mode::Append)
        : file(std::fopen(path.string().c_str(), mode == Mode::Append ? "ab" : "wb"))
    {
        if (!file)
        {
            throw LogError {std::string {"FileSink: failed to open file '"} + path.string() +
                            "' errno: " + std::to_string(errno) +
                            " error: " + std::strerror(errno)};
        }
    }

    ~FileSink()
    {
        if (file) { std::fclose(file); }
    }

    FileSink(const FileSink&) = delete;
    FileSink& operator=(const FileSink&) = delete;

    FileSink(FileSink&& other) noexcept : file(std::exchange(other.file, nullptr)) {}

    FileSink& operator=(FileSink&& other) noexcept
    {
        if (this != &other)
        {
            if (file) { std::fclose(file); }
            file = std::exchange(other.file, nullptr);
        }
        return *this;
    }

    // 编译期版本（FileSink 所有级别写入同一文件，无需 if constexpr 分支）
    template <LogLevel Level>
    void write(const FormattedMsg& msg, const ErrorHandler& error_handler)
    { write_impl(msg, error_handler); }

    // 异步消费端重载（编译期 Level 对 FileSink 无额外优化，实现相同）
    void write(const FormattedMsg& msg, const ErrorHandler& error_handler)
    { write_impl(msg, error_handler); }

    void flush(const ErrorHandler& error_handler) noexcept
    { flush_stream_unlocked(file, error_handler); }

    void sync(const ErrorHandler& error_handler) noexcept
    {
        flush_stream_unlocked(file, error_handler);
        sync_file_stream(file, error_handler);
    }

private:
    void write_impl(const FormattedMsg& msg, const ErrorHandler& error_handler) const
    {
        // FileSink 独占 FILE*，使用无锁写入跳过 FILE* 内部锁（来自 Chronicle）
        if (detail::body_has_replayable_newline(msg))
        {
            // 首行：header + body 的第一行，其余行由 replay_body_lines 重放
            const auto header = msg.header_view();
            const auto first_body = detail::first_body_line(msg);
            write_stream_unlocked(header.data(), 1, header.size(), file, error_handler);
            write_stream_unlocked(first_body.data(), 1, first_body.size(), file, error_handler);

            // 后续行：header 前缀 + 行内容。行拆分逻辑与 ConsoleSink 共用。
            detail::replay_body_lines(
                msg,
                [&](std::string_view header, std::string_view line)
                {
                    write_stream_unlocked(header.data(), 1, header.size(), file, error_handler);
                    write_stream_unlocked(line.data(), 1, line.size(), file, error_handler);
                });
        }
        else
        {
            write_stream_unlocked(msg.buf,
                                  1,
                                  static_cast<std::size_t>(msg.total_len),
                                  file,
                                  error_handler);
        }
    }

private:
    FILE* file;
};

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <limits>
#include <string>
#include <utility>
#ifdef INK_LOG_ROTATING_TEST_HOOKS
namespace ink_log_rotating_test_hook
{
inline std::atomic<int> fail_next_open_count {0};

inline bool consume_open_failure() noexcept
{
    int expected = fail_next_open_count.load(std::memory_order_relaxed);
    while (expected > 0)
    {
        if (fail_next_open_count.compare_exchange_weak(expected,
                                                       expected - 1,
                                                       std::memory_order_relaxed,
                                                       std::memory_order_relaxed))
        {
            return true;
        }
    }
    return false;
}

inline void fail_next_open_once() noexcept
{
    fail_next_open_count.store(1, std::memory_order_relaxed);
}

inline void clear() noexcept { fail_next_open_count.store(0, std::memory_order_relaxed); }

inline std::atomic<long long> now_override_ns {std::numeric_limits<long long>::min()};

inline void set_now_override(std::chrono::system_clock::time_point tp) noexcept
{
    const auto ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
    now_override_ns.store(static_cast<long long>(ns), std::memory_order_relaxed);
}

inline void clear_now_override() noexcept
{
    now_override_ns.store(std::numeric_limits<long long>::min(), std::memory_order_relaxed);
}

inline bool has_now_override() noexcept
{
    return now_override_ns.load(std::memory_order_relaxed) !=
           std::numeric_limits<long long>::min();
}

inline std::chrono::system_clock::time_point now_override_value() noexcept
{
    const auto ns =
        std::chrono::nanoseconds {now_override_ns.load(std::memory_order_relaxed)};
    return std::chrono::system_clock::time_point {
        std::chrono::duration_cast<std::chrono::system_clock::duration>(ns)};
}
} // namespace ink_log_rotating_test_hook
#endif

// ==========================================
// RotatingFileSink：按大小和日期轮转的文件 Sink
// ==========================================
class RotatingFileSink
{
public:
    struct Config
    {
        std::size_t max_file_size = 100 * 1024 * 1024;   // 100 MB, 0 = 不限大小
        std::size_t max_backup_files = 10;               // 0 = 不限备份数
        std::chrono::milliseconds flush_interval {3000}; // 0 = 每次 write 后 flush
    };

    explicit RotatingFileSink(const char* path, Config cfg) : base_path(path), config(cfg)
    { init(); }

    explicit RotatingFileSink(const char* path) : base_path(path), config(Config {}) { init(); }

    explicit RotatingFileSink(const std::filesystem::path& path, Config config)
        : RotatingFileSink(path.string().c_str(), config)
    {}

    explicit RotatingFileSink(const std::filesystem::path& path)
        : RotatingFileSink(path.string().c_str())
    {}

    ~RotatingFileSink()
    {
        if (file) { std::fclose(file); }
    }

    RotatingFileSink(const RotatingFileSink&) = delete;
    RotatingFileSink& operator=(const RotatingFileSink&) = delete;

    RotatingFileSink(RotatingFileSink&& other) noexcept
        : base_path(std::move(other.base_path)),
          current_path(std::move(other.current_path)),
          config(other.config),
          file(std::exchange(other.file, nullptr)),
          written(other.written),
          log_day(other.log_day),
          last_flush(other.last_flush),
          rotation_index(other.rotation_index),
          reopen_pending(other.reopen_pending)
    {}

    RotatingFileSink& operator=(RotatingFileSink&& other) noexcept
    {
        if (this != &other)
        {
            if (file) { std::fclose(file); }
            base_path = std::move(other.base_path);
            current_path = std::move(other.current_path);
            config = other.config;
            file = std::exchange(other.file, nullptr);
            written = other.written;
            log_day = other.log_day;
            last_flush = other.last_flush;
            rotation_index = other.rotation_index;
            reopen_pending = other.reopen_pending;
        }
        return *this;
    }

    // 编译期版本
    template <LogLevel Level>
    void write(const FormattedMsg& msg, ErrorHandler const& error_handler)
    { write_impl(msg, error_handler); }

    // 异步消费端重载（编译期 Level 对 RotatingFileSink 无额外优化，实现相同）
    void write(const FormattedMsg& msg, ErrorHandler const& error_handler)
    { write_impl(msg, error_handler); }

    void flush(ErrorHandler const& error_handler) noexcept
    {
        if (file) { flush_stream_unlocked(file, error_handler); }
    }

    void sync(ErrorHandler const& error_handler) noexcept
    {
        if (file)
        {
            flush_stream_unlocked(file, error_handler);
            sync_file_stream(file, error_handler);
        }
    }

    [[nodiscard]] const std::filesystem::path& current_file_path() const noexcept
    { return current_path; }

private:
    void write_impl(const FormattedMsg& msg, ErrorHandler const& error_handler)
    {
        const auto now = current_time();
        const auto len = static_cast<std::size_t>(msg.total_len);

        // 按本地日期轮转（非 UTC）；每次写入都按当次 now 的本地年月日判断，
        // 不缓存到下一个午夜。转换失败显式报错，且不改变现有文件状态。
        std::chrono::local_days local_now {};
        if (!ink_log_time_detail::local_date_from_time_point(now, local_now))
        {
            throw LogError {"RotatingFileSink: failed to convert current time to local date"};
        }

        // 上一次 rotate() 打开失败后，下一次写必须先按原目标重新打开；
        // 不重复执行备份迁移或递增轮转索引。打开成功后再重新检查日期/大小。
        if (reopen_pending) { open_file(now); }

        if (local_now != log_day)
        {
            log_day = local_now;
            rotation_index = 1;
            rotate(now);
        }
        else if (config.max_file_size > 0 && written + len > config.max_file_size)
        {
            ++rotation_index;
            rotate(now);
        }

        if (!file)
        {
            throw LogError {"RotatingFileSink: internal error: no open file before write"};
        }

        // RotatingFileSink 独占 FILE*，使用无锁写入（来自 Chronicle）
        write_stream_unlocked(msg.buf, 1, len, file, error_handler);
        written += len;

        // flush_interval == 0：每次 write 后自动 flush；> 0：按时间间隔自动 flush。
        if (config.flush_interval.count() == 0 || now - last_flush >= config.flush_interval)
        {
            flush_stream_unlocked(file, error_handler);
            last_flush = now;
        }
    }

    void rotate(std::chrono::system_clock::time_point tp)
    {
        if (file)
        {
            std::fclose(file);
            file = nullptr;
        }
        // 从关闭旧文件开始，任何后续失败都留下待重开状态；下一次写只重试
        // open_file，不再重复备份迁移/计数，避免掩盖错误或写入空 FILE*。
        reopen_pending = true;

        // 删除超出上限的备份
        if (config.max_backup_files > 0)
        {
            std::error_code ec;
            std::filesystem::remove(backup_path(config.max_backup_files), ec);
        }

        // 从高到低依次后移：backup.(i-1) → backup.i
        // 必须从高到低，否则低号备份被覆盖后高号无法迁移
        for (std::size_t i = config.max_backup_files; i > 1; --i)
        {
            std::error_code ec;
            std::filesystem::rename(backup_path(i - 1), backup_path(i), ec);
        }

        // 当前文件 → backup.1
        if (std::filesystem::exists(current_path))
        {
            std::error_code ec;
            std::filesystem::rename(current_path, backup_path(1), ec);
        }

        open_file(tp);
    }

    FILE* open_append(const std::filesystem::path& path)
    {
#ifdef INK_LOG_ROTATING_TEST_HOOKS
        if (ink_log_rotating_test_hook::consume_open_failure())
        {
            errno = EACCES;
            return nullptr;
        }
#endif
        const auto native_path = path.string();
        return std::fopen(native_path.c_str(), "ab");
    }

    void open_file(std::chrono::system_clock::time_point tp)
    {
        auto p = generate_filename(rotation_index);

        // 如果文件已存在且未满，追加
        if (std::filesystem::exists(p))
        {
            const auto existing_size = std::filesystem::file_size(p);
            if (config.max_file_size == 0 || existing_size + 1024 < config.max_file_size)
            {
                current_path = p;
                file = open_append(current_path);
                if (file)
                {
                    written = existing_size;
                    last_flush = tp;
                    reopen_pending = false;
                    return;
                }
            }
            // 文件已满，继续尝试下一个索引
            ++rotation_index;
            p = generate_filename(rotation_index);
        }

        // 循环查找可用的文件索引（替代递归，避免栈溢出）
        while (std::filesystem::exists(p))
        {
            const auto existing_size = std::filesystem::file_size(p);
            if (config.max_file_size == 0 || existing_size + 1024 < config.max_file_size)
            {
                current_path = p;
                file = open_append(current_path);
                if (file)
                {
                    written = existing_size;
                    last_flush = tp;
                    reopen_pending = false;
                    return;
                }
            }
            ++rotation_index;
            p = generate_filename(rotation_index);
        }

        current_path = p;
        file = open_append(current_path);
        if (!file)
        {
            const int error = errno;
            throw LogError {std::string {"RotatingFileSink: failed to open file '"} +
                            current_path.string() + "' errno: " + std::to_string(error) +
                            " error: " + std::strerror(error)};
        }
        written = 0;
        last_flush = tp;
        reopen_pending = false;
    }

    static std::chrono::system_clock::time_point current_time() noexcept
    {
#ifdef INK_LOG_ROTATING_TEST_HOOKS
        if (ink_log_rotating_test_hook::has_now_override())
        {
            return ink_log_rotating_test_hook::now_override_value();
        }
#endif
        return std::chrono::system_clock::now();
    }

    void init()
    {
        if (!base_path.has_filename())
        {
            throw LogError {"RotatingFileSink: path must include a filename"};
        }
        if (!base_path.is_absolute()) { base_path = std::filesystem::absolute(base_path); }

        const auto dir = base_path.parent_path();
        if (!dir.empty() && !std::filesystem::exists(dir))
        {
            std::filesystem::create_directories(dir);
        }

        const auto now = current_time();
        // 使用本地日期（非 UTC），符合用户直觉；转换失败显式报错，不留下打开文件。
        std::chrono::local_days local_day {};
        if (!ink_log_time_detail::local_date_from_time_point(now, local_day))
        {
            throw LogError {"RotatingFileSink: failed to convert current time to local date"};
        }
        log_day = local_day;
        rotation_index = 1;
        open_file(now);
    }

    // 生成当前日志文件名：{stem}-{index}{ext}
    [[nodiscard]] std::filesystem::path generate_filename(std::size_t index) const
    {
        auto p = base_path.parent_path();
        p /= std::format("{}-{}{}",
                         base_path.stem().string(),
                         index,
                         base_path.extension().string());
        return p;
    }

    // 生成备份文件名：与 generate_filename 格式一致
    [[nodiscard]] std::filesystem::path backup_path(std::size_t index) const
    { return generate_filename(index); }

    std::filesystem::path base_path;
    std::filesystem::path current_path;
    Config config;
    FILE* file = nullptr;
    std::size_t written = 0;
    std::chrono::local_days log_day {};
    std::chrono::system_clock::time_point last_flush;
    std::size_t rotation_index = 0;
    bool reopen_pending = false;
};

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
// ==========================================
// JsonSink：JSON Lines 输出（每行一条记录）
//
// 定位：给日志采集器（filebeat / vector / Loki）消费的结构化输出。
// 它只改变 sink 层的表示，不触碰格式化管线与热路径。
//
//   auto logger = async_logger<"app">() | MinimalPattern {} |
//                 JsonSink {"/var/log/app.jsonl"};
//
// 两种模式：
//   - JsonSink（legacy_consumer_metadata）：保持旧 FormattedMsg 兼容路径，
//     时间戳在写出时获取，线程名为写出线程名；输出格式/转义逐字节不变。
//   - JsonEventSink（event_metadata）：真实 raw-record 分发，通过
//     write_record(LogRecordView) 读取生产者事件时间、生产者线程名与消息正文。
//
// 消息里的换行、引号、控制字符会被转义，保证一条日志正好一行。
// ==========================================
enum class JsonMetadataMode
{
    legacy_consumer_metadata,
    event_metadata,
};

template <JsonMetadataMode MetadataMode = JsonMetadataMode::legacy_consumer_metadata>
class JsonSinkT
{
public:
    static constexpr JsonMetadataMode metadata_mode = MetadataMode;

    enum class Mode
    {
        Append,
        Trunc
    };

    explicit JsonSinkT(const char* path, Mode mode = Mode::Append)
        : file(std::fopen(path, mode == Mode::Append ? "ab" : "wb"))
    {
        if (!file)
        {
            throw LogError {std::string {"JsonSink: failed to open file '"} + path + "' errno: " +
                            std::to_string(errno) + " error: " + std::strerror(errno)};
        }
    }

    ~JsonSinkT()
    {
        if (file) { std::fclose(file); }
    }

    JsonSinkT(const JsonSinkT&) = delete;
    JsonSinkT& operator=(const JsonSinkT&) = delete;
    JsonSinkT(JsonSinkT&& other) noexcept : file(std::exchange(other.file, nullptr)) {}
    JsonSinkT& operator=(JsonSinkT&& other) noexcept
    {
        if (this != &other)
        {
            if (file) { std::fclose(file); }
            file = std::exchange(other.file, nullptr);
        }
        return *this;
    }

    template <LogLevel Level>
    void write(const FormattedMsg& msg, ErrorHandler const& error_handler)
    { write_entry(msg, error_handler); }

    // 保留旧 Sink concept 兼容入口；legacy 路径输出不变，event 模式内部委托 raw-record。
    void write(const FormattedMsg& msg, ErrorHandler const& error_handler)
    { write_entry(msg, error_handler); }

    // Step 06C-2：只有显式 event_metadata 模式实现 raw-record 接口。
    template <JsonMetadataMode M = MetadataMode>
    requires (M == JsonMetadataMode::event_metadata)
    void write_record(const LogRecordView& record, ErrorHandler const& error_handler)
    { write_record_impl(record, error_handler); }

    void flush(ErrorHandler const& error_handler) noexcept { flush_stream_unlocked(file, error_handler); }

    void sync(ErrorHandler const& error_handler) noexcept
    {
        flush_stream_unlocked(file, error_handler);
        sync_file_stream(file, error_handler);
    }

private:
    // 复用线程本地缓冲区：稳定后不再分配内存。
    static std::string& buffer()
    {
        static thread_local std::string instance;
        return instance;
    }

    static void append_escaped(std::string& out, std::string_view text)
    {
        out.push_back('"');
        for (char c : text)
        {
            switch (c)
            {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (static_cast<unsigned char>(c) < 0x20)
                {
                    // 其余控制字符用 \u00XX，保证 JSON 合法
                    constexpr char hex[] = "0123456789abcdef";
                    out += "\\u00";
                    out.push_back(hex[(static_cast<unsigned char>(c) >> 4) & 0xF]);
                    out.push_back(hex[static_cast<unsigned char>(c) & 0xF]);
                }
                else
                {
                    // 0x20 以上（含 UTF-8 字节）原样保留
                    out.push_back(c);
                }
            }
        }
        out.push_back('"');
    }

    void write_entry(const FormattedMsg& msg, ErrorHandler const& error_handler)
    {
        if constexpr (MetadataMode == JsonMetadataMode::legacy_consumer_metadata)
        {
            // legacy JsonSink：保持写出时 now()/thread_name() 与 body_view 语义逐字节不变。
            if (msg.total_len == 0) { return; }
            auto body = msg.body_view();
            if (!body.empty() && body.back() == '\n') { body.remove_suffix(1); }
            write_json_impl(std::chrono::system_clock::now(),
                            msg.level,
                            ink_log::thread_name(),
                            body,
                            error_handler);
        }
        else
        {
            // 同步/直接调用 Sink 时无异步帧元数据：当前调用线程即生产者线程，
            // 当前时刻即事件发生时刻；通过同一 raw-record 实现写出。
            LogRecordView record {};
            record.level = msg.level;
            auto body = msg.body_view();
            if (!body.empty() && body.back() == '\n') { body.remove_suffix(1); }
            record.message = body;
            record.producer_thread_name = ink_log::thread_name();
            record.producer_thread_id = thread_numeric_id();
            record.event_time = nullptr; // 无帧元数据时由 write_record_impl 取当前时刻
            record.valid = msg.total_len != 0;
            write_record_impl(record, error_handler);
        }
    }

    void write_record_impl(const LogRecordView& record, ErrorHandler const& error_handler)
    {
        // 格式化异常路径视图 valid=false：不写出空壳/半条 JSON 记录。
        if (!record.valid) { return; }
        const auto time_point =
            record.event_time != nullptr ? *record.event_time
                                         : std::chrono::system_clock::now();
        write_json_impl(time_point,
                        record.level,
                        record.producer_thread_name,
                        record.message,
                        error_handler);
    }

    void write_json_impl(std::chrono::system_clock::time_point time_point,
                         LogLevel level,
                         std::string_view thread_name_value,
                         std::string_view message,
                         ErrorHandler const& error_handler)
    {
        auto& line = buffer();
        line.clear();
        line.reserve(message.size() + 128);

        line += R"({"time":")";
        char time_buf[24];
        auto* time_end = TimeFormatter::format_to(time_buf, time_point);
        line.append(time_buf, static_cast<std::size_t>(time_end - time_buf));

        line += R"(","level":")";
        line += level_name(level);

        line += R"(","thread":)";
        append_escaped(line, thread_name_value);

        line += R"(,"msg":)";
        append_escaped(line, message);
        line += "}\n";

        write_stream_unlocked(line.data(), 1, line.size(), file, error_handler);
    }

    FILE* file = nullptr;
};

using JsonSink = JsonSinkT<JsonMetadataMode::legacy_consumer_metadata>;
using JsonEventSink = JsonSinkT<JsonMetadataMode::event_metadata>;

// ==========================================
// Step 06C-2：统一的 Sink 需求与 DispatchPlan 数据来源
//
// 所有内置/自定义 Sink 只通过 SinkRequirementsTrait 声明一次需求；
// SinkProducerMetadataTrait 等辅助 trait 从同一来源派生，避免两套配置矛盾。
// ==========================================

#include <chrono>
#include <cstdint>
#include <string_view>
#include <type_traits>

// 每种 Sink 的需求描述；fields 与 Pattern 字段掩码使用同一套 LogField 位。
// time_source 区分事件时间（日志发生时刻）与 Sink 本地操作时间（轮转/flush 维护）。
enum class SinkMode
{
    rendered_text,
    raw_record,
};

enum class TimeSource
{
    none,
    event_time,
    sink_local_time,
};

struct SinkRequirements
{
    FieldMask fields = 0;
    SinkMode mode = SinkMode::rendered_text;
    TimeSource time_source = TimeSource::none;
    // 是否必须由生产者帧携带事件时间/线程快照（仅真正消费 raw-record/event 元数据的
    // Sink 置位；未知 legacy Sink 保守字段需求不强行增加帧大小或生产者时钟调用）。
    bool needs_producer_event_time = false;
    bool needs_producer_thread = false;
    bool needs_multiline_metadata = false;
    bool adds_color = false;
    LogLevel min_level = LogLevel::trace;
    bool known = true;
};

// 配置阶段对 Pattern + 全部 Sink 求并集后的记录计划。
// 同时保留 rendered_text / raw_record 两个模式标志：两种 Sink 可同时存在。
struct RecordRequirements
{
    FieldMask fields = 0;
    bool needs_rendered_text = false;
    bool needs_raw_record = false;
    bool needs_event_time = false;
    bool needs_producer_event_time = false;
    bool needs_producer_thread = false;
    bool needs_sink_local_time = false;
    bool needs_multiline_metadata = false;
    bool adds_color = false;
    LogLevel min_level = LogLevel::trace;
    bool has_unknown_sink = false;
    bool all_fields_known = true;
};

// 默认未知 Sink：保守声明全部字段与事件时间语义，保留旧 rendered_text 路径；
// 不启用生产者帧元数据（未知旧 Sink 只接收 FormattedMsg，不额外增加帧大小）。
template <typename SinkType>
struct SinkRequirementsTrait
{
    static constexpr bool known = false;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = all_fields_mask,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::event_time,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = true,
        .adds_color = true,
        .min_level = LogLevel::trace,
        .known = false,
    };
};

template <>
struct SinkRequirementsTrait<ConsoleSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = true,
        .adds_color = true,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

template <>
struct SinkRequirementsTrait<FileSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = true,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

template <>
struct SinkRequirementsTrait<RotatingFileSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        // 轮转/周期 flush 使用 Sink 维护时间，不是日志事件时间。
        .time_source = TimeSource::sink_local_time,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

template <>
struct SinkRequirementsTrait<JsonSink>
{
    static constexpr bool known = true;
    // legacy JsonSink：保持旧 FormattedMsg 写路径、消费者时间与消费者线程名语义；
    // 不参与 raw-record 分发，也不要求生产者帧事件元数据。
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = field_bit(LogField::time) | field_bit(LogField::message) |
                  field_bit(LogField::thread_name),
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::sink_local_time,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

template <>
struct SinkRequirementsTrait<JsonEventSink>
{
    static constexpr bool known = true;
    // 显式 event 模式：真实 raw-record 分发；事件时间/生产者线程由帧元数据提供。
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = field_bit(LogField::time) | field_bit(LogField::message) |
                  field_bit(LogField::thread_name) | field_bit(LogField::thread_id),
        .mode = SinkMode::raw_record,
        .time_source = TimeSource::event_time,
        .needs_producer_event_time = true,
        .needs_producer_thread = true,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

// 把单个 SinkRequirements 合并进配置阶段计划。
constexpr RecordRequirements merge_sink_requirements(RecordRequirements plan,
                                                       const SinkRequirements& req) noexcept
{
    plan.fields = plan.fields | req.fields;
    plan.needs_rendered_text = plan.needs_rendered_text ||
                               (req.mode == SinkMode::rendered_text);
    plan.needs_raw_record = plan.needs_raw_record || (req.mode == SinkMode::raw_record);
    plan.needs_event_time = plan.needs_event_time || (req.time_source == TimeSource::event_time);
    plan.needs_producer_event_time =
        plan.needs_producer_event_time || req.needs_producer_event_time;
    plan.needs_producer_thread = plan.needs_producer_thread || req.needs_producer_thread;
    plan.needs_sink_local_time =
        plan.needs_sink_local_time || (req.time_source == TimeSource::sink_local_time);
    plan.needs_multiline_metadata = plan.needs_multiline_metadata || req.needs_multiline_metadata;
    plan.adds_color = plan.adds_color || req.adds_color;
    if (static_cast<unsigned char>(req.min_level) <
        static_cast<unsigned char>(plan.min_level))
    {
        plan.min_level = req.min_level;
    }
    if (plan.needs_event_time) { plan.fields = plan.fields | field_bit(LogField::time); }
    return plan;
}

template <typename... SinkTypes>
constexpr RecordRequirements collect_sink_requirements_from(RecordRequirements plan) noexcept
{
    plan.min_level = LogLevel::error; // 临时取最大枚举，再与各 Sink min_level 取较小值
    ((plan = merge_sink_requirements(plan, SinkRequirementsTrait<SinkTypes>::value),
      plan.all_fields_known =
          plan.all_fields_known && SinkRequirementsTrait<SinkTypes>::known &&
          SinkRequirementsTrait<SinkTypes>::value.known,
      plan.has_unknown_sink = plan.has_unknown_sink ||
                              !SinkRequirementsTrait<SinkTypes>::known ||
                              !SinkRequirementsTrait<SinkTypes>::value.known),
     ...);
    if constexpr (sizeof...(SinkTypes) == 0) { plan.min_level = LogLevel::trace; }
    return plan;
}

// 配置阶段一次性求并集：Pattern 字段需求 + 全部 Sink 需求。
template <typename PatternType, typename... SinkTypes>
constexpr RecordRequirements collect_sink_requirements() noexcept
{
    RecordRequirements plan {};
    plan.fields = pattern_fields_v<PatternType>;
    plan.all_fields_known = pattern_fields_known_v<PatternType>;
    plan.needs_event_time = pattern_needs_shared_time_v<PatternType>;
    return collect_sink_requirements_from<SinkTypes...>(plan);
}

// 仅按 Sink 类型集合求并集（AsyncLoggerCore 不知道 PatternType 时使用）。
template <typename SinkListType>
struct SinkListRequirementsTrait;

template <typename... SinkTypes>
struct SinkListRequirementsTrait<SinkList<SinkTypes...>>
{
    static constexpr RecordRequirements value =
        collect_sink_requirements_from<SinkTypes...>(RecordRequirements {});
};

template <typename PatternType, typename SinkListType>
struct SinkRequirementsForList;

template <typename PatternType, typename... SinkTypes>
struct SinkRequirementsForList<PatternType, SinkList<SinkTypes...>>
{
    static constexpr RecordRequirements value =
        collect_sink_requirements<PatternType, SinkTypes...>();
};

// Step 06C-2：单一来源派生生产者帧元数据需求（保留旧名称作为兼容视图，不再独立特化）。
template <typename SinkType>
struct SinkProducerMetadataTrait
{
    static constexpr bool needs_event_time =
        SinkRequirementsTrait<SinkType>::value.needs_producer_event_time;
    static constexpr bool needs_producer_thread =
        SinkRequirementsTrait<SinkType>::value.needs_producer_thread;
};

template <typename SinkListType>
struct SinkListProducerMetadataTrait;

template <typename... SinkTypes>
struct SinkListProducerMetadataTrait<SinkList<SinkTypes...>>
{
    static constexpr bool needs_event_time =
        (SinkProducerMetadataTrait<SinkTypes>::needs_event_time || ... || false);
    static constexpr bool needs_producer_thread =
        (SinkProducerMetadataTrait<SinkTypes>::needs_producer_thread || ... || false);
    static constexpr bool needs_any_metadata = needs_event_time || needs_producer_thread;
};

// ==========================================
// Step 06C-2：统一的记录分发计划、虚拟 Sink 边界与 OutputGroup
//
// - 编译期 SinkList 路径：在 Logger/Core 配置阶段使用 constexpr 计划，
//   热路径只按类型折叠分发，不遍历 Sink 查询需求、不查字符串、不分配。
// - 可选运行时 Sink 边界：RuntimeSink::requirements() 只在构建 DispatchPlan
//   时调用一次；热路径读取不可变计划并通过 write_record / write_line 写出。
// - 旧 Sink（Console/File/Rotating/legacy Json/未知自定义 Sink）通过
//   RuntimeSinkAdapter 或编译期兼容分支保留原 FormattedMsg 行为。
// ==========================================

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

// 共享的已渲染行视图（非拥有）。旧 Sink 通过 formatted 兼容句柄读取同一
// FormattedMsg；新 rendered-text Sink 只接收 RenderedLine，不需要再次运行 Pattern。
struct RenderedLine
{
    const char* data = nullptr;
    std::size_t size = 0;
    int header_len = 0;
    LogLevel level = LogLevel::trace;
    bool multiline = false;
    const FormattedMsg* formatted = nullptr;

    [[nodiscard]] std::string_view view() const noexcept
    { return data != nullptr ? std::string_view {data, size} : std::string_view {}; }

    [[nodiscard]] std::string_view header_view() const noexcept
    {
        const auto n = header_len > 0 ? (static_cast<std::size_t>(header_len) < size
                                             ? static_cast<std::size_t>(header_len)
                                             : size)
                                      : 0;
        return view().substr(0, n);
    }

    [[nodiscard]] std::string_view body_view() const noexcept
    {
        const auto h = header_len > 0 ? static_cast<std::size_t>(header_len) : 0;
        if (h >= size) { return {}; }
        return view().substr(h);
    }
};

[[nodiscard]] inline std::string_view rendered_body_without_trailing_newline(
    const FormattedMsg& msg) noexcept
{
    if (msg.total_len <= 0 || msg.header_len < 0 || msg.header_len > msg.total_len) { return {}; }
    auto body = msg.body_view();
    if (!body.empty() && body.back() == '\n') { body.remove_suffix(1); }
    return body;
}

[[nodiscard]] inline RenderedLine make_rendered_line(const FormattedMsg& msg) noexcept
{
    RenderedLine line {};
    line.data = msg.buf;
    line.size = msg.total_len > 0 ? static_cast<std::size_t>(msg.total_len) : 0;
    line.header_len = msg.header_len;
    line.level = msg.level;
    line.formatted = &msg;
    line.multiline = detail::body_has_replayable_newline(msg);
    return line;
}

// ==========================================
// 可选虚拟 Sink 边界
//
// 接口约束：
// - requirements() 只在配置阶段调用一次；
// - write_record / write_line 只在当前分发调用期间借用视图，不得保存或放入队列；
// - raw-record Sink 不必接收完整文本，rendered-text Sink 不必解码原始参数。
// ==========================================
class RuntimeSink
{
public:
    virtual ~RuntimeSink() = default;

    [[nodiscard]] virtual SinkRequirements requirements() const noexcept = 0;
    // 回调异常由分发/刷新边界捕获并交给 ErrorHandler；派生实现可自行标记 noexcept。
    virtual void write_record(const LogRecordView& record, const ErrorHandler& error_handler) = 0;
    virtual void write_line(const RenderedLine& line, const ErrorHandler& error_handler) = 0;
    virtual void flush(const ErrorHandler& error_handler) = 0;
    // 默认 sync 退化为 flush；文件类 Sink/适配器可覆盖为 flush + fsync。
    virtual void sync(const ErrorHandler& error_handler) { flush(error_handler); }

    // Step 07B：每个 RuntimeSink 实例在配置阶段至多绑定一个 RuntimeState。
    // 仅配置/析构路径使用（单次 atomic CAS），不在日志热路径查询或加锁。
    [[nodiscard]] bool claim_owner(const void* owner) noexcept
    {
        const void* expected = nullptr;
        return binding_owner_.compare_exchange_strong(expected,
                                                      owner,
                                                      std::memory_order_acq_rel,
                                                      std::memory_order_acquire);
    }

    void release_owner(const void* owner) noexcept
    {
        const void* expected = owner;
        binding_owner_.compare_exchange_strong(expected,
                                               nullptr,
                                               std::memory_order_acq_rel,
                                               std::memory_order_acquire);
    }

    [[nodiscard]] bool owned_by(const void* owner) const noexcept
    { return binding_owner_.load(std::memory_order_acquire) == owner; }

    [[nodiscard]] bool is_bound() const noexcept
    { return binding_owner_.load(std::memory_order_acquire) != nullptr; }

private:
    std::atomic<const void*> binding_owner_ {nullptr};
};

// 编译期分发概念（SinkList 路径不需要虚调用）
template <typename SinkType>
concept RawRecordSink =
    requires (SinkType& sink, const LogRecordView& record, const ErrorHandler& handler) {
        { sink.write_record(record, handler) } -> std::same_as<void>;
    };

template <typename SinkType>
concept RenderedLineSink =
    requires (SinkType& sink, const RenderedLine& line, const ErrorHandler& handler) {
        { sink.write_line(line, handler) } -> std::same_as<void>;
    };

template <typename SinkType>
inline constexpr bool sink_uses_raw_record_v =
    SinkRequirementsTrait<SinkType>::value.mode == SinkMode::raw_record && RawRecordSink<SinkType>;

template <typename SinkListType>
struct SinkListUsesRawRecord;

template <typename... SinkTypes>
struct SinkListUsesRawRecord<SinkList<SinkTypes...>>
{
    static constexpr bool value = (sink_uses_raw_record_v<SinkTypes> || ... || false);
};

template <typename SinkListType>
inline constexpr bool sink_list_uses_raw_record_v = SinkListUsesRawRecord<SinkListType>::value;

template <typename SinkType>
inline constexpr bool sink_uses_rendered_line_v =
    SinkRequirementsTrait<SinkType>::value.mode == SinkMode::rendered_text &&
    RenderedLineSink<SinkType>;

template <typename SinkListType>
struct SinkListUsesRenderedLine;

template <typename... SinkTypes>
struct SinkListUsesRenderedLine<SinkList<SinkTypes...>>
{
    static constexpr bool value = (sink_uses_rendered_line_v<SinkTypes> || ... || false);
};

template <typename SinkListType>
inline constexpr bool sink_list_uses_rendered_line_v =
    SinkListUsesRenderedLine<SinkListType>::value;

inline void report_runtime_sink_error(const ErrorHandler& handler, std::string_view text) noexcept
{
    try
    {
        if (handler) { handler(text); }
        else
        {
            default_error_handler(text);
        }
    }
    catch (...)
    {}
}

// 旧 Sink / 新 Sink 的统一保守适配器：
// - 优先调用 write_record / write_line（新接口）；
// - 旧 Sink 只实现 write(FormattedMsg, handler) 时，优先使用 RenderedLine 中携带的
//   原始 FormattedMsg（零拷贝）；没有兼容句柄时在栈上物化 FormattedMsg 再调用；
// - 写出异常在 noexcept 虚拟边界内捕获并交给 ErrorHandler，绝不越过 noexcept。
template <typename SinkType>
class RuntimeSinkAdapter final : public RuntimeSink
{
public:
    explicit RuntimeSinkAdapter(SinkType& sink) noexcept : sink_(&sink) {}

    [[nodiscard]] SinkRequirements requirements() const noexcept override
    {
        SinkRequirements req = SinkRequirementsTrait<SinkType>::value;
        req.known = SinkRequirementsTrait<SinkType>::known && req.known;
        return req;
    }

    void write_record(const LogRecordView& record,
                      const ErrorHandler& error_handler) noexcept override
    {
        try
        {
            if constexpr (RawRecordSink<SinkType>)
            {
                if (record.valid) { sink_->write_record(record, error_handler); }
            }
            else
            {
                // 旧 Sink 不接收原始记录：保留保守行为并报告配置错误。
                report(error_handler, "runtime sink adapter: sink has no write_record");
            }
        }
        catch (const std::exception& e)
        {
            report(error_handler, e.what());
        }
        catch (...)
        {
            report(error_handler, "runtime sink adapter: unknown raw exception");
        }
    }

    void write_line(const RenderedLine& line, const ErrorHandler& error_handler) noexcept override
    {
        try
        {
            if constexpr (RenderedLineSink<SinkType>) { sink_->write_line(line, error_handler); }
            else if constexpr (
                requires { sink_->write(*line.formatted, error_handler); } ||
                requires { sink_->write(FormattedMsg {}, error_handler); })
            {
                if (line.formatted != nullptr)
                {
                    // 直接复用同一 FormattedMsg，不复制共享文本。
                    call_legacy(*line.formatted, error_handler);
                }
                else
                {
                    // 独立 RenderedLine（运行时 Sink 路径）：栈上物化旧 FormattedMsg。
                    FormattedMsg materialized {};
                    materialized.level = line.level;
                    materialized.header_len =
                        line.header_len > 0 && static_cast<std::size_t>(line.header_len) <=
                                                   FormattedMsg::BUFFER_SIZE - 1
                            ? line.header_len
                            : 0;
                    const auto n = line.size < FormattedMsg::BUFFER_SIZE - 1
                                       ? line.size
                                       : FormattedMsg::BUFFER_SIZE - 1;
                    if (n > 0 && line.data != nullptr)
                    {
                        std::memcpy(materialized.buf, line.data, n);
                    }
                    materialized.total_len = static_cast<int>(n);
                    call_legacy(materialized, error_handler);
                }
            }
            else
            {
                report(error_handler, "runtime sink adapter: sink has no write_line");
            }
        }
        catch (const std::exception& e)
        {
            report(error_handler, e.what());
        }
        catch (...)
        {
            report(error_handler, "runtime sink adapter: unknown line exception");
        }
    }

    void flush(const ErrorHandler& error_handler) noexcept override
    {
        try
        {
            sink_->flush(error_handler);
        }
        catch (const std::exception& e)
        {
            report(error_handler, e.what());
        }
        catch (...)
        {
            report(error_handler, "runtime sink adapter: unknown flush exception");
        }
    }

    void sync(const ErrorHandler& error_handler) noexcept override
    {
        try
        {
            if constexpr (requires { sink_->sync(error_handler); }) { sink_->sync(error_handler); }
            else
            {
                sink_->flush(error_handler);
            }
        }
        catch (const std::exception& e)
        {
            report(error_handler, e.what());
        }
        catch (...)
        {
            report(error_handler, "runtime sink adapter: unknown sync exception");
        }
    }

private:
    SinkType* sink_;

    void call_legacy(const FormattedMsg& msg, const ErrorHandler& handler)
    {
        if constexpr (requires { sink_->write(msg, handler); }) { sink_->write(msg, handler); }
    }

    static void report(const ErrorHandler& handler, std::string_view text) noexcept
    { report_runtime_sink_error(handler, text); }
};

// ==========================================
// OutputGroup 与 DispatchPlan（运行时 Sink 配置阶段构建）
//
// 首版同一 Logger 只有一个 Pattern/Formatter，文本 Sink 按相同的字段需求、
// 时间语义、多行策略与级别阈值归入同一默认组；adds_color 不参与分组，
// 颜色只在 ConsoleSink 自身写出阶段添加，不进入共享文本。
// ==========================================
struct OutputGroup
{
    FieldMask fields = 0;
    TimeSource time_source = TimeSource::none;
    bool needs_multiline_metadata = false;
    bool adds_color = false;
    LogLevel min_level = LogLevel::trace;
    std::vector<RuntimeSink*> sinks;
};

// 配置阶段一次性计算、热路径只读的不可变计划标志。
// 用于 Universal Public Bridge：日志热路径据这些标志选择 raw-only skip、
// 是否构造 RenderedLine、是否派发 raw/rendered 桥接，避免逐条遍历/查询需求。
struct RuntimeDispatchFlags
{
    bool has_raw_sinks = false;
    bool has_rendered_sinks = false;
    bool needs_raw_record = false;
    bool needs_rendered_line = false;
    bool allow_legacy_raw_only_skip = false;
};

struct DispatchPlan
{
    RecordRequirements requirements {};
    bool needs_event_metadata = false;
    bool needs_producer_thread = false;
    bool needs_rendered_line = false;
    bool needs_raw_record = false;
    RuntimeDispatchFlags runtime_flags {};
    std::vector<RuntimeSink*> raw_sinks;
    std::vector<OutputGroup> groups;
    std::vector<RuntimeSink*> all_sinks;
};

template <typename PatternType>
DispatchPlan make_dispatch_plan(std::span<RuntimeSink* const> sinks)
{
    DispatchPlan plan {};
    plan.requirements.fields = pattern_fields_v<PatternType>;
    plan.requirements.all_fields_known = pattern_fields_known_v<PatternType>;
    plan.requirements.needs_event_time = pattern_needs_shared_time_v<PatternType>;
    plan.requirements.min_level = LogLevel::error;

    for (RuntimeSink* sink : sinks)
    {
        if (sink == nullptr) { continue; }
        const SinkRequirements req = sink->requirements(); // 配置阶段仅此一次
        plan.requirements = merge_sink_requirements(plan.requirements, req);
        plan.requirements.all_fields_known = plan.requirements.all_fields_known && req.known;
        plan.requirements.has_unknown_sink = plan.requirements.has_unknown_sink || !req.known;
        plan.all_sinks.push_back(sink);

        if (req.mode == SinkMode::raw_record)
        {
            plan.raw_sinks.push_back(sink);
            continue;
        }

        OutputGroup* target = nullptr;
        for (auto& group : plan.groups)
        {
            if (group.fields == req.fields && group.time_source == req.time_source &&
                group.needs_multiline_metadata == req.needs_multiline_metadata &&
                group.min_level == req.min_level)
            {
                target = &group;
                break;
            }
        }
        if (target == nullptr)
        {
            plan.groups.push_back(OutputGroup {
                .fields = req.fields,
                .time_source = req.time_source,
                .needs_multiline_metadata = req.needs_multiline_metadata,
                .adds_color = req.adds_color,
                .min_level = req.min_level,
                .sinks = {},
            });
            target = &plan.groups.back();
        }
        target->adds_color = target->adds_color || req.adds_color;
        if (static_cast<unsigned char>(req.min_level) <
            static_cast<unsigned char>(target->min_level))
        {
            target->min_level = req.min_level;
        }
        target->sinks.push_back(sink);
    }

    if (sinks.empty()) { plan.requirements.min_level = LogLevel::trace; }
    plan.needs_event_metadata = plan.requirements.needs_producer_event_time;
    plan.needs_producer_thread = plan.requirements.needs_producer_thread;
    plan.needs_rendered_line = plan.requirements.needs_rendered_text;
    plan.needs_raw_record = plan.requirements.needs_raw_record;
    plan.runtime_flags = RuntimeDispatchFlags {
        .has_raw_sinks = !plan.raw_sinks.empty(),
        .has_rendered_sinks = !plan.groups.empty(),
        .needs_raw_record = plan.requirements.needs_raw_record,
        .needs_rendered_line = plan.requirements.needs_rendered_text,
        .allow_legacy_raw_only_skip =
            ink_log_detail::kRawSkipOptimizationEnabled &&
            ink_log_detail::raw_pattern_legacy_skip_safe_v<PatternType> &&
            !plan.raw_sinks.empty() && plan.groups.empty(),
    };
    return plan;
}

// 默认（旧路径）不认识运行时桥接计划标志；Universal Public Bridge 在
// public_api.hpp 中为 MixedPlain/MixedMetaRuntimeSinks 特化并从不可变计划取值。
template <typename SinkListType>
struct SinkListRuntimePlanAware : std::false_type
{
    static RuntimeDispatchFlags flags_from_sinks(const SinkTuple_t<SinkListType>&) noexcept
    { return RuntimeDispatchFlags {}; }
};

template <typename SinkListType>
inline constexpr bool sink_list_runtime_plan_aware_v =
    SinkListRuntimePlanAware<SinkListType>::value;

inline void dispatch_runtime_plan_raw(const DispatchPlan& plan,
                                      const LogRecordView& record,
                                      const ErrorHandler& handler) noexcept
{
    if (!record.valid) { return; }
    for (RuntimeSink* sink : plan.raw_sinks)
    {
        try
        {
            sink->write_record(record, handler);
        }
        catch (const std::exception& e)
        {
            report_runtime_sink_error(handler, e.what());
        }
        catch (...)
        {
            report_runtime_sink_error(handler,
                                      "RuntimeSink: unknown exception during write_record");
        }
    }
}

inline void dispatch_runtime_plan_rendered(const DispatchPlan& plan,
                                           const RenderedLine& line,
                                           const ErrorHandler& handler) noexcept
{
    for (const auto& group : plan.groups)
    {
        if (static_cast<unsigned char>(line.level) < static_cast<unsigned char>(group.min_level))
        {
            continue;
        }
        for (RuntimeSink* sink : group.sinks)
        {
            try
            {
                sink->write_line(line, handler);
            }
            catch (const std::exception& e)
            {
                report_runtime_sink_error(handler, e.what());
            }
            catch (...)
            {
                report_runtime_sink_error(handler,
                                          "RuntimeSink: unknown exception during write_line");
            }
        }
    }
}

// 运行时计划分发：热路径不调用 requirements()、不查类型、不分配。
inline void dispatch_runtime_plan(const DispatchPlan& plan,
                                  const LogRecordView& record,
                                  const RenderedLine& line,
                                  const ErrorHandler& handler) noexcept
{
    dispatch_runtime_plan_raw(plan, record, handler);
    dispatch_runtime_plan_rendered(plan, line, handler);
}

inline void flush_runtime_plan(const DispatchPlan& plan, const ErrorHandler& handler) noexcept
{
    for (RuntimeSink* sink : plan.all_sinks)
    {
        try
        {
            sink->flush(handler);
        }
        catch (const std::exception& e)
        {
            report_runtime_sink_error(handler, e.what());
        }
        catch (...)
        {
            report_runtime_sink_error(handler, "RuntimeSink: unknown exception during flush");
        }
    }
}

inline void sync_runtime_plan(const DispatchPlan& plan, const ErrorHandler& handler) noexcept
{
    for (RuntimeSink* sink : plan.all_sinks)
    {
        try
        {
            sink->sync(handler);
        }
        catch (const std::exception& e)
        {
            report_runtime_sink_error(handler, e.what());
        }
        catch (...)
        {
            report_runtime_sink_error(handler, "RuntimeSink: unknown exception during sync");
        }
    }
}

// ==========================================
// 编译期 SinkList 分发（AsyncLogger/SyncLogger 使用）
// ==========================================
template <typename SinkType>
inline void dispatch_one_sink_async(SinkType& sink,
                                    const FormattedMsg& msg,
                                    const RenderedLine& line,
                                    const LogRecordView& view,
                                    const RecordMetadataView& meta,
                                    const ErrorHandler& handler)
{
    constexpr SinkRequirements req = SinkRequirementsTrait<SinkType>::value;
    if constexpr (req.mode == SinkMode::raw_record && RawRecordSink<SinkType>)
    {
        if (view.valid) { sink.write_record(view, handler); }
    }
    else if constexpr (RecordMetadataSink<SinkType>) { sink.write(meta, msg, handler); }
    else if constexpr (RenderedLineSink<SinkType>) { sink.write_line(line, handler); }
    else
    {
        sink.write(msg, handler);
    }
}

template <typename Tuple, typename ReportError>
void dispatch_all_sinks_async(Tuple& sinks,
                              const FormattedMsg& msg,
                              const RenderedLine& line,
                              const LogRecordView& view,
                              const RecordMetadataView& meta,
                              const ErrorHandler& handler,
                              ReportError&& report_error) noexcept
{
    auto call_one = [&](auto& sink) noexcept
    {
        try
        {
            dispatch_one_sink_async(sink, msg, line, view, meta, handler);
        }
        catch (const std::exception& e)
        {
            report_error(e.what());
        }
        catch (...)
        {
            report_error("AsyncLoggerCore: unknown exception during sink write");
        }
    };
    std::apply([&](auto&... s) { (call_one(s), ...); }, sinks);
}

template <LogLevel Level, typename SinkType>
inline void dispatch_one_sink_sync(SinkType& sink,
                                   const FormattedMsg& msg,
                                   const RenderedLine& line,
                                   const LogRecordView& view,
                                   const RecordMetadataView* meta,
                                   const ErrorHandler& handler)
{
    constexpr SinkRequirements req = SinkRequirementsTrait<SinkType>::value;
    if constexpr (req.mode == SinkMode::raw_record && RawRecordSink<SinkType>)
    {
        if (view.valid) { sink.write_record(view, handler); }
    }
    else if constexpr (RecordMetadataSink<SinkType>)
    {
        if (meta != nullptr) { sink.write(*meta, msg, handler); }
        else
        {
            sink_write<Level>(sink, msg, handler);
        }
    }
    else if constexpr (RenderedLineSink<SinkType>) { sink.write_line(line, handler); }
    else
    {
        sink_write<Level>(sink, msg, handler);
    }
}

template <LogLevel Level, typename Tuple>
void dispatch_all_sinks_sync(Tuple& sinks,
                             const FormattedMsg& msg,
                             const RenderedLine& line,
                             const LogRecordView& view,
                             const RecordMetadataView* meta,
                             const ErrorHandler& handler)
{
    std::apply([&](auto&... s)
               { (dispatch_one_sink_sync<Level>(s, msg, line, view, meta, handler), ...); },
               sinks);
}

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#ifdef _WIN32
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
#elif defined(__APPLE__)
    #include <mach/error.h>
    #include <mach/mach.h>
    #include <mach/mach_vm.h>
    #include <mach/vm_inherit.h>
    #include <mach/vm_prot.h>
    #include <mach/vm_statistics.h>
    #include <sys/types.h>
    #include <unistd.h>
#elif defined(__linux__)
    #include <fcntl.h>
    #include <sys/mman.h>
    #include <sys/types.h>
    #include <unistd.h>
#elif defined(__unix__)
    #include <sys/types.h>
    #include <unistd.h>
#endif
#ifdef INK_LOG_ASYNC_TEST_HOOKS
namespace ink_log_test_hook
{
inline std::atomic<void (*)()> after_idle_poll {nullptr};
inline std::atomic<void (*)()> before_idle_wake_load {nullptr};
inline std::atomic<void (*)()> after_wake_notify {nullptr};
inline std::atomic<void (*)()> on_block_wait_enter {nullptr};
inline std::atomic<void (*)()> after_flush_ticket {nullptr};
inline std::atomic<void (*)()> on_stop_begin {nullptr};
inline std::atomic<void (*)()> on_shared_time_collect {nullptr};
inline std::atomic<void (*)()> on_producer_event_time_collect {nullptr};
inline std::atomic<void (*)()> on_backend_thread_start {nullptr};

inline void invoke(std::atomic<void (*)()>& hook) noexcept
{
    if (auto fn = hook.load(std::memory_order_acquire)) { fn(); }
}
} // namespace ink_log_test_hook
#endif
#ifdef INK_LOG_MIRRORED_MAPPING_TEST_HOOKS
namespace ink_log_mapping_test_hook
{
enum class FailurePoint : int
{
    none = 0,
    linux_shm_open,
    linux_shm_unlink,
    linux_ftruncate,
    linux_reserve,
    linux_map_primary,
    linux_map_mirror,
    win_reserve,
    win_split,
    win_create_section,
    win_map_first,
    win_map_second,
    mac_allocate,
    mac_remap,
};

inline std::atomic<int> failure_point {static_cast<int>(FailurePoint::none)};
inline std::atomic<std::size_t> granularity_override {0};
inline std::atomic<long long> live_resources {0};
inline std::atomic<long long> acquired_resources {0};
inline std::atomic<long long> released_resources {0};

inline bool should_fail(FailurePoint point) noexcept
{
    return failure_point.load(std::memory_order_relaxed) == static_cast<int>(point);
}
inline void set_failure(FailurePoint point) noexcept
{
    failure_point.store(static_cast<int>(point), std::memory_order_relaxed);
}
inline void clear_failure() noexcept
{
    failure_point.store(static_cast<int>(FailurePoint::none), std::memory_order_relaxed);
}
inline void set_granularity_override(std::size_t value) noexcept
{
    granularity_override.store(value, std::memory_order_relaxed);
}
inline void clear_granularity_override() noexcept
{
    granularity_override.store(0, std::memory_order_relaxed);
}
inline long long live() noexcept { return live_resources.load(std::memory_order_relaxed); }
inline long long acquired() noexcept
{
    return acquired_resources.load(std::memory_order_relaxed);
}
inline long long released() noexcept
{
    return released_resources.load(std::memory_order_relaxed);
}
inline void reset_stats() noexcept
{
    acquired_resources.store(0, std::memory_order_relaxed);
    released_resources.store(0, std::memory_order_relaxed);
}
inline void acquire_resource() noexcept
{
    live_resources.fetch_add(1, std::memory_order_relaxed);
    acquired_resources.fetch_add(1, std::memory_order_relaxed);
}
inline void release_resource() noexcept
{
    live_resources.fetch_sub(1, std::memory_order_relaxed);
    released_resources.fetch_add(1, std::memory_order_relaxed);
}

inline std::atomic<int> diagnostic_alloc_failure {0};

inline void fail_next_diagnostic_alloc_once() noexcept
{
    diagnostic_alloc_failure.store(1, std::memory_order_relaxed);
}

inline void clear_diagnostic_alloc_failure() noexcept
{
    diagnostic_alloc_failure.store(0, std::memory_order_relaxed);
}

inline bool consume_diagnostic_alloc_failure() noexcept
{
    int expected = 1;
    return diagnostic_alloc_failure.compare_exchange_strong(expected,
                                                            0,
                                                            std::memory_order_relaxed,
                                                            std::memory_order_relaxed);
}
} // namespace ink_log_mapping_test_hook
    #define INK_LOG_MAPPING_TEST_FAIL(point) \
        ::ink_log_mapping_test_hook::should_fail(::ink_log_mapping_test_hook::FailurePoint::point)
    #define INK_LOG_MAPPING_TEST_OVERRIDE() \
        ::ink_log_mapping_test_hook::granularity_override.load(std::memory_order_relaxed)
    #define INK_LOG_MAPPING_TEST_ACQUIRE() ::ink_log_mapping_test_hook::acquire_resource()
    #define INK_LOG_MAPPING_TEST_RELEASE() ::ink_log_mapping_test_hook::release_resource()
    #define INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC() \
        do { if (::ink_log_mapping_test_hook::consume_diagnostic_alloc_failure()) throw std::bad_alloc {}; } while (false)
#else
    #define INK_LOG_MAPPING_TEST_FAIL(point) false
    #define INK_LOG_MAPPING_TEST_OVERRIDE() std::size_t {0}
    #define INK_LOG_MAPPING_TEST_ACQUIRE() ((void)0)
    #define INK_LOG_MAPPING_TEST_RELEASE() ((void)0)
    #define INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC() ((void)0)
#endif

namespace ink_log_mapping_detail
{
inline constexpr bool is_power_of_two(std::size_t value) noexcept
{
    return value != 0 && (value & (value - 1)) == 0;
}

template <typename Fn>
class ScopeExit
{
public:
    explicit ScopeExit(Fn&& fn) noexcept : fn_(std::move(fn)) {}
    ~ScopeExit() noexcept
    {
        if (active_) { fn_(); }
    }
    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;
    void release() noexcept { active_ = false; }

private:
    Fn fn_;
    bool active_ = true;
};

inline const char* platform_name() noexcept
{
#if defined(_WIN32)
    return "Windows";
#elif defined(__APPLE__)
    return "macOS";
#elif defined(__linux__)
    return "Linux";
#else
    return "unsupported";
#endif
}

inline std::string format_error(const char* platform,
                                const char* api,
                                std::size_t q,
                                std::size_t m,
                                std::string_view detail)
{
    INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
    std::string text = "MirroredMemoryMapping[platform=";
    text += platform;
    text += " api=";
    text += api;
    text += " Q=";
    text += std::to_string(q);
    text += " M=";
    text += std::to_string(m);
    text += " ";
    text += detail;
    text += "]";
    return text;
}

inline std::string native_error(const char* label, int code)
{
    INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
    std::string text = std::string(label) + "=" + std::to_string(code);
    const auto message = std::error_code(code, std::generic_category()).message();
    if (!message.empty())
    {
        text += " (";
        text += message;
        text += ")";
    }
    return text;
}

#if defined(_WIN32)
inline std::string native_error_win(DWORD code)
{
    INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
    std::string text = "winerror=" + std::to_string(static_cast<unsigned long>(code));
    const auto message = std::error_code(static_cast<int>(code), std::system_category()).message();
    if (!message.empty())
    {
        text += " (";
        text += message;
        text += ")";
    }
    return text;
}
    #ifndef MEM_RESERVE_PLACEHOLDER
        // Windows 10 1803 SDK identifier (memoryapi.h); kept here so a slightly older
        // SDK still compiles while runtime API availability is checked dynamically.
        constexpr ULONG mem_reserve_placeholder = 0x40000000u;
    #else
        constexpr ULONG mem_reserve_placeholder = MEM_RESERVE_PLACEHOLDER;
    #endif
    #ifndef MEM_REPLACE_PLACEHOLDER
        constexpr ULONG mem_replace_placeholder = 0x00004000u;
    #else
        constexpr ULONG mem_replace_placeholder = MEM_REPLACE_PLACEHOLDER;
    #endif
    #ifndef MEM_PRESERVE_PLACEHOLDER
        constexpr ULONG mem_preserve_placeholder = 0x00000002u;
    #else
        constexpr ULONG mem_preserve_placeholder = MEM_PRESERVE_PLACEHOLDER;
    #endif
    #ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
        constexpr DWORD load_library_search_system32 = 0x00000800u;
    #else
        constexpr DWORD load_library_search_system32 = LOAD_LIBRARY_SEARCH_SYSTEM32;
    #endif
#endif

#if defined(__APPLE__)
inline std::string mach_error_detail(kern_return_t kr)
{
    INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
    const char* description = ::mach_error_string(static_cast<mach_error_t>(kr));
    std::string text = "kr=" + std::to_string(static_cast<long long>(kr));
    text += " (";
    text += description != nullptr ? description : "unknown Mach error";
    text += ")";
    return text;
}
#endif
} // namespace ink_log_mapping_detail

// ==========================================
class MirroredMemoryMapping
{
public:
    enum class HugePagesPolicy : unsigned char
    {
        Never, // 不使用大页
        Try,   // 尝试大页，失败回退（默认，来自 Quill；双镜像仍是唯一路径）
        Always // 必须使用大页，失败则放弃（当前接口保留，底层仍必须双镜像）
    };

    MirroredMemoryMapping() = default;

    // requested_capacity 是逻辑队列容量 Q（向上取整为 2 的幂）；内部按平台
    // 最小粒度 G 计算单视图长度 M = max(Q, G)。低层容量/视图语义：
    //   - view_length()/capacity() 返回真实单视图长度 M，而不是逻辑容量 Q；
    //   - data() 指向 [base, base+M)，第二个等长视图位于 [base+M, base+2*M)。
    explicit MirroredMemoryMapping(std::size_t requested_capacity,
                                   HugePagesPolicy huge_pages = HugePagesPolicy::Try)
    {
        create(requested_capacity, huge_pages);
    }

    ~MirroredMemoryMapping() noexcept { release_resources(); }

    MirroredMemoryMapping(const MirroredMemoryMapping&) = delete;
    MirroredMemoryMapping& operator=(const MirroredMemoryMapping&) = delete;

    MirroredMemoryMapping(MirroredMemoryMapping&& other) noexcept
        : mapped_base_(other.mapped_base_),
          view_length_(other.view_length_),
          mirrored_(other.mirrored_)
#ifdef _WIN32
          ,
          mapping_handle_(other.mapping_handle_),
          unmap_view_ex_(other.unmap_view_ex_)
#endif
    {
        other.mapped_base_ = nullptr;
        other.view_length_ = 0;
        other.mirrored_ = false;
#ifdef _WIN32
        other.mapping_handle_ = nullptr;
        other.unmap_view_ex_ = nullptr;
#endif
    }

    MirroredMemoryMapping& operator=(MirroredMemoryMapping&& other) noexcept
    {
        if (this != &other)
        {
            release_resources();
            mapped_base_ = other.mapped_base_;
            view_length_ = other.view_length_;
            mirrored_ = other.mirrored_;
#ifdef _WIN32
            mapping_handle_ = other.mapping_handle_;
            unmap_view_ex_ = other.unmap_view_ex_;
#endif
            other.mapped_base_ = nullptr;
            other.view_length_ = 0;
            other.mirrored_ = false;
#ifdef _WIN32
            other.mapping_handle_ = nullptr;
            other.unmap_view_ex_ = nullptr;
#endif
        }
        return *this;
    }

    std::byte* data() const noexcept { return static_cast<std::byte*>(mapped_base_); }

    // 低层语义：真实单视图长度 M（旧名 capacity() 保留为兼容别名；逻辑队列
    // 容量 Q 由 SpscRingBuffer::capacity() 单独暴露）。
    std::size_t view_length() const noexcept { return view_length_; }
    std::size_t capacity() const noexcept { return view_length_; }

    // 仅当两个视图都成功建立后才为 true；默认构造、被移走及失败对象均为 false。
    bool is_mirrored() const noexcept { return mirrored_; }

    static std::size_t system_page_size()
    {
        return query_layout(1).page_size;
    }

    static std::size_t mapping_granularity()
    {
        return query_layout(1).minimum_view;
    }

private:
    struct LayoutInfo
    {
        const char* platform;
        std::size_t page_size;
        std::size_t minimum_view;
    };

    struct WindowsApi
    {
#ifdef _WIN32
        using VirtualAlloc2Fn = void* (WINAPI*)(HANDLE, void*, SIZE_T, ULONG, ULONG, void*, ULONG);
        using MapViewOfFile3Fn = void* (WINAPI*)(HANDLE,
                                                  HANDLE,
                                                  void*,
                                                  ULONG64,
                                                  SIZE_T,
                                                  ULONG,
                                                  ULONG,
                                                  void*,
                                                  ULONG);
        using UnmapViewOfFileExFn = BOOL (WINAPI*)(void*, ULONG);
        VirtualAlloc2Fn virtual_alloc2 = nullptr;
        MapViewOfFile3Fn map_view3 = nullptr;
        UnmapViewOfFileExFn unmap_view_ex = nullptr;
#else
        using VirtualAlloc2Fn = void*;
        using MapViewOfFile3Fn = void*;
        using UnmapViewOfFileExFn = void*;
#endif
    };

    [[noreturn]] static void fail_runtime(const LayoutInfo& layout,
                                          const char* api,
                                          std::size_t q,
                                          std::size_t m,
                                          std::string_view detail)
    {
        INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
        throw std::runtime_error {
            ink_log_mapping_detail::format_error(layout.platform, api, q, m, detail)};
    }

    [[noreturn]] static void fail_runtime(const char* platform,
                                          const char* api,
                                          std::size_t q,
                                          std::size_t m,
                                          std::string_view detail)
    {
        INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
        throw std::runtime_error {
            ink_log_mapping_detail::format_error(platform, api, q, m, detail)};
    }

    [[noreturn]] static void fail_length(const LayoutInfo& layout,
                                         const char* api,
                                         std::size_t q,
                                         std::size_t m,
                                         std::string_view detail)
    {
        INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
        throw std::length_error {
            ink_log_mapping_detail::format_error(layout.platform, api, q, m, detail)};
    }

    [[noreturn]] static void fail_length(const char* platform,
                                         const char* api,
                                         std::size_t q,
                                         std::size_t m,
                                         std::string_view detail)
    {
        INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
        throw std::length_error {
            ink_log_mapping_detail::format_error(platform, api, q, m, detail)};
    }

    static std::size_t normalize_capacity(std::size_t capacity)
    {
        const auto* platform = ink_log_mapping_detail::platform_name();
        if (capacity == 0)
        {
            throw std::invalid_argument {ink_log_mapping_detail::format_error(
                platform, "capacity validation", 0, 0, "capacity must be positive")};
        }
        constexpr std::size_t max_two_capacity = std::numeric_limits<std::size_t>::max() / 2;
        if (capacity > max_two_capacity)
        {
            fail_length(platform,
                        "capacity validation",
                        capacity,
                        0,
                        "capacity exceeds half of size_t; 2*M overflow");
        }
        const auto normalized = std::bit_ceil(capacity);
        if (normalized == 0 || normalized > max_two_capacity)
        {
            fail_length(platform,
                        "capacity validation",
                        capacity,
                        normalized,
                        "rounded capacity exceeds half of size_t; 2*M overflow");
        }
        return normalized;
    }

    static LayoutInfo query_layout(std::size_t q)
    {
        LayoutInfo info {ink_log_mapping_detail::platform_name(), 0, 0};
        constexpr std::size_t max_size = std::numeric_limits<std::size_t>::max();
#if defined(_WIN32)
        SYSTEM_INFO system_info {};
        ::GetSystemInfo(&system_info);
        info.page_size = static_cast<std::size_t>(system_info.dwPageSize);
        info.minimum_view = static_cast<std::size_t>(system_info.dwAllocationGranularity);
        if (!ink_log_mapping_detail::is_power_of_two(info.page_size) ||
            !ink_log_mapping_detail::is_power_of_two(info.minimum_view) ||
            info.page_size == 0 || info.minimum_view < info.page_size ||
            (info.minimum_view % info.page_size) != 0)
        {
            fail_runtime(info,
                         "GetSystemInfo",
                         q,
                         0,
                         "invalid page_size=" + std::to_string(info.page_size) +
                             " granularity=" + std::to_string(info.minimum_view) +
                             "; granularity must be a power of two compatible with page size");
        }
#elif defined(__APPLE__)
        errno = 0;
        const long raw_page = ::sysconf(_SC_PAGESIZE);
        if (raw_page <= 0 ||
            static_cast<std::size_t>(raw_page) > max_size / 2 ||
            !ink_log_mapping_detail::is_power_of_two(static_cast<std::size_t>(raw_page)))
        {
            fail_runtime(info,
                         "sysconf(_SC_PAGESIZE)",
                         q,
                         0,
                         "invalid process page size=" + std::to_string(raw_page) + "; " +
                             ink_log_mapping_detail::native_error("errno", errno));
        }
        info.page_size = static_cast<std::size_t>(raw_page);
        info.minimum_view = info.page_size;
#elif defined(__linux__)
        errno = 0;
        const long raw_page = ::sysconf(_SC_PAGESIZE);
        if (raw_page <= 0 ||
            static_cast<std::size_t>(raw_page) > max_size / 2 ||
            !ink_log_mapping_detail::is_power_of_two(static_cast<std::size_t>(raw_page)))
        {
            fail_runtime(info,
                         "sysconf(_SC_PAGESIZE)",
                         q,
                         0,
                         "invalid process page size=" + std::to_string(raw_page) + "; " +
                             ink_log_mapping_detail::native_error("errno", errno));
        }
        info.page_size = static_cast<std::size_t>(raw_page);
        info.minimum_view = info.page_size;
#else
        fail_runtime(info,
                     "SPSC mirrored mapping",
                     q,
                     0,
                     "no native dual-view mapping on this platform; ordinary buffer fallback removed (sync logging remains available)");
#endif

#ifdef INK_LOG_MIRRORED_MAPPING_TEST_HOOKS
        const auto override_granularity = INK_LOG_MAPPING_TEST_OVERRIDE();
        if (override_granularity != 0)
        {
            if (!ink_log_mapping_detail::is_power_of_two(override_granularity) ||
                override_granularity < info.page_size ||
                override_granularity < info.minimum_view ||
                override_granularity > max_size / 2)
            {
                fail_runtime(info,
                             "test granularity override",
                             q,
                             0,
                             "invalid override=" + std::to_string(override_granularity) +
                                 " page_size=" + std::to_string(info.page_size) +
                                 " actual_granularity=" + std::to_string(info.minimum_view));
            }
            info.minimum_view = override_granularity;
        }
#endif
        if (!ink_log_mapping_detail::is_power_of_two(info.page_size) ||
            !ink_log_mapping_detail::is_power_of_two(info.minimum_view) ||
            info.page_size == 0 || info.minimum_view < info.page_size ||
            (info.minimum_view % info.page_size) != 0 || info.minimum_view > max_size / 2)
        {
            fail_runtime(info,
                         "layout validation",
                         q,
                         0,
                         "invalid page_size=" + std::to_string(info.page_size) +
                             " granularity=" + std::to_string(info.minimum_view));
        }
        return info;
    }

    void create(std::size_t requested_capacity, HugePagesPolicy huge_pages)
    {
        (void)huge_pages; // 接口保留；任何成功对象都必须走真实双镜像
        const auto q = normalize_capacity(requested_capacity);
        const auto layout = query_layout(q);
        const std::size_t m = q > layout.minimum_view ? q : layout.minimum_view;
        if (!ink_log_mapping_detail::is_power_of_two(m) ||
            m > std::numeric_limits<std::size_t>::max() / 2)
        {
            fail_length(layout,
                        "layout validation",
                        q,
                        m,
                        "M is not a valid power-of-two view or 2*M overflows size_t");
        }
#if defined(_WIN32)
        create_windows(layout, q, m);
#elif defined(__APPLE__)
        create_macos(layout, q, m);
#elif defined(__linux__)
        create_linux(layout, q, m);
#else
        (void)layout;
#endif
    }

#if defined(__linux__)
    void create_linux(const LayoutInfo& layout, std::size_t q, std::size_t m)
    {
        const std::size_t total = 2 * m;
        static std::atomic<unsigned long long> shm_sequence {0};
        const auto sequence = shm_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
        char shm_name[128] {};
        const int written = std::snprintf(shm_name,
                                          sizeof(shm_name),
                                          "/ink_log_mirror_%lld_%llu",
                                          static_cast<long long>(::getpid()),
                                          static_cast<unsigned long long>(sequence));
        if (written <= 0 || static_cast<std::size_t>(written) >= sizeof(shm_name))
        {
            fail_runtime(layout,
                         "shm_open",
                         q,
                         m,
                         "generated shared-memory name exceeds buffer");
        }

        int fd = -1;
        if (INK_LOG_MAPPING_TEST_FAIL(linux_shm_open))
        {
            errno = EIO;
        }
        else
        {
            fd = ::shm_open(shm_name, O_CREAT | O_RDWR | O_EXCL, S_IRUSR | S_IWUSR);
        }
        if (fd < 0)
        {
            const int error = errno;
            const auto detail = ink_log_mapping_detail::native_error("errno", error);
            fail_runtime(layout, "shm_open", q, m, detail + " name=" + shm_name);
        }
        INK_LOG_MAPPING_TEST_ACQUIRE();

        // Bind fd ownership immediately; every failure / diagnostic allocation
        // below unwinds through this guard instead of relying on manual cleanup.
        ink_log_mapping_detail::ScopeExit fd_guard(
            [&]() noexcept
            {
                if (fd >= 0)
                {
                    if (::close(fd) == 0) { INK_LOG_MAPPING_TEST_RELEASE(); }
                    fd = -1;
                }
            });

        bool unlink_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(linux_shm_unlink))
        {
            errno = EIO;
            unlink_ok = false;
        }
        else if (::shm_unlink(shm_name) != 0)
        {
            unlink_ok = false;
        }
        if (!unlink_ok)
        {
            const int error = errno;
            // Best-effort removal before diagnostic construction; the original
            // error is preserved and fd cleanup runs through fd_guard on unwind.
            (void)::shm_unlink(shm_name);
            const auto detail = ink_log_mapping_detail::native_error("errno", error);
            fail_runtime(layout, "shm_unlink", q, m, detail + " name=" + shm_name);
        }

        if (m > static_cast<std::size_t>(std::numeric_limits<off_t>::max()))
        {
            INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
            fail_length(layout,
                        "ftruncate",
                        q,
                        m,
                        "M exceeds off_t max=" +
                            std::to_string(static_cast<long long>(std::numeric_limits<off_t>::max())));
        }

        bool truncate_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(linux_ftruncate))
        {
            errno = EIO;
            truncate_ok = false;
        }
        else if (::ftruncate(fd, static_cast<off_t>(m)) != 0)
        {
            truncate_ok = false;
        }
        if (!truncate_ok)
        {
            const int error = errno;
            const auto detail = ink_log_mapping_detail::native_error("errno", error);
            fail_runtime(layout, "ftruncate", q, m, detail);
        }

        void* reserve = nullptr;
        bool reserve_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(linux_reserve))
        {
            errno = EIO;
            reserve_ok = false;
        }
        else
        {
            errno = 0;
            reserve = ::mmap(nullptr, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (reserve == MAP_FAILED)
            {
                reserve_ok = false;
                reserve = nullptr;
            }
        }
        if (!reserve_ok)
        {
            const int error = errno;
            const auto detail = ink_log_mapping_detail::native_error("errno", error);
            fail_runtime(layout, "mmap(reserve)", q, m, detail);
        }
        INK_LOG_MAPPING_TEST_ACQUIRE();

        ink_log_mapping_detail::ScopeExit reserve_guard(
            [&]() noexcept
            {
                if (reserve != nullptr)
                {
                    if (::munmap(reserve, total) == 0) { INK_LOG_MAPPING_TEST_RELEASE(); }
                    reserve = nullptr;
                }
            });

        void* primary = nullptr;
        bool primary_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(linux_map_primary))
        {
            errno = EIO;
            primary_ok = false;
        }
        else
        {
            errno = 0;
            primary = ::mmap(reserve,
                             m,
                             PROT_READ | PROT_WRITE,
                             MAP_SHARED | MAP_FIXED | MAP_POPULATE,
                             fd,
                             0);
            if (primary != reserve)
            {
                primary_ok = false;
            }
        }
        if (!primary_ok)
        {
            const int error = errno != 0 ? errno : EINVAL;
            if (primary != nullptr && primary != MAP_FAILED && primary != reserve)
            {
                ::munmap(primary, m);
            }
            const auto detail = ink_log_mapping_detail::native_error("errno", error);
            fail_runtime(layout, "mmap(primary MAP_SHARED|MAP_FIXED)", q, m, detail);
        }

        void* const mirror_target = static_cast<std::byte*>(reserve) + m;
        void* mirror = nullptr;
        bool mirror_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(linux_map_mirror))
        {
            errno = EIO;
            mirror_ok = false;
        }
        else
        {
            errno = 0;
            mirror = ::mmap(mirror_target,
                            m,
                            PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_FIXED | MAP_POPULATE,
                            fd,
                            0);
            if (mirror != mirror_target)
            {
                mirror_ok = false;
            }
        }
        if (!mirror_ok)
        {
            const int error = errno != 0 ? errno : EINVAL;
            if (mirror != nullptr && mirror != MAP_FAILED && mirror != mirror_target)
            {
                ::munmap(mirror, m);
            }
            const auto detail = ink_log_mapping_detail::native_error("errno", error);
            fail_runtime(layout, "mmap(mirror MAP_SHARED|MAP_FIXED)", q, m, detail);
        }

        bool close_ok = true;
        if (::close(fd) != 0) { close_ok = false; }
        if (!close_ok)
        {
            const int error = errno;
            fd = -1;
            INK_LOG_MAPPING_TEST_RELEASE();
            const auto detail = ink_log_mapping_detail::native_error("errno", error);
            fail_runtime(layout, "close", q, m, detail);
        }
        INK_LOG_MAPPING_TEST_RELEASE();
        fd = -1;
        fd_guard.release();
        reserve_guard.release();

        mapped_base_ = reserve;
        view_length_ = m;
        mirrored_ = true;
    }
#endif

#if defined(_WIN32)
    static FARPROC resolve_windows_proc(const char* name) noexcept
    {
        const wchar_t* const modules[] = {L"KernelBase.dll", L"kernel32.dll"};
        for (const wchar_t* module_name : modules)
        {
            HMODULE module = ::GetModuleHandleW(module_name);
            if (module != nullptr)
            {
                if (FARPROC proc = ::GetProcAddress(module, name)) { return proc; }
            }
        }
        static HMODULE apiset = []() noexcept -> HMODULE
        {
            HMODULE existing = ::GetModuleHandleW(L"api-ms-win-core-memory-l1-1-6.dll");
            if (existing != nullptr) { return existing; }
            return ::LoadLibraryExW(L"api-ms-win-core-memory-l1-1-6.dll",
                                    nullptr,
                                    ink_log_mapping_detail::load_library_search_system32);
        }();
        if (apiset != nullptr) { return ::GetProcAddress(apiset, name); }
        return nullptr;
    }

    static WindowsApi load_windows_api(const LayoutInfo& layout, std::size_t q, std::size_t m)
    {
        WindowsApi api {};
        api.virtual_alloc2 = reinterpret_cast<WindowsApi::VirtualAlloc2Fn>(
            resolve_windows_proc("VirtualAlloc2"));
        if (api.virtual_alloc2 == nullptr)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : 127;
            fail_runtime(layout,
                         "GetProcAddress(VirtualAlloc2)",
                         q,
                         m,
                         ink_log_mapping_detail::native_error_win(error) +
                             " requires Windows 10 1803+ memory API");
        }
        api.map_view3 = reinterpret_cast<WindowsApi::MapViewOfFile3Fn>(
            resolve_windows_proc("MapViewOfFile3"));
        if (api.map_view3 == nullptr)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : 127;
            fail_runtime(layout,
                         "GetProcAddress(MapViewOfFile3)",
                         q,
                         m,
                         ink_log_mapping_detail::native_error_win(error) +
                             " requires Windows 10 1803+ memory API");
        }
        api.unmap_view_ex = reinterpret_cast<WindowsApi::UnmapViewOfFileExFn>(
            resolve_windows_proc("UnmapViewOfFileEx"));
        if (api.unmap_view_ex == nullptr)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : 127;
            fail_runtime(layout,
                         "GetProcAddress(UnmapViewOfFileEx)",
                         q,
                         m,
                         ink_log_mapping_detail::native_error_win(error) +
                             " requires Windows 10 1803+ memory API");
        }
        return api;
    }

    void create_windows(const LayoutInfo& layout, std::size_t q, std::size_t m)
    {
        const auto api = load_windows_api(layout, q, m);
        const std::size_t total = 2 * m;
        const DWORD section_high = static_cast<DWORD>(static_cast<unsigned long long>(m) >> 32);
        const DWORD section_low = static_cast<DWORD>(static_cast<unsigned long long>(m) & 0xFFFFFFFFu);

        void* base = nullptr;
        bool reserve_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(win_reserve))
        {
            ::SetLastError(ERROR_GEN_FAILURE);
            reserve_ok = false;
        }
        else
        {
            base = api.virtual_alloc2(::GetCurrentProcess(),
                                      nullptr,
                                      static_cast<SIZE_T>(total),
                                      MEM_RESERVE | ink_log_mapping_detail::mem_reserve_placeholder,
                                      PAGE_NOACCESS,
                                      nullptr,
                                      0);
            reserve_ok = base != nullptr;
        }
        if (!reserve_ok)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : ERROR_GEN_FAILURE;
            const auto detail = ink_log_mapping_detail::native_error_win(error);
            fail_runtime(layout,
                         "VirtualAlloc2(MEM_RESERVE|MEM_RESERVE_PLACEHOLDER)",
                         q,
                         m,
                         detail);
        }
        INK_LOG_MAPPING_TEST_ACQUIRE(); // one 2*M reservation placeholder

        ink_log_mapping_detail::ScopeExit reserve_guard(
            [&]() noexcept
            {
                if (base != nullptr)
                {
                    if (::VirtualFree(base, 0, MEM_RELEASE)) { INK_LOG_MAPPING_TEST_RELEASE(); }
                    base = nullptr;
                }
            });

        bool split_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(win_split))
        {
            ::SetLastError(ERROR_GEN_FAILURE);
            split_ok = false;
        }
        else if (!::VirtualFree(base,
                                static_cast<SIZE_T>(m),
                                MEM_RELEASE | ink_log_mapping_detail::mem_preserve_placeholder))
        {
            split_ok = false;
        }
        if (!split_ok)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : ERROR_GEN_FAILURE;
            const auto detail = ink_log_mapping_detail::native_error_win(error);
            fail_runtime(layout, "VirtualFree(MEM_PRESERVE_PLACEHOLDER)", q, m, detail);
        }
        // Split: one reservation became two independent placeholders.
        reserve_guard.release();
        INK_LOG_MAPPING_TEST_RELEASE();
        INK_LOG_MAPPING_TEST_ACQUIRE();
        INK_LOG_MAPPING_TEST_ACQUIRE();

        void* second_placeholder = static_cast<std::byte*>(base) + m;
        ink_log_mapping_detail::ScopeExit first_placeholder_guard(
            [&]() noexcept
            {
                if (base != nullptr)
                {
                    if (::VirtualFree(base, 0, MEM_RELEASE)) { INK_LOG_MAPPING_TEST_RELEASE(); }
                    base = nullptr;
                }
            });
        ink_log_mapping_detail::ScopeExit second_placeholder_guard(
            [&]() noexcept
            {
                if (second_placeholder != nullptr)
                {
                    if (::VirtualFree(second_placeholder, 0, MEM_RELEASE))
                    {
                        INK_LOG_MAPPING_TEST_RELEASE();
                    }
                    second_placeholder = nullptr;
                }
            });

        HANDLE section = nullptr;
        bool section_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(win_create_section))
        {
            ::SetLastError(ERROR_GEN_FAILURE);
            section_ok = false;
        }
        else
        {
            section = ::CreateFileMappingW(INVALID_HANDLE_VALUE,
                                           nullptr,
                                           PAGE_READWRITE,
                                           section_high,
                                           section_low,
                                           nullptr);
            section_ok = section != nullptr;
        }
        if (!section_ok)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : ERROR_GEN_FAILURE;
            const auto detail = ink_log_mapping_detail::native_error_win(error);
            fail_runtime(layout, "CreateFileMappingW", q, m, detail);
        }
        INK_LOG_MAPPING_TEST_ACQUIRE(); // section handle

        ink_log_mapping_detail::ScopeExit section_guard(
            [&]() noexcept
            {
                if (section != nullptr)
                {
                    if (::CloseHandle(section)) { INK_LOG_MAPPING_TEST_RELEASE(); }
                    section = nullptr;
                }
            });

        void* primary = nullptr;
        bool primary_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(win_map_first))
        {
            ::SetLastError(ERROR_GEN_FAILURE);
            primary_ok = false;
        }
        else
        {
            primary = api.map_view3(section,
                                    ::GetCurrentProcess(),
                                    base,
                                    0,
                                    static_cast<SIZE_T>(m),
                                    ink_log_mapping_detail::mem_replace_placeholder,
                                    PAGE_READWRITE,
                                    nullptr,
                                    0);
            primary_ok = primary == base;
        }
        if (!primary_ok)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : ERROR_INVALID_ADDRESS;
            if (primary != nullptr && primary != base)
            {
                api.unmap_view_ex(primary, 0);
            }
            const auto detail = ink_log_mapping_detail::native_error_win(error);
            fail_runtime(layout, "MapViewOfFile3(primary)", q, m, detail);
        }
        // Placeholder 1 became the primary mapped view.
        first_placeholder_guard.release();
        INK_LOG_MAPPING_TEST_RELEASE();
        INK_LOG_MAPPING_TEST_ACQUIRE();
        ink_log_mapping_detail::ScopeExit primary_view_guard(
            [&]() noexcept
            {
                if (base != nullptr)
                {
                    if (api.unmap_view_ex(base, 0)) { INK_LOG_MAPPING_TEST_RELEASE(); }
                    base = nullptr;
                }
            });

        void* mirror = nullptr;
        bool mirror_ok = true;
        if (INK_LOG_MAPPING_TEST_FAIL(win_map_second))
        {
            ::SetLastError(ERROR_GEN_FAILURE);
            mirror_ok = false;
        }
        else
        {
            mirror = api.map_view3(section,
                                   ::GetCurrentProcess(),
                                   second_placeholder,
                                   0,
                                   static_cast<SIZE_T>(m),
                                   ink_log_mapping_detail::mem_replace_placeholder,
                                   PAGE_READWRITE,
                                   nullptr,
                                   0);
            mirror_ok = mirror == second_placeholder;
        }
        if (!mirror_ok)
        {
            const DWORD raw_error = ::GetLastError();
            const DWORD error = raw_error != 0 ? raw_error : ERROR_INVALID_ADDRESS;
            if (mirror != nullptr && mirror != second_placeholder)
            {
                api.unmap_view_ex(mirror, 0);
            }
            const auto detail = ink_log_mapping_detail::native_error_win(error);
            fail_runtime(layout, "MapViewOfFile3(mirror)", q, m, detail);
        }
        // Placeholder 2 became the mirror mapped view.
        second_placeholder_guard.release();
        INK_LOG_MAPPING_TEST_RELEASE();
        INK_LOG_MAPPING_TEST_ACQUIRE();

        primary_view_guard.release();
        section_guard.release();
        mapped_base_ = base;
        view_length_ = m;
        mapping_handle_ = section;
        unmap_view_ex_ = api.unmap_view_ex;
        mirrored_ = true;
    }
#endif

#if defined(__APPLE__)
    void create_macos(const LayoutInfo& layout, std::size_t q, std::size_t m)
    {
        constexpr std::size_t max_size = std::numeric_limits<std::size_t>::max();
        const std::size_t total = 2 * m;
        if (m > static_cast<std::size_t>(std::numeric_limits<mach_vm_size_t>::max()) ||
            total > static_cast<std::size_t>(std::numeric_limits<mach_vm_size_t>::max()) ||
            m > static_cast<std::size_t>(std::numeric_limits<mach_vm_address_t>::max()) ||
            total > static_cast<std::size_t>(std::numeric_limits<std::uintptr_t>::max()))
        {
            INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
            fail_length(layout,
                        "mach_vm_allocate",
                        q,
                        m,
                        "M or 2*M does not fit mach_vm_size_t/mach_vm_address_t/uintptr_t");
        }

        mach_vm_address_t base = 0;
        kern_return_t kr = KERN_SUCCESS;
        if (INK_LOG_MAPPING_TEST_FAIL(mac_allocate))
        {
            kr = KERN_FAILURE;
        }
        else
        {
            kr = ::mach_vm_allocate(::mach_task_self(),
                                    &base,
                                    static_cast<mach_vm_size_t>(total),
                                    VM_FLAGS_ANYWHERE);
        }
        if (kr != KERN_SUCCESS)
        {
            const auto detail = ink_log_mapping_detail::mach_error_detail(kr);
            fail_runtime(layout, "mach_vm_allocate", q, m, detail);
        }
        if (base == 0)
        {
            INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
            fail_runtime(layout,
                         "mach_vm_allocate(address validation)",
                         q,
                         m,
                         "invalid allocated base=0");
        }
        INK_LOG_MAPPING_TEST_ACQUIRE(); // one 2*M Mach VM allocation (owned immediately)
        ink_log_mapping_detail::ScopeExit allocation_guard(
            [&]() noexcept
            {
                if (base != 0)
                {
                    if (::mach_vm_deallocate(::mach_task_self(),
                                             base,
                                             static_cast<mach_vm_size_t>(total)) == KERN_SUCCESS)
                    {
                        INK_LOG_MAPPING_TEST_RELEASE();
                    }
                    base = 0;
                }
            });
        if ((base % static_cast<mach_vm_address_t>(layout.page_size)) != 0 ||
            base > static_cast<mach_vm_address_t>(std::numeric_limits<std::uintptr_t>::max()) ||
            base > static_cast<mach_vm_address_t>(max_size - m))
        {
            INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
            const auto detail = "invalid allocated base=" + std::to_string(base);
            fail_runtime(layout,
                         "mach_vm_allocate(address validation)",
                         q,
                         m,
                         detail);
        }

        const mach_vm_address_t target =
            base + static_cast<mach_vm_address_t>(m);
        mach_vm_address_t remap_target = target;
        vm_prot_t current_protection = VM_PROT_READ | VM_PROT_WRITE;
        vm_prot_t maximum_protection = VM_PROT_READ | VM_PROT_WRITE;
        kr = KERN_SUCCESS;
        if (INK_LOG_MAPPING_TEST_FAIL(mac_remap))
        {
            kr = KERN_FAILURE;
        }
        else
        {
            kr = ::mach_vm_remap(::mach_task_self(),
                                 &remap_target,
                                 static_cast<mach_vm_size_t>(m),
                                 0,
                                 VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                 ::mach_task_self(),
                                 base,
                                 FALSE,
                                 &current_protection,
                                 &maximum_protection,
                                 VM_INHERIT_DEFAULT);
        }
        const bool permissions_ok =
            (current_protection & (VM_PROT_READ | VM_PROT_WRITE)) ==
            (VM_PROT_READ | VM_PROT_WRITE);
        if (kr != KERN_SUCCESS || remap_target != target || !permissions_ok)
        {
            std::string detail;
            if (kr != KERN_SUCCESS)
            {
                detail = ink_log_mapping_detail::mach_error_detail(kr);
            }
            else
            {
                INK_LOG_MAPPING_TEST_DIAGNOSTIC_ALLOC();
                detail = "kr=0 returned_target=" + std::to_string(remap_target) +
                         " expected_target=" + std::to_string(target) +
                         " current_protection=" + std::to_string(current_protection) +
                         " maximum_protection=" + std::to_string(maximum_protection);
            }
            fail_runtime(layout, "mach_vm_remap", q, m, detail);
        }
        allocation_guard.release();

        mapped_base_ = reinterpret_cast<void*>(static_cast<std::uintptr_t>(base));
        view_length_ = m;
        mirrored_ = true;
    }
#endif

    void release_resources() noexcept
    {
        if (mapped_base_ == nullptr) { return; }
#if defined(__linux__)
        const bool first_ok = ::munmap(mapped_base_, view_length_) == 0;
        const bool second_ok =
            ::munmap(static_cast<std::byte*>(mapped_base_) + view_length_, view_length_) == 0;
        if (first_ok && second_ok) { INK_LOG_MAPPING_TEST_RELEASE(); }
#elif defined(_WIN32)
        if (unmap_view_ex_ != nullptr)
        {
            if (unmap_view_ex_(mapped_base_, 0)) { INK_LOG_MAPPING_TEST_RELEASE(); }
            if (unmap_view_ex_(static_cast<std::byte*>(mapped_base_) + view_length_, 0))
            {
                INK_LOG_MAPPING_TEST_RELEASE();
            }
        }
        if (mapping_handle_ != nullptr)
        {
            if (::CloseHandle(mapping_handle_)) { INK_LOG_MAPPING_TEST_RELEASE(); }
            mapping_handle_ = nullptr;
        }
        unmap_view_ex_ = nullptr;
#elif defined(__APPLE__)
        const auto base = static_cast<mach_vm_address_t>(
            reinterpret_cast<std::uintptr_t>(mapped_base_));
        if (::mach_vm_deallocate(::mach_task_self(),
                                 base,
                                 static_cast<mach_vm_size_t>(2 * view_length_)) == KERN_SUCCESS)
        {
            INK_LOG_MAPPING_TEST_RELEASE();
        }
#else
        // No native mirrored mapping is ever constructed on unsupported platforms.
#endif
        mapped_base_ = nullptr;
        view_length_ = 0;
        mirrored_ = false;
    }

    void* mapped_base_ = nullptr;
    std::size_t view_length_ = 0;
    bool mirrored_ = false;
#ifdef _WIN32
    HANDLE mapping_handle_ = nullptr;
    WindowsApi::UnmapViewOfFileExFn unmap_view_ex_ = nullptr;
#endif
};

// ==========================================
// SPSC 镜像环形缓冲区
// 单生产者单消费者，无锁、投机写入；所有成功实例都拥有真实双镜像映射。
//
// 核心设计:
//   1. 逻辑容量 Q（capacity()）与真实单视图长度 M（view_length()）分离：
//      Q 决定队列满/Block/Drop/flush/批量阈值；M 是地址掩码和镜像间距。
//      两个视图是 [base, base+M) 与 [base+M, base+2*M)，M >= Q 且为 2 的幂。
//      因此可积压字节数不超过 Q，但地址按 absolute_position & (M-1) 定位，
//      无需跳尾标记、尾部填充或单映射回退分支。
//   2. 单调递增位置: write_position 与 write_limit 使用绝对字节位置；
//      write_limit = nread + Q。
//   3. 投机写入: writer 缓存 write_limit，减少跨核原子 load。
//   4. 批量读取提交: consumer 累积到 Q 的 5% 后提交 write_limit。
// ==========================================
class SpscRingBuffer
{
public:
    // capacity 可以是任意正数；逻辑容量 Q 向上取整到 2 的幂。
    // 真实单视图长度 M 由 MirroredMemoryMapping 按平台粒度选择并满足 M >= Q。
    explicit SpscRingBuffer(std::size_t capacity = 256 * 1024,
                            MirroredMemoryMapping::HugePagesPolicy huge_pages =
                                MirroredMemoryMapping::HugePagesPolicy::Try)
        : buffer_capacity(normalize_capacity(capacity)),
          ring_buffer(buffer_capacity, huge_pages),
          write_position {0},
          write_base(ring_buffer.data()),
          view_length_(ring_buffer.view_length()),
          position_mask(view_length_ - 1),
          writer_cached_write_limit(buffer_capacity),
          writer_cached_write_position(0),
          write_limit(buffer_capacity),
          read_commit_threshold(std::max<std::size_t>(1, buffer_capacity / 20)),
          read_uncommitted(0),
          reader_pending_write_limit(buffer_capacity)
    {
        if (ring_buffer.data() == nullptr || !ring_buffer.is_mirrored() ||
            view_length_ < buffer_capacity ||
            !ink_log_mapping_detail::is_power_of_two(view_length_))
        {
            throw std::runtime_error {
                "SpscRingBuffer: mirrored ring buffer mapping is unavailable or invalid"};
        }
    }

    using Span = std::span<std::byte>;

    Span write_span_spec(std::size_t min_size = 0) noexcept
    {
        return prepare_write_span(min_size,
                                  writer_cached_write_limit - writer_cached_write_position);
    }

    Span write_span(std::size_t min_size = 0) noexcept
    {
        writer_cached_write_limit = write_limit.load(std::memory_order_acquire);
        return prepare_write_span(min_size,
                                  writer_cached_write_limit - writer_cached_write_position);
    }

    void commit(std::size_t nbytes) noexcept
    {
        writer_cached_write_position += nbytes;
        write_position.store(writer_cached_write_position, std::memory_order_release);
#ifdef INK_LOG_CACHE_LINE_OPT
    #if defined(__SSE2__)
        {
            constexpr std::size_t cache_line = 64;
            auto* cur = write_base + ((writer_cached_write_position - nbytes) & position_mask);
            auto* end = write_base + (writer_cached_write_position & position_mask);
            for (; cur < end; cur += cache_line) { _mm_clflushopt(cur); }
        }
    #endif
#endif
    }

    Span read_span() noexcept
    {
        const std::size_t nread = write_limit.load(std::memory_order_relaxed) - buffer_capacity;
        const std::size_t offset = nread & position_mask;
        std::byte* begin = ring_buffer.data() + offset;
        const std::size_t available = write_position.load(std::memory_order_acquire) - nread;
        return {begin, available};
    }

    // 首段视图终点 base+M；跨过该地址的下一条帧由 normalize_position 归一到 base+offset。
    std::byte* buffer_end() const noexcept { return ring_buffer.data() + view_length_; }

    std::byte* normalize_position(std::byte* pos) const noexcept
    {
        if (pos >= buffer_end()) [[unlikely]] { pos -= view_length_; }
        return pos;
    }

    bool is_mirrored() const noexcept { return ring_buffer.is_mirrored(); }

    // 逻辑容量 Q；任何时刻可积压字节数不超过 Q。
    std::size_t capacity() const noexcept { return buffer_capacity; }

    // 真实单视图长度 M（地址掩码/别名间距）；仅测试/诊断使用。
    std::size_t view_length() const noexcept { return view_length_; }

    void consume(std::size_t nbytes) noexcept
    {
        read_uncommitted += nbytes;
        reader_pending_write_limit += nbytes;
        if (read_uncommitted >= read_commit_threshold) [[unlikely]]
        {
            write_limit.store(reader_pending_write_limit, std::memory_order_release);
            write_limit.notify_all();
            read_uncommitted = 0;
        }
    }

    void commit_read() noexcept
    {
        if (read_uncommitted > 0)
        {
            write_limit.store(reader_pending_write_limit, std::memory_order_release);
            write_limit.notify_all();
            read_uncommitted = 0;
        }
    }

    void wait_for_space(std::size_t min_size) noexcept
    {
        writer_cached_write_limit = write_limit.load(std::memory_order_acquire);
        if (writer_cached_write_limit - writer_cached_write_position >= min_size) { return; }
#ifdef INK_LOG_ASYNC_TEST_HOOKS
        ink_log_test_hook::invoke(ink_log_test_hook::on_block_wait_enter);
#endif

        for (int spin = 0; spin < 64; ++spin)
        {
            std::this_thread::yield();
            writer_cached_write_limit = write_limit.load(std::memory_order_acquire);
            if (writer_cached_write_limit - writer_cached_write_position >= min_size) { return; }
        }

        while (writer_cached_write_limit - writer_cached_write_position < min_size)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
            writer_cached_write_limit = write_limit.load(std::memory_order_acquire);
        }
    }

    [[nodiscard]] std::size_t write_position_snapshot() const noexcept
    {
        return write_position.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::size_t read_position_snapshot() const noexcept
    {
        return write_limit.load(std::memory_order_acquire) - buffer_capacity;
    }

private:
    static std::size_t normalize_capacity(std::size_t capacity)
    {
        if (capacity == 0)
        {
            throw std::invalid_argument {"SpscRingBuffer: capacity must be positive"};
        }
        constexpr std::size_t max_two_capacity = std::numeric_limits<std::size_t>::max() / 2;
        if (capacity > max_two_capacity)
        {
            throw std::length_error {"SpscRingBuffer: capacity is too large"};
        }
        const auto normalized = std::bit_ceil(capacity);
        if (normalized == 0 || normalized > max_two_capacity)
        {
            throw std::length_error {"SpscRingBuffer: capacity is too large"};
        }
        return normalized;
    }

    Span prepare_write_span(std::size_t min_size, std::size_t available) noexcept
    {
        if (min_size > buffer_capacity || available < min_size) [[unlikely]] { return {}; }
        const std::size_t offset = writer_cached_write_position & position_mask;
        return {write_base + offset, available};
    }

    // 成员声明顺序与初始化顺序一致：ring_buffer 必须先于 write_base 有效。
    std::size_t buffer_capacity;
    MirroredMemoryMapping ring_buffer;

    alignas(64) std::atomic<std::size_t> write_position {0};

    std::byte* write_base;
    std::size_t view_length_;
    std::size_t position_mask;
    std::size_t writer_cached_write_limit;
    std::size_t writer_cached_write_position = 0;

    alignas(64) std::atomic<std::size_t> write_limit;

    std::size_t read_commit_threshold;
    std::size_t read_uncommitted;
    std::size_t reader_pending_write_limit;
};

#include <atomic>
#include <csignal>
#include <cstring>
#ifdef __linux__
    #include <unistd.h>
#endif
// ==========================================
// 信号处理器：崩溃时 flush 异步日志（来自 Quill/Reckless）
// 设计要点:
//   - 原子锁确保只进入一次
//   - SA_RESETHAND 一次性信号处理器，防止递归崩溃（来自 Reckless）
//   - sigfillset 阻塞所有信号，确保 flush 不被中断（来自 Reckless）
//   - alarm 超时保底：信号处理器卡住时强制终止（来自 Quill）
//   - 不覆盖用户已注册的自定义信号处理器（来自 Reckless）
// ==========================================

class SignalHandler
{
public:
    struct Config
    {
        // 信号处理器超时（秒），超时后 alarm 会重新 raise 原始信号强制终止
        // 防止 flush 死锁导致僵尸进程（来自 Quill）
        unsigned timeout_seconds = 20;
    };

    using FlushFunction = void (*)();

    static void install(FlushFunction flush_fn) { install(flush_fn, Config {}); }

    static void install(FlushFunction flush_fn, Config config)
    {
        auto& self = instance();
        if (self.installed.exchange(true, std::memory_order_acq_rel)) { return; }
        self.flush_fn = flush_fn;
        self.config = config;

#ifdef __linux__
        // 要捕获的致命信号
        constexpr int signals[] = {SIGSEGV, SIGABRT, SIGFPE, SIGBUS, SIGILL, SIGTERM};
        for (int sig : signals)
        {
            struct sigaction old_act;
            struct sigaction new_act;
            std::memset(&new_act, 0, sizeof(new_act));
            new_act.sa_handler = &on_signal;
            sigfillset(&new_act.sa_mask);    // 阻塞所有信号（来自 Reckless）
            new_act.sa_flags = SA_RESETHAND; // 一次性，防止递归崩溃（来自 Reckless）

            // 只覆盖 SIG_DFL，不覆盖用户自定义处理器（来自 Reckless）
            if (::sigaction(sig, nullptr, &old_act) == 0 && old_act.sa_handler == SIG_DFL)
            {
                ::sigaction(sig, &new_act, nullptr);
            }
        }
#else
        // 非Linux平台：std::signal（简化版，无SA_RESETHAND）
        constexpr int signals[] = {SIGSEGV, SIGABRT, SIGFPE, SIGILL, SIGTERM};
        for (int sig : signals)
        {
            auto* old = std::signal(sig, &on_signal_std);
            if (old != SIG_DFL && old != SIG_ERR) { std::signal(sig, old); }
        }
#endif
    }

    static void uninstall()
    {
        auto& self = instance();
        if (!self.installed.exchange(false, std::memory_order_acq_rel)) { return; }

#ifdef __linux__
        // 恢复默认处理器
        constexpr int signals[] = {SIGSEGV, SIGABRT, SIGFPE, SIGBUS, SIGILL, SIGTERM};
        for (int sig : signals)
        {
            struct sigaction act;
            std::memset(&act, 0, sizeof(act));
            act.sa_handler = SIG_DFL;
            ::sigaction(sig, &act, nullptr);
        }
#endif
    }

private:
    static SignalHandler& instance()
    {
        static SignalHandler self;
        return self;
    }

#ifdef __linux__
    static void on_signal(int sig)
    {
        auto& self = instance();
        // 原子锁：仅第一个线程进入（来自 Quill）
        if (self.signal_lock.fetch_add(1) != 0)
        {
            while (true) { ::pause(); }
        }

        // alarm 超时保底（来自 Quill）
        if (self.config.timeout_seconds > 0)
        {
            struct sigaction act;
            std::memset(&act, 0, sizeof(act));
            act.sa_handler = &on_alarm;
            ::sigaction(SIGALRM, &act, nullptr);
            ::alarm(self.config.timeout_seconds);
        }

        // flush 异步日志
        if (self.flush_fn) { self.flush_fn(); }

        // 恢复默认并重新 raise（SA_RESETHAND 已自动恢复，但保险起见）
        std::signal(sig, SIG_DFL);
        ::raise(sig);
    }

    static void on_alarm(int)
    {
        // alarm 超时：强制终止，防止僵尸进程（来自 Quill）
        ::_exit(128 + SIGALRM);
    }
#else
    static void on_signal_std(int sig)
    {
        auto& self = instance();
        if (self.flush_fn) { self.flush_fn(); }
        std::signal(sig, SIG_DFL);
        ::raise(sig);
    }
#endif

    FlushFunction flush_fn = nullptr;
    Config config;
    std::atomic<bool> installed {false};
    std::atomic<unsigned> signal_lock {0};
};

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>
#include <type_traits>
// 前向声明
template <typename SinksType>
class AsyncLoggerCore;

// ==========================================
// 异步消费端的分发契约
//
// 环形缓冲区里每一帧的头部保存一个函数指针，指向由该帧实际参数类型
// 实例化的 trampoline。消费线程只认识这个统一签名，不需要知道参数类型。
//
// 参数: 输出消息、当前帧起始位置、Core 引用、时间戳字符串、logger 名称
// 返回: 下一帧的起始位置
// ==========================================
template <typename SinksType>
using DispatchFunction = std::byte* (*)(FormattedMsg& msg,
                                        std::byte* record,
                                        AsyncLoggerCore<SinksType>& core,
                                        std::chrono::system_clock::time_point const*
                                            shared_time,
                                        RecordMetadataView* metadata,
                                        LogRecordView* record_view) noexcept;

// 向上对齐到 alignment 的倍数（alignment 必须是 2 的幂）
//
// 截至 C++26，标准库仍没有 std::align_up / std::align_down。
// std::align 是指针版且语义不同，std::assume_aligned 只是断言，
// std::is_sufficiently_aligned（C++26）是检查而非计算，都不能替代。
template <typename T>
constexpr T align_up(T value, T alignment) noexcept
{ return (value + (alignment - 1)) & ~(alignment - 1); }

// 从帧内偏移读取标量。
//
// 可变长度字符串后的下一个长度字段可能不在 alignof(To) 边界上，因此不能对
// 任意地址使用 assume_aligned/bit_cast 的对齐假定。memcpy 对任意对齐安全，
// 固定长度拷贝在优化构建中通常会内联为单次加载。
template <typename To>
[[nodiscard]] inline To load_scalar(const std::byte* p) noexcept
{
    static_assert(std::is_trivially_copyable_v<To>);
    static_assert(sizeof(To) == 4 || sizeof(To) == 8);
    To value;
    std::memcpy(&value, p, sizeof(To));
    return value;
}

#ifndef INK_LOG_ENABLE_TLS_MRU_FASTPATH
    #define INK_LOG_ENABLE_TLS_MRU_FASTPATH 1
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#ifdef __linux__
    #include <pthread.h>
    #include <sched.h>
#endif
// ==========================================
// ThreadContext：每线程 SPSC 队列（借鉴 Quill）
// 多线程共用 AsyncLogger 时，每个线程写入自己的 SPSC 队列
// 后端线程轮询所有 ThreadContext 的队列，将 MPMC 转化为 N×SPSC
// ==========================================
class ThreadContext
{
public:
    explicit ThreadContext(std::size_t capacity = 256 * 1024,
                           MirroredMemoryMapping::HugePagesPolicy huge_pages =
                               MirroredMemoryMapping::HugePagesPolicy::Try)
        : ring_buf(capacity, huge_pages)
    {}

    SpscRingBuffer ring_buf;
    std::atomic<std::size_t> dropped_count {0};
    std::atomic<bool> active {true};
    // flush 目标水位（绝对写位置）：控制面发布，消费者按此判断是否排空到边界。
    alignas(64) std::atomic<std::size_t> flush_target {0};

    std::size_t read_dropped() noexcept
    {
        if (dropped_count.load(std::memory_order_relaxed) == 0) { return 0; }
        return dropped_count.exchange(0, std::memory_order_relaxed);
    }
};

// 线程本地缓存项：Core 编号 + 该线程的 context。
// 只保存裸指针，所有权归 Core 的 contexts 容器。条目不会跨 Core 清除，
// 而是靠单调递增 core_id 校验归属，旧 Core 销毁后不会误命中新 Core 的 context；
// 条目保留到生产者线程退出。
struct ThreadLocalEntry
{
    std::uint64_t core_id;
    ThreadContext* ctx;
};

// ==========================================
// AsyncLoggerCore：消费者线程核心
// 每个 Core 拥有独立的 ThreadContext 注册表
// 轮询所有本 Core 管理的 ThreadContext 的 SPSC 队列
// ==========================================

// std::atomic<std::shared_ptr<T>> 是 C++20 标准接口，但 libc++ 尚未实现
// （Apple libc++ 与 Ubuntu libc++ 21 都会落入主模板的 trivially_copyable
// static_assert）。存在该特性宏时保持原生 std::atomic 无锁路径；缺失时用
// 互斥量保护 shared_ptr，保持相同的配置期发布/读取语义。error_handler 只在
// 设置阶段与每批/控制路径读取快照，不处于每消息热路径。
#if defined(__cpp_lib_atomic_shared_ptr) && __cpp_lib_atomic_shared_ptr >= 201711L
template <typename T>
using AtomicSharedPtr = std::atomic<std::shared_ptr<T>>;
#else
template <typename T>
class AtomicSharedPtr
{
public:
    [[nodiscard]] std::shared_ptr<T> load(
        std::memory_order = std::memory_order_seq_cst) const
    {
        std::lock_guard lock(mutex_);
        return value_;
    }

    void store(std::shared_ptr<T> value,
               std::memory_order = std::memory_order_seq_cst)
    {
        std::lock_guard lock(mutex_);
        value_ = std::move(value);
    }

private:
    mutable std::mutex mutex_;
    std::shared_ptr<T> value_;
};
#endif

template <typename SinksType = DefaultSinks>
class AsyncLoggerCore
{
    using SinksTuple = SinkTuple_t<SinksType>;
    static constexpr bool kWithEventTime =
        SinkListProducerMetadataTrait<SinksType>::needs_event_time;
    static constexpr bool kWithProducerThread =
        SinkListProducerMetadataTrait<SinksType>::needs_producer_thread;
    static constexpr bool kUsesRecordMetadata = kWithEventTime || kWithProducerThread;
    static constexpr bool kNeedsRenderedLine = sink_list_uses_rendered_line_v<SinksType>;
    static constexpr bool kUniversalRuntimeBridge = sink_list_runtime_plan_aware_v<SinksType>;
    struct NoRuntimeDispatchFlags
    {};
    using RuntimeFlagsStorage = std::conditional_t<kUniversalRuntimeBridge,
                                                   RuntimeDispatchFlags,
                                                   NoRuntimeDispatchFlags>;

    enum class LifecycleState : std::uint8_t
    {
        Created,
        RunningBackground,
        RunningManual,
        Stopping,
        Stopped,
    };

public:
    AsyncLoggerCore() : core_id_(next_core_id()) {}

    // 从 Sink 值构造
    template <typename... Args>
    requires (sizeof...(Args) == std::tuple_size_v<SinksTuple>)
    explicit AsyncLoggerCore(Args&&... args)
        : sink_tuple(std::forward<Args>(args)...), core_id_(next_core_id())
    {
        if constexpr (kUniversalRuntimeBridge)
        {
            runtime_flags_storage_ =
                SinkListRuntimePlanAware<SinksType>::flags_from_sinks(sink_tuple);
        }
    }

    AsyncLoggerCore(const AsyncLoggerCore&) = delete;
    AsyncLoggerCore& operator=(const AsyncLoggerCore&) = delete;

    ~AsyncLoggerCore() { stop(); }

    // 进程内唯一标识：线程本地缓存用它判断 Core 是否仍然有效，
    // 避免 Core 销毁后新对象复用同一地址导致缓存命中悬垂的 ThreadContext。
    [[nodiscard]] std::uint64_t id() const noexcept { return core_id_; }

    // 后端线程配置（来自 Quill）
    struct BackendConfig
    {
        int cpu_affinity = -1;    // CPU 亲和性绑定，-1 = 不绑定
        bool manual_pump = false; // true = 不创建后台线程，由调用方 poll()
    };

    void start() { start(BackendConfig {}); }

    void start(BackendConfig config)
    {
        std::unique_lock lk(lifecycle_mutex);
        if (lifecycle_state_ == LifecycleState::RunningBackground ||
            lifecycle_state_ == LifecycleState::RunningManual ||
            lifecycle_state_ == LifecycleState::Stopping)
        {
            return;
        }
        manual_pump_.store(config.manual_pump, std::memory_order_release);
        running.store(true, std::memory_order_release);
        if (config.manual_pump)
        {
            lifecycle_state_ = LifecycleState::RunningManual;
            return;
        }
        lifecycle_state_ = LifecycleState::RunningBackground;
        backend_thread = std::thread(&AsyncLoggerCore::consume_loop, this);
        // CPU 亲和性绑定：减少调度延迟和缓存失效（来自 Quill）
        if (config.cpu_affinity >= 0) { bind_backend_thread(config.cpu_affinity); }
    }

    // 手动驱动：消费当前所有可见消息，返回是否消费到数据。
    //
    // 约定：只在 BackendConfig::manual_pump == true 时由调用方使用。
    // 同一时间只允许一个 poll_once 在消费；在 shared backend / 外部消费者场景下，
    // consumer_mutex 串行化 poll、flush_all 与 sink flush。
    bool poll()
    {
        if (!manual_pump_.load(std::memory_order_acquire)) { return false; }
        std::scoped_lock lk(consumer_mutex);
        if (!running.load(std::memory_order_acquire)) { return false; }
        return poll_once();
    }

    [[nodiscard]] bool is_manual_pump() const noexcept
    { return manual_pump_.load(std::memory_order_acquire); }

    [[nodiscard]] bool is_stopped()
    {
        std::scoped_lock lk(lifecycle_mutex);
        return lifecycle_state_ == LifecycleState::Stopped;
    }

    // Step 06A：后端批次共享时间是否需要采集。
    // 直接构造 Core 时默认 true（保守兼容）；AsyncLogger 按 PatternRequirements
    // 设置精确值；SharedBackend 初始 false，共享 logger 按 OR 升级。
    void set_shared_time_required(bool required) noexcept
    { needs_shared_time_.store(required, std::memory_order_release); }

    void require_shared_time_if_needed(bool required) noexcept
    {
        if (required) { needs_shared_time_.store(true, std::memory_order_release); }
    }

    [[nodiscard]] bool shared_time_required() const noexcept
    { return needs_shared_time_.load(std::memory_order_acquire); }

#ifdef INK_LOG_ASYNC_TEST_HOOKS
    void test_set_flush_ticket_counters(std::uint64_t value) noexcept
    {
        flush_request.store(value, std::memory_order_relaxed);
        flush_done.store(value, std::memory_order_relaxed);
    }

    [[nodiscard]] static bool test_ticket_reached(std::uint64_t done, std::uint64_t ticket) noexcept
    { return ticket_reached(done, ticket); }
#endif

private:
    void bind_backend_thread(int cpu) noexcept
    {
#ifdef __linux__
        cpu_set_t cpuset;
        CPU_ZERO(&cpuset);
        CPU_SET(static_cast<std::size_t>(cpu), &cpuset);
        ::pthread_setaffinity_np(backend_thread.native_handle(), sizeof(cpuset), &cpuset);
#else
        (void)cpu;
#endif
    }

public:
    void stop()
    {
        std::thread thread_to_join;
        {
            std::unique_lock lk(lifecycle_mutex);
            if (lifecycle_state_ == LifecycleState::Stopping)
            {
                lifecycle_cv.wait(lk,
                                  [this] { return lifecycle_state_ != LifecycleState::Stopping; });
                return;
            }
            if (lifecycle_state_ == LifecycleState::Stopped)
            {
                // Step 07B：stop() 已完成排空/刷新；幂等重复 stop 不再重复触发 Sink。
                return;
            }

            lifecycle_state_ = LifecycleState::Stopping;
            running.store(false, std::memory_order_release);
            wake_counter.fetch_add(1, std::memory_order_release);
            wake_counter.notify_one();
            if (backend_thread.joinable()) { thread_to_join = std::move(backend_thread); }
        }
#ifdef INK_LOG_ASYNC_TEST_HOOKS
        ink_log_test_hook::invoke(ink_log_test_hook::on_stop_begin);
#endif
        if (thread_to_join.joinable()) { thread_to_join.join(); }

        // 后端线程已收回：先排空并刷新 Sink，再结算所有等待中的 flush 票据，
        // 保证等待者返回时刷新已经真实完成；consumer_mutex 与手动 poll/flush 串行化。
        flush_all();
        const auto outstanding = flush_request.load(std::memory_order_acquire);
        settle_flush_done_to(outstanding);
        {
            // 停止期间到达的 sync 请求也必须完成并唤醒等待者。
            std::scoped_lock lk(consumer_mutex);
            service_pending_sink_sync();
        }

        {
            std::scoped_lock lk(lifecycle_mutex);
            lifecycle_state_ = LifecycleState::Stopped;
        }
        lifecycle_cv.notify_all();
    }

    // 获取/创建当前线程在本 Core 中的 ThreadContext
    ThreadContext* get_local_context(std::size_t capacity = 256 * 1024)
    {
        auto& cache = get_tl_cache();
#if INK_LOG_ENABLE_TLS_MRU_FASTPATH
        if (cache.last_core_id == core_id_ && cache.last_ctx != nullptr) [[likely]]
        {
            return cache.last_ctx;
        }
        for (auto& [core_id, ctx] : cache.entries)
        {
            if (core_id == core_id_ && ctx) [[likely]]
            {
                cache.last_core_id = core_id_;
                cache.last_ctx = ctx;
                return ctx;
            }
        }
#else
        for (auto& [core_id, ctx] : cache)
        {
            if (core_id == core_id_ && ctx) [[likely]] { return ctx; }
        }
#endif

        // 先用 unique_ptr 持有，emplace_back 抛异常时自动释放，避免泄漏裸指针
        auto owned_ctx = std::make_unique<ThreadContext>(capacity);
        ThreadContext* ctx = owned_ctx.get();
        {
            std::scoped_lock lk(contexts_mutex);
            contexts.emplace_back(std::move(owned_ctx));
        }
        contexts_version.fetch_add(1, std::memory_order_release);
        // 通知消费者线程：新线程注册，需要刷新线程列表快照
        wake_counter.fetch_add(1, std::memory_order_release);
        wake_counter.notify_one();

#if INK_LOG_ENABLE_TLS_MRU_FASTPATH
        cache.entries.push_back({core_id_, ctx});
        cache.last_core_id = core_id_;
        cache.last_ctx = ctx;
#else
        cache.push_back({core_id_, ctx});
#endif
        return ctx;
    }

    // 唤醒消费者线程（来自 Quill 的 atomic notify 模式，替代 condition_variable）
    void notify()
    {
        wake_counter.fetch_add(1, std::memory_order_release);
        wake_counter.notify_one();
#ifdef INK_LOG_ASYNC_TEST_HOOKS
        ink_log_test_hook::invoke(ink_log_test_hook::after_wake_notify);
#endif
    }

    // 阻塞 flush：请求后端排空到调用时的全局写位置边界并刷新 Sink。
    // 边界在发票前按线程上下文捕获；持续写入不会阻止票据完成。
    void flush_async()
    {
        std::uint64_t ticket = 0;
        bool issued = false;
        bool already_stopped = false;
        {
            std::unique_lock lk(lifecycle_mutex);
            while (lifecycle_state_ == LifecycleState::Stopping)
            {
                lifecycle_cv.wait(lk,
                                  [this] { return lifecycle_state_ != LifecycleState::Stopping; });
            }
            if (lifecycle_state_ == LifecycleState::RunningBackground)
            {
                // 先捕获目标再发布票据：消费者看到票据时边界已可见。
                capture_flush_targets();
                ticket = flush_request.fetch_add(1, std::memory_order_acq_rel) + 1;
                issued = true;
            }
            else if (lifecycle_state_ == LifecycleState::Stopped) { already_stopped = true; }
        }
        if (!issued)
        {
            // ManualPump / 未启动：当前线程直接排空并刷新，与手动消费串行。
            // 已 Stopped 的 Core 在 stop() 中已完成排空/刷新，重复 flush 不再触发 Sink。
            if (already_stopped) { return; }
            flush_all();
            return;
        }

        notify();
#ifdef INK_LOG_ASYNC_TEST_HOOKS
        ink_log_test_hook::invoke(ink_log_test_hook::after_flush_ticket);
#endif

        auto seen = flush_done.load(std::memory_order_acquire);
        while (!ticket_reached(seen, ticket))
        {
            flush_done.wait(seen, std::memory_order_acquire);
            seen = flush_done.load(std::memory_order_acquire);
        }
    }

    // Step 07A：先按 flush 语义等待目标消息被消费并刷新用户态缓冲，再请求
    // Sink::sync()（文件 Sink 为 flush + fsync/_commit，其他 Sink 默认退化为 flush）。
    // 后台消费模式下 sync 由后端消费线程执行，避免与 Sink 写出并发竞争。
    void sync_sinks()
    {
        flush_async();

        std::uint64_t ticket = 0;
        bool issued = false;
        {
            std::unique_lock lk(lifecycle_mutex);
            while (lifecycle_state_ == LifecycleState::Stopping)
            {
                lifecycle_cv.wait(lk,
                                  [this] { return lifecycle_state_ != LifecycleState::Stopping; });
            }
            if (lifecycle_state_ == LifecycleState::RunningBackground)
            {
                ticket = sink_sync_request.fetch_add(1, std::memory_order_acq_rel) + 1;
                issued = true;
            }
        }
        if (!issued)
        {
            std::scoped_lock lk(consumer_mutex);
            auto snapshot = error_handler.load(std::memory_order_acquire);
            sync_all_sinks(sink_tuple, deref_handler(snapshot));
            return;
        }

        notify();
        auto seen = sink_sync_done.load(std::memory_order_acquire);
        while (!ticket_reached(seen, ticket))
        {
            sink_sync_done.wait(seen, std::memory_order_acquire);
            seen = sink_sync_done.load(std::memory_order_acquire);
        }
    }

    // 设置自动刷新阈值：消费到 >= threshold 的消息后立即 flush Sink。
    void set_flush_on(std::optional<LogLevel> threshold) noexcept
    { flush_on.store(threshold, std::memory_order_relaxed); }

    // 设置按条数刷新：每消费满 count 条 flush 一次。0 表示关闭。
    void set_flush_every(std::size_t count) noexcept
    { flush_every.store(count, std::memory_order_relaxed); }

    // 仅刷新 Sink（不消费队列）。手动驱动模式下排空后调用。
    void flush_sinks_now()
    {
        std::scoped_lock lk(consumer_mutex);
        // 持有快照，保证引用的对象在调用期间存活
        auto snapshot = error_handler.load(std::memory_order_acquire);
        flush_all_sinks(sink_tuple, deref_handler(snapshot));
    }

    // 获取 sink_tuple 引用（供 trampoline 等使用）
    SinksTuple& get_sinks() noexcept { return sink_tuple; }

    // Universal Public Bridge：配置阶段发布到 Core 的不可变计划标志；
    // 旧 API 模板不读取，返回静态默认值且无额外成员。
    [[nodiscard]] const RuntimeDispatchFlags& runtime_dispatch_flags() const noexcept
    {
        if constexpr (kUniversalRuntimeBridge) { return runtime_flags_storage_; }
        else
        {
            static constexpr RuntimeDispatchFlags defaults {};
            return defaults;
        }
    }

    // 设置错误处理回调（线程安全：后台消费端可能正在读取）
    void set_error_handler(ErrorHandler handler)
    {
        error_handler.store(std::make_shared<const ErrorHandler>(std::move(handler)),
                            std::memory_order_release);
    }

    // 安装信号处理器：崩溃时自动 flush 异步日志
    // 设计来自 Quill (alarm 超时保底) + Reckless (SA_RESETHAND/sigfillset)
    // 注意：同一进程内只需对同一个 Core 调用一次
    void install_signal_handler() { install_signal_handler(SignalHandler::Config {}); }

    void install_signal_handler(SignalHandler::Config config)
    {
        // 捕获 this 指针用于静态回调
        static AsyncLoggerCore* signal_handler_core = this;
        SignalHandler::install(
            []()
            {
                if (signal_handler_core) { signal_handler_core->flush_all(); }
            },
            config);
    }

    // 空 handler 的稳定引用：避免每条消息构造临时 std::function
    static const ErrorHandler& empty_error_handler() noexcept
    {
        static const ErrorHandler instance {};
        return instance;
    }

    // 读取当前错误处理器（不拷贝）。调用方必须持有 handler_snapshot 保证其存活。
    [[nodiscard]] static const ErrorHandler& deref_handler(
        const std::shared_ptr<const ErrorHandler>& snapshot) noexcept
    { return snapshot ? *snapshot : empty_error_handler(); }


    // 报告错误（内部使用）
    void report_error(std::string_view msg) noexcept
    {
        // 读取快照：即使并发调用 set_error_handler，也只会看到完整构造的 function。
        auto handler = error_handler.load(std::memory_order_acquire);
        if (handler && *handler) { (*handler)(msg); }
        else
        {
            default_error_handler(msg);
        }
    }

private:
    struct ThreadLocalEntry
    {
        std::uint64_t core_id;
        ThreadContext* ctx;
    };

#if INK_LOG_ENABLE_TLS_MRU_FASTPATH
    // MRU 快速槽与 entries 属于同一生产者线程的 TLS 状态；快速槽只保存
    // (core_id, ctx) 快照，不拥有 ThreadContext，不增加堆分配/锁/shared_ptr。
    // 命中条件严格同时检查单调 core_id 与 ctx 非空，Core 销毁后旧 core_id 不会
    // 匹配新 Core，因此不会返回旧 Core 的悬空 ThreadContext。
    struct ThreadLocalCache
    {
        std::uint64_t last_core_id = 0;
        ThreadContext* last_ctx = nullptr;
        std::vector<ThreadLocalEntry> entries;
    };

    static ThreadLocalCache& get_tl_cache()
    {
        static thread_local ThreadLocalCache cache;
        return cache;
    }
#else
    static std::vector<ThreadLocalEntry>& get_tl_cache()
    {
        static thread_local std::vector<ThreadLocalEntry> cache;
        return cache;
    }
#endif

    // 版本号快照：稳态下必须完全无锁，只在有新线程注册/注销时才加锁重建。
    //
    // 正确性要点：local_ver 记录的是「持锁后重读」的版本号。若在加锁前读版本，
    // 另一线程可能在读与加锁之间注册，导致 local_ver 记成旧值，此后永远认为
    // 快照最新，新线程队列永远不会被消费。
    const std::vector<ThreadContext*>& get_snapshot()
    {
        // 快速路径：无锁。稳态下每轮消费只走这里。
        auto ver = contexts_version.load(std::memory_order_acquire);
        if (ver == local_ver && !local_cache.empty()) { return local_cache; }

        std::scoped_lock lk(contexts_mutex);
        // 锁内重读：覆盖「读版本之后、拿到锁之前」发生的注册
        ver = contexts_version.load(std::memory_order_relaxed);
        std::erase_if(contexts, [](const auto& ctx) { return !ctx->active.load(); });
        local_cache.clear();
        local_cache.reserve(contexts.size());
        for (const auto& ctx : contexts) { local_cache.push_back(ctx.get()); }
        local_ver = ver;
        return local_cache;
    }

    // 消费者主循环：轮询所有线程的 SPSC 队列，反序列化并格式化输出
    // 流程: get_snapshot() 获取活跃线程列表 → 遍历各线程的 read_span →
    //       读取 DispatchFunction 指针调用 trampoline → write_all_sinks_runtime 输出 →
    //       consume 提交读取 → 每轮结束 commit_read 刷新未提交读取
    void consume_loop()
    {
#ifdef INK_LOG_ASYNC_TEST_HOOKS
        // 测试钩子：后台线程入口触发一次，用于验证惰性物化与后端线程数量，
        // 不依赖进程级 /proc/self/task 统计（避免混入 TSan 内部线程）。
        ink_log_test_hook::invoke(ink_log_test_hook::on_backend_thread_start);
#endif
        while (running.load(std::memory_order_relaxed) || has_pending_data())
        {
            const bool any_data = poll_once();
            service_pending_sink_sync();

            if (!any_data)
            {
#ifdef INK_LOG_ASYNC_TEST_HOOKS
                ink_log_test_hook::invoke(ink_log_test_hook::after_idle_poll);
#endif
                // 有未结算的 flush 请求时不能无限期阻塞：flush 的语义是
                // “排空已提交消息”，生产者可能仍在并发提交。
                // 这里不能用 wake_counter.wait：它只在新数据到达时递增，
                // flush 请求未必伴随新数据，纯 wait 会永久阻塞。
                // 用短睡眠轮询替代 yield 忙等：既让出 CPU，又能及时重试。
                if (ticket_before(flush_done.load(std::memory_order_acquire),
                                  flush_request.load(std::memory_order_acquire)))
                {
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                    continue;
                }

                // C++20 atomic wait/notify
#ifdef INK_LOG_ASYNC_TEST_HOOKS
                ink_log_test_hook::invoke(ink_log_test_hook::before_idle_wake_load);
#endif
                // 先取得唤醒计数快照，再做睡眠前的最终检查。通知若发生在快照之前，
                // 其 release 增量与这里的 acquire 加载同步，最终检查能看到新数据或票据；
                // 若发生在快照之后，wait 会因计数不同于快照而立即返回或收到 notify。
                const auto expected = wake_counter.load(std::memory_order_acquire);
                if (running.load(std::memory_order_acquire) &&
                    !ticket_before(flush_done.load(std::memory_order_acquire),
                                   flush_request.load(std::memory_order_acquire)) &&
                    !ticket_before(sink_sync_done.load(std::memory_order_acquire),
                                   sink_sync_request.load(std::memory_order_acquire)) &&
                    !has_pending_data())
                {
                    wake_counter.wait(expected, std::memory_order_acquire);
                }
            }
        }
    }

    void service_pending_sink_sync() noexcept
    {
        const auto requested = sink_sync_request.load(std::memory_order_acquire);
        if (!ticket_before(sink_sync_done.load(std::memory_order_acquire), requested)) { return; }
        auto snapshot = error_handler.load(std::memory_order_acquire);
        sync_all_sinks(sink_tuple, deref_handler(snapshot));
        sink_sync_done.store(requested, std::memory_order_release);
        sink_sync_done.notify_all();
    }

    [[nodiscard]] bool should_collect_shared_time() const noexcept
    { return needs_shared_time_.load(std::memory_order_acquire); }

    std::chrono::system_clock::time_point collect_shared_time_point() noexcept
    {
#ifdef INK_LOG_ASYNC_TEST_HOOKS
        ink_log_test_hook::invoke(ink_log_test_hook::on_shared_time_collect);
#endif
        return std::chrono::system_clock::now();
    }

    // 手动驱动：消费当前所有可见消息并返回是否消费到数据。
    // 供 poll() 使用，与后台线程共用同一份消费逻辑。
    bool poll_once()
    {
        FormattedMsg msg;
        [[maybe_unused]] RecordMetadataView record_metadata {};
        [[maybe_unused]] LogRecordView record_view {};

        bool any_data = false;
        bool need_flush = false;
        std::size_t consumed = 0;
        const auto flush_threshold = flush_on.load(std::memory_order_relaxed);
        const auto flush_period = flush_every.load(std::memory_order_relaxed);

        // 仅当 Pattern 需要 time 字段（或未知自定义 Field 保守需要）时，
        // 每轮取一次共享时间戳；MinimalPattern 等无时间需求路径完全跳过 now()。
        std::chrono::system_clock::time_point batch_time {};
        const std::chrono::system_clock::time_point* shared_time = nullptr;
        if (should_collect_shared_time())
        {
            batch_time = collect_shared_time_point();
            shared_time = &batch_time;
        }

        // 每轮只取一次错误处理器快照：避免每条消息构造 std::function 副本。
        const auto handler_snapshot = error_handler.load(std::memory_order_acquire);
        const auto& handler = deref_handler(handler_snapshot);
        const auto& contexts = get_snapshot();

        for (auto* ctx : contexts)
        {
            if (!ctx->active.load(std::memory_order_acquire)) { continue; }
            auto span = ctx->ring_buf.read_span();
            if (span.empty())
            {
                report_dropped(ctx);
                continue;
            }
            any_data = true;

            // 所有成功队列都拥有真实双镜像；span 可跨越 buffer_end（第二段
            // 虚拟映射）。每帧结束后由 ring 归一化回第一段视图，保证非平凡
            // 闭包在同一虚拟地址构造/析构，且只析构一次。
            constexpr std::size_t dispatch_fn_size = sizeof(DispatchFunction<SinksType>);
            std::size_t remaining = span.size();
            std::byte* pos = span.data();
            while (remaining > 0)
            {
                if (remaining < dispatch_fn_size)
                {
                    // 防御性检查：损坏帧/空尾部不计入日志；正常镜像协议不存在填充。
                    remaining = 0;
                    break;
                }
                DispatchFunction<SinksType> fptr;
                std::memcpy(&fptr, pos, dispatch_fn_size);
                if (fptr == nullptr)
                {
                    // 防御性检查：正常协议不再发布空分发指针/跳尾标记。
                    remaining = 0;
                    break;
                }
                try
                {
                    std::byte* next = nullptr;
                    if constexpr (kUsesRecordMetadata)
                    {
                        record_metadata = RecordMetadataView {};
                        next = fptr(msg, pos, *this, shared_time, &record_metadata, &record_view);
                    }
                    else
                    {
                        next = fptr(msg, pos, *this, shared_time, nullptr, &record_view);
                    }
                    RenderedLine rendered_line {};
                    if constexpr (kNeedsRenderedLine)
                    {
                        if constexpr (kUniversalRuntimeBridge)
                        {
                            if (runtime_flags_storage_.needs_rendered_line)
                            {
                                rendered_line = make_rendered_line(msg);
                            }
                        }
                        else
                        {
                            rendered_line = make_rendered_line(msg);
                        }
                    }
                    dispatch_all_sinks_async(sink_tuple,
                                             msg,
                                             rendered_line,
                                             record_view,
                                             record_metadata,
                                             handler,
                                             [this](std::string_view text) { report_error(text); });
                    ++consumed;
                    if (flush_threshold.has_value() && msg.level >= *flush_threshold)
                    {
                        need_flush = true;
                    }
                    const auto advance = static_cast<std::size_t>(next - pos);
                    if (advance == 0 || advance > remaining)
                    {
                        remaining = 0;
                        break;
                    }
                    remaining -= advance;
                    pos = ctx->ring_buf.normalize_position(next);
                }
                catch (const std::exception& e)
                {
                    report_error(e.what());
                    // 跳过此帧：读取 frame_size 继续消费
                    const auto frame_size = load_scalar<std::uint32_t>(pos + dispatch_fn_size);
                    if (frame_size == 0 || frame_size > remaining)
                    {
                        remaining = 0;
                        break;
                    }
                    remaining -= frame_size;
                    pos = ctx->ring_buf.normalize_position(pos + frame_size);
                    continue;
                }
                catch (...)
                {
                    report_error("AsyncLoggerCore: unknown exception during dispatch");
                    const auto frame_size = load_scalar<std::uint32_t>(pos + dispatch_fn_size);
                    if (frame_size == 0 || frame_size > remaining)
                    {
                        remaining = 0;
                        break;
                    }
                    remaining -= frame_size;
                    pos = ctx->ring_buf.normalize_position(pos + frame_size);
                    continue;
                }
            }

            ctx->ring_buf.consume(span.size() - remaining);
            report_dropped(ctx);
        }

        // 每轮循环结束强制提交所有已读数据
        // 确保生产者能及时看到空间释放，避免缓冲区假满
        for (auto* ctx : contexts) { ctx->ring_buf.commit_read(); }

        // 本轮处理开始前观察票据，刷新期间新到的票据留待后续轮次。
        const auto pending_flush = flush_request.load(std::memory_order_acquire);
        const auto completed_flush = flush_done.load(std::memory_order_acquire);

        // 本轮出现过达到阈值的消息，或累计条数到达周期：
        // 批量 flush 一次，避免每条都刷盘。
        if (flush_period != 0 && consumed != 0)
        {
            written_since_flush += consumed;
            if (written_since_flush >= flush_period)
            {
                written_since_flush = 0;
                need_flush = true;
            }
        }
        if (need_flush) { flush_all_sinks(sink_tuple, handler); }

        // 已排空到本轮观察到的票据对应的全局写位置边界即可结算，
        // 不要求队列完全空闲；持续并发写入不会使 flush 饥饿。
        if (ticket_before(completed_flush, pending_flush) && all_flush_targets_reached())
        {
            if (!need_flush) { flush_all_sinks(sink_tuple, handler); }
            flush_done.store(pending_flush, std::memory_order_release);
            flush_done.notify_all();
        }

        return any_data;
    }

    // 票据使用单调 64 位序号；半区间有符号差保证 64 位回绕仍可正确比较先后。
    static constexpr bool ticket_before(std::uint64_t lhs, std::uint64_t rhs) noexcept
    { return static_cast<std::int64_t>(lhs - rhs) < 0; }

    static constexpr bool ticket_reached(std::uint64_t done, std::uint64_t ticket) noexcept
    { return !ticket_before(done, ticket); }

    void capture_flush_targets()
    {
        std::scoped_lock lk(contexts_mutex);
        for (auto& owned_ctx : contexts)
        {
            if (!owned_ctx->active.load(std::memory_order_acquire)) { continue; }
            const auto target = owned_ctx->ring_buf.write_position_snapshot();
            auto& slot = owned_ctx->flush_target;
            auto previous = slot.load(std::memory_order_relaxed);
            while (target > previous && !slot.compare_exchange_weak(previous,
                                                                    target,
                                                                    std::memory_order_release,
                                                                    std::memory_order_relaxed))
            {}
        }
    }

    bool all_flush_targets_reached()
    {
        const auto& contexts = get_snapshot();
        for (auto* ctx : contexts)
        {
            if (!ctx->active.load(std::memory_order_acquire)) { continue; }
            if (ctx->ring_buf.read_position_snapshot() <
                ctx->flush_target.load(std::memory_order_acquire))
            {
                return false;
            }
        }
        return true;
    }

    void settle_flush_done_to(std::uint64_t desired) noexcept
    {
        auto seen = flush_done.load(std::memory_order_acquire);
        while (ticket_before(seen, desired))
        {
            if (flush_done.compare_exchange_weak(seen,
                                                 desired,
                                                 std::memory_order_release,
                                                 std::memory_order_acquire))
            {
                break;
            }
        }
        flush_done.notify_all();
    }

    void report_dropped(ThreadContext* ctx)
    {
        const std::size_t dropped = ctx->read_dropped();
        if (dropped > 0)
        {
            report_error(std::format("{} messages dropped due to buffer overflow", dropped));
        }
    }

    bool has_pending_data()
    {
        const auto& contexts = get_snapshot();
        for (auto* ctx : contexts)
        {
            if (ctx->active.load(std::memory_order_acquire) && !ctx->ring_buf.read_span().empty())
            {
                return true;
            }
        }
        return false;
    }

    struct FlushTarget
    {
        ThreadContext* ctx;
        std::size_t position;
    };

    std::vector<FlushTarget> capture_context_targets()
    {
        std::vector<FlushTarget> targets;
        std::scoped_lock lk(contexts_mutex);
        targets.reserve(contexts.size());
        for (auto& owned_ctx : contexts)
        {
            if (!owned_ctx->active.load(std::memory_order_acquire)) { continue; }
            targets.push_back({owned_ctx.get(), owned_ctx->ring_buf.write_position_snapshot()});
        }
        return targets;
    }

    void flush_all()
    {
        std::scoped_lock lk(consumer_mutex);
        flush_all_locked();
    }

    void flush_all_locked()
    {
        auto targets = capture_context_targets();
        FormattedMsg msg;
        [[maybe_unused]] RecordMetadataView record_metadata {};
        [[maybe_unused]] LogRecordView record_view {};
        std::chrono::system_clock::time_point batch_time {};
        const std::chrono::system_clock::time_point* shared_time = nullptr;
        if (should_collect_shared_time())
        {
            batch_time = collect_shared_time_point();
            shared_time = &batch_time;
        }
        const auto handler_snapshot = error_handler.load(std::memory_order_acquire);
        const auto& handler = deref_handler(handler_snapshot);
        constexpr std::size_t dispatch_fn_size = sizeof(DispatchFunction<SinksType>);

        while (true)
        {
            bool all_reached = true;
            for (auto& target : targets)
            {
                auto* ctx = target.ctx;
                if (ctx->ring_buf.read_position_snapshot() >= target.position) { continue; }
                all_reached = false;

                auto span = ctx->ring_buf.read_span();
                if (!span.empty())
                {
                    std::size_t remaining = span.size();
                    std::byte* pos = span.data();
                    while (remaining > 0)
                    {
                        if (remaining < dispatch_fn_size)
                        {
                            remaining = 0;
                            break;
                        }
                        DispatchFunction<SinksType> fptr;
                        std::memcpy(&fptr, pos, dispatch_fn_size);
                        if (fptr == nullptr)
                        {
                            remaining = 0;
                            break;
                        }
                        try
                        {
                            std::byte* next = nullptr;
                            if constexpr (kUsesRecordMetadata)
                            {
                                record_metadata = RecordMetadataView {};
                                next = fptr(msg,
                                            pos,
                                            *this,
                                            shared_time,
                                            &record_metadata,
                                            &record_view);
                            }
                            else
                            {
                                next = fptr(msg, pos, *this, shared_time, nullptr, &record_view);
                            }
                            RenderedLine rendered_line {};
                            if constexpr (kNeedsRenderedLine)
                            {
                                if constexpr (kUniversalRuntimeBridge)
                                {
                                    if (runtime_flags_storage_.needs_rendered_line)
                                    {
                                        rendered_line = make_rendered_line(msg);
                                    }
                                }
                                else
                                {
                                    rendered_line = make_rendered_line(msg);
                                }
                            }
                            dispatch_all_sinks_async(sink_tuple,
                                                     msg,
                                                     rendered_line,
                                                     record_view,
                                                     record_metadata,
                                                     handler,
                                                     [this](std::string_view text)
                                                     { report_error(text); });
                            const auto advance = static_cast<std::size_t>(next - pos);
                            if (advance == 0 || advance > remaining)
                            {
                                remaining = 0;
                                break;
                            }
                            remaining -= advance;
                            pos = ctx->ring_buf.normalize_position(next);
                        }
                        catch (const std::exception& e)
                        {
                            report_error(e.what());
                            const auto frame_size =
                                load_scalar<std::uint32_t>(pos + dispatch_fn_size);
                            if (frame_size == 0 || frame_size > remaining)
                            {
                                remaining = 0;
                                break;
                            }
                            remaining -= frame_size;
                            pos = ctx->ring_buf.normalize_position(pos + frame_size);
                            continue;
                        }
                        catch (...)
                        {
                            report_error("AsyncLoggerCore: unknown exception during flush");
                            const auto frame_size =
                                load_scalar<std::uint32_t>(pos + dispatch_fn_size);
                            if (frame_size == 0 || frame_size > remaining)
                            {
                                remaining = 0;
                                break;
                            }
                            remaining -= frame_size;
                            pos = ctx->ring_buf.normalize_position(pos + frame_size);
                            continue;
                        }
                    }
                    ctx->ring_buf.consume(span.size() - remaining);
                }
                ctx->ring_buf.commit_read();
            }
            if (all_reached) { break; }
        }

        for (auto& target : targets) { report_dropped(target.ctx); }
        flush_all_sinks(sink_tuple, handler);
    }

    static std::uint64_t next_core_id() noexcept
    {
        static std::atomic<std::uint64_t> next {1};
        return next.fetch_add(1, std::memory_order_relaxed);
    }

    SinksTuple sink_tuple;
    std::uint64_t core_id_;
    // 原子替换，读写双方都不会看到半构造的 std::function
    AtomicSharedPtr<const ErrorHandler> error_handler;
    std::thread backend_thread;
    std::atomic<bool> running {false};
    std::atomic<bool> manual_pump_ {false};
    std::atomic<bool> needs_shared_time_ {true};

    LifecycleState lifecycle_state_ = LifecycleState::Created;
    std::mutex lifecycle_mutex;
    std::condition_variable lifecycle_cv;
    std::mutex consumer_mutex;

    std::vector<std::unique_ptr<ThreadContext>> contexts;
    std::mutex contexts_mutex;
    std::atomic<std::size_t> contexts_version {0};

    std::size_t local_ver = 0;
    std::vector<ThreadContext*> local_cache;

    // 仅 Universal Public Bridge 实例化保存；旧模板 API 为空类型无额外开销。
    [[no_unique_address]] RuntimeFlagsStorage runtime_flags_storage_ {};

    // 唤醒计数器：单调递增，生产者 release 递增 + notify_one，消费者 acquire 等待
    // 替代 condition_variable + mutex，更轻量（来自 Quill/Chronicle）
    alignas(64) std::atomic<std::uint32_t> wake_counter {0};

    // 阻塞 flush 的请求/完成计数（见 flush_async）；64 位 + 半区间比较处理回绕
    std::atomic<std::uint64_t> flush_request {0};
    std::atomic<std::uint64_t> flush_done {0};

    // Step 07A sync 请求/完成计数（由后端消费线程执行 Sink::sync）
    std::atomic<std::uint64_t> sink_sync_request {0};
    std::atomic<std::uint64_t> sink_sync_done {0};

    // 自动刷新阈值：消费端按消息级别决定是否立即 flush Sink
    std::atomic<std::optional<LogLevel>> flush_on {std::nullopt};
    std::atomic<std::size_t> flush_every {0};
    // 仅后端线程访问
    std::size_t written_since_flush = 0;
};

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
// ==========================================
// trampoline：消费端格式化入口
//
// 环形缓冲区帧布局:
//   [DispatchFunction fptr         ] — 指向 trampoline 的函数指针，消费端据此分发到正确格式化逻辑
//   [uint32_t frame_size     ] — 整帧字节数（含自身），异常时可跳过当前帧继续消费
//   [padding                 ] — 对齐到 alignof(FormatterFunc) 的填充字节
//   [FormatterFunc lambda             ] — 捕获了格式化参数的闭包对象
//   [variable_length_data...] — const char*/string_view 的字符串内容
//
//   const char*/char*/string_view/std::string 内容写入变长区，lambda 仅捕获占位符，
//   避免 std::string 左值捕获产生额外堆分配；其他类型按值捕获在闭包中。
// ==========================================

template <typename SinksType,
          typename PatternType,
          LogLevel Level,
          StringLiteral Name,
          typename FormatterFunc,
          bool WithEventTime = false,
          bool WithProducerThread = false>
std::byte* trampoline(FormattedMsg& msg,
                      std::byte* record,
                      AsyncLoggerCore<SinksType>& core,
                      const std::chrono::system_clock::time_point* shared_time,
                      RecordMetadataView* metadata,
                      LogRecordView* record_view) noexcept
{
    constexpr std::size_t dispatch_fn_size = sizeof(DispatchFunction<SinksType>);
    constexpr std::size_t frame_size_offset = dispatch_fn_size; // 紧跟 DispatchFunction
    constexpr bool has_metadata = WithEventTime || WithProducerThread;

    // 读取帧大小
    const auto frame_size = load_scalar<std::uint32_t>(record + frame_size_offset);

    // lambda 位置（对齐到 alignof(FormatterFunc)，与 AsyncLogger::post 一致）；
    // 启用元数据时在 header 与 lambda 之间插入可选元数据块。
    constexpr std::size_t base_header_size = dispatch_fn_size + sizeof(std::uint32_t);
    constexpr std::size_t metadata_offset = align_up(base_header_size, alignof(std::uint64_t));
    using Layout = FrameMetadataLayout<WithEventTime, WithProducerThread>;
    constexpr std::size_t formatter_offset =
        has_metadata ? align_up(metadata_offset + Layout::size, alignof(FormatterFunc))
                     : align_up(base_header_size, alignof(FormatterFunc));
    auto* formatter_position = record + formatter_offset;
    auto& func = *std::launder(reinterpret_cast<FormatterFunc*>(formatter_position));
    constexpr bool kFillsRecordView = sink_list_uses_raw_record_v<SinksType>;

    if constexpr (kFillsRecordView)
    {
        if (record_view != nullptr)
        {
            *record_view = LogRecordView {};
            record_view->level = Level;
            record_view->logger_name = Name.view();
            record_view->valid = false;
        }
    }

    if (metadata != nullptr)
    {
        metadata->has_event_time = false;
        metadata->producer_thread_id = 0;
        metadata->producer_thread_name = {};
        if constexpr (WithEventTime)
        {
            std::chrono::system_clock::time_point tp {};
            std::memcpy(&tp, record + metadata_offset, sizeof(tp));
            metadata->event_time = tp;
            metadata->has_event_time = true;
        }
        if constexpr (WithProducerThread)
        {
            std::uint64_t id = 0;
            std::memcpy(&id,
                        record + metadata_offset + Layout::producer_thread_id_offset,
                        sizeof(id));
            metadata->producer_thread_id = id;
            const char* name_ptr =
                reinterpret_cast<const char*>(record + metadata_offset +
                                              Layout::producer_thread_name_offset);
            std::size_t len = 0;
            while (len < kRecordProducerThreadNameCapacity && name_ptr[len] != '\0') { ++len; }
            metadata->producer_thread_name = {name_ptr, len};
        }
    }

    if constexpr (kFillsRecordView)
    {
        if (record_view != nullptr && metadata != nullptr)
        {
            record_view->event_time = metadata->has_event_time ? &metadata->event_time : nullptr;
            record_view->producer_thread_id = metadata->producer_thread_id;
            record_view->producer_thread_name = metadata->producer_thread_name;
        }
    }

    SourceLocData source_out {std::string_view {}};
    // 无论格式化是否抛异常，闭包都必须析构（避免捕获的字符串等资源泄漏）。
    struct ClosureGuard
    {
        FormatterFunc* target;
        ~ClosureGuard()
        {
            if (target != nullptr) { std::destroy_at(target); }
        }
    } guard {&func};

    // 格式化错误（例如运行时格式串非法）不能传播：本函数是 noexcept，
    // 异常越过这里会直接 std::terminate。这里捕获后交给 Core 的错误回调，
    // 返回下一帧继续消费。
    try
    {
        msg.level = Level;
        msg.header_len = 0;
        char* out = msg.buf;
        auto end = func(out,
                        formatter_position + sizeof(FormatterFunc),
                        Name.view(),
                        PatternType {},
                        msg.header_len,
                        shared_time,
                        source_out,
                        core.runtime_dispatch_flags());
        msg.total_len = static_cast<int>(end - msg.buf);
        if (msg.total_len < static_cast<int>(FormattedMsg::BUFFER_SIZE) - 1)
        {
            msg.buf[msg.total_len] = '\n';
            msg.total_len++;
        }
        if constexpr (kFillsRecordView)
        {
            if (record_view != nullptr)
            {
                record_view->source = source_out;
                if (msg.total_len > 0 && msg.header_len >= 0 && msg.header_len <= msg.total_len)
                {
                    auto body = msg.body_view();
                    if (!body.empty() && body.back() == '\n') { body.remove_suffix(1); }
                    record_view->message = body;
                }
                record_view->valid = true;
            }
        }
    }
    catch (const std::exception& e)
    {
        core.report_error(e.what());
        msg.total_len = 0;
        if constexpr (kFillsRecordView)
        {
            if (record_view != nullptr)
            {
                record_view->source = source_out;
                record_view->message = {};
                record_view->valid = false;
            }
        }
    }
    catch (...)
    {
        core.report_error("AsyncLoggerCore: unknown exception during formatting");
        msg.total_len = 0;
        if constexpr (kFillsRecordView)
        {
            if (record_view != nullptr)
            {
                record_view->source = source_out;
                record_view->message = {};
                record_view->valid = false;
            }
        }
    }

    return record + frame_size;
}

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

#include <atomic>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
// ==========================================
// SyncLogger：同步日志器
// SinksType = SinkList<S1, S2, ...>，编译期确定 Sink 类型
// ==========================================

template <typename PatternType,
          typename SinksType = DefaultSinks,
          ThreadSafe ThreadSafety = ThreadSafe::True,
          StringLiteral Name = "default">
class SyncLogger : public Logger
{
    using SinksTuple = SinkTuple_t<SinksType>;
    using mutex_t =
        std::conditional_t<ThreadSafety == ThreadSafe::True, std::mutex, std::monostate>;
    [[no_unique_address]] mutex_t mutex;
    static constexpr bool kUniversalRuntimeBridge = sink_list_runtime_plan_aware_v<SinksType>;
    struct NoRuntimeDispatchFlags
    {};
    using RuntimeFlagsStorage = std::conditional_t<kUniversalRuntimeBridge,
                                                   RuntimeDispatchFlags,
                                                   NoRuntimeDispatchFlags>;

public:
    static constexpr bool is_async_engine = false;
    static constexpr RecordRequirements kDispatchRequirements =
        SinkRequirementsForList<PatternType, SinksType>::value;
    static constexpr bool kNeedsEventTime = kDispatchRequirements.needs_producer_event_time;
    static constexpr bool kNeedsProducerThread = kDispatchRequirements.needs_producer_thread;

    // 默认构造：所有 Sink 默认初始化
    SyncLogger() = default;

    // 传入 Sink 值初始化 tuple
    template <typename... Args>
    requires (sizeof...(Args) > 0) && (sizeof...(Args) == std::tuple_size_v<SinksTuple>)
    explicit SyncLogger(Args&&... args) : sink_tuple(std::forward<Args>(args)...)
    {
        if constexpr (kUniversalRuntimeBridge)
        {
            runtime_flags_ =
                SinkListRuntimePlanAware<SinksType>::flags_from_sinks(sink_tuple);
        }
    }

    SyncLogger(const SyncLogger&) = delete;
    SyncLogger& operator=(const SyncLogger&) = delete;

    // 移动构造：mutex 不可移动，重新默认构造（锁语义不变）
    SyncLogger(SyncLogger&& other) noexcept
        : sink_tuple(std::move(other.sink_tuple)),
          runtime_flags_(other.runtime_flags_),
          error_handler(std::move(other.error_handler)),
          min_level(other.min_level.load(std::memory_order_relaxed)),
          flush_on(other.flush_on.load(std::memory_order_relaxed)),
          filters(std::move(other.filters))
    {}

    SyncLogger& operator=(SyncLogger&& other) noexcept
    {
        if (this != &other)
        {
            sink_tuple = std::move(other.sink_tuple);
            runtime_flags_ = other.runtime_flags_;
            error_handler = std::move(other.error_handler);
            min_level.store(other.min_level.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
            flush_on.store(other.flush_on.load(std::memory_order_relaxed),
                           std::memory_order_relaxed);
            filters = std::move(other.filters);
        }
        return *this;
    }

    /// 设置错误处理回调（Sink I/O 错误、格式化错误等）
    void set_error_handler(ErrorHandler handler) { error_handler = std::move(handler); }

    /// 设置最低日志级别（格式化前检查，原子操作）
    void set_level(LogLevel lvl) noexcept { min_level.store(lvl, std::memory_order_relaxed); }

    /// 设置自动刷新阈值：>= threshold 的日志写入后立即 flush。
    /// std::nullopt 表示关闭（默认只手动/定时 flush）。
    void set_flush_on(std::optional<LogLevel> threshold) noexcept
    { flush_on.store(threshold, std::memory_order_relaxed); }

    /// 设置按条数刷新：每写满 count 条 flush 一次。0 表示关闭。
    void set_flush_every(std::size_t count) noexcept
    { flush_every.store(count, std::memory_order_relaxed); }

    /// 设置过滤链（应在开始日志输出前配置；过滤谓词在格式化之前执行）
    void set_filters(std::vector<FilterFn> new_filters) { filters = std::move(new_filters); }

    /// 级别 + 过滤链检查（格式化前）；供统一宏 log_dispatch 在调用点格式化前调用
    template <LogLevel Level>
    bool should_log(std::string_view fmt, SourceLocData loc_data) const
    {
        if (static_cast<unsigned char>(Level) <
            static_cast<unsigned char>(min_level.load(std::memory_order_relaxed)))
        {
            return false;
        }
        for (const FilterFn& f : filters)
        {
            if (!f(RecordInfo {Level, loc_data, fmt})) { return false; }
        }
        return true;
    }

    /// 刷新所有 Sink 的底层缓冲
    void flush()
    {
        const ErrorHandler& handler = current_error_handler();
        if constexpr (ThreadSafety == ThreadSafe::True)
        {
            std::scoped_lock lk {mutex};
            flush_all_sinks(sink_tuple, handler);
        }
        else
        {
            flush_all_sinks(sink_tuple, handler);
        }
    }

    /// Step 07A：在互斥区内执行 Sink::sync()（文件 Sink 为 flush + fsync）。
    void sync()
    {
        const ErrorHandler& handler = current_error_handler();
        if constexpr (ThreadSafety == ThreadSafe::True)
        {
            std::scoped_lock lk {mutex};
            sync_all_sinks(sink_tuple, handler);
        }
        else
        {
            sync_all_sinks(sink_tuple, handler);
        }
    }

    /// Step 07A：同步引擎没有后台线程；幂等停止等价于刷新已有用户态缓冲。
    void stop() noexcept
    {
        try
        {
            flush();
        }
        catch (...)
        {}
    }

    // ==========================================
    // 无宏接口：前台格式化（同步日志本身就是阻塞的）
    // source_location 直接传递给 FormatContext，逐段格式化，零 heap allocation
    // ==========================================

    // 带格式化参数
    template <LogLevel Level, typename... Args>
    void log_impl(std::source_location loc, std::string_view fmt, Args&&... args)
    {
        if (!should_log<Level>(fmt, SourceLocData(loc))) { return; }
        impl<Level>(SourceLocData(loc), std::vformat(fmt, std::make_format_args(args...)));
    }

    // 纯文本（无格式化参数）
    template <LogLevel Level>
    void log_impl(std::source_location loc, std::string_view msg)
    {
        if (!should_log<Level>(msg, SourceLocData(loc))) { return; }
        // 同步引擎在返回前即把 msg 复制进 FormattedMsg；直接传视图可避免
        // 为超过 SSO 的纯文本构造临时 std::string。
        impl_view<Level>(SourceLocData(loc), msg);
    }

    // ==========================================
    // 宏接口入口：接受编译期 LocText<N> 的预格式化串和已格式化消息
    // 级别/过滤检查由统一宏 log_dispatch 在调用点格式化之前完成（impl 不再重复执行过滤，
    // 保证谓词每条日志恰好执行一次）
    //
    // impl_view 接收非拥有消息视图：调用路径必须保证视图在 impl_view 返回前有效。
    // 同步路径在锁内完成 Pattern 渲染并复制进栈上 FormattedMsg，随后才写 Sink，
    // 不保存该视图；因此调用方的临时格式化缓冲/字符串在调用期间保持有效即可。
    // ==========================================
    template <LogLevel Level>
    void impl_view(SourceLocData loc_data, std::string_view msg)
    {
        FormattedMsg fmt_msg;
        fmt_msg.level = Level;
        fmt_msg.header_len = 0;

        const ErrorHandler& handler = current_error_handler();
        const auto flush_threshold = flush_on.load(std::memory_order_relaxed);
        const auto flush_period = flush_every.load(std::memory_order_relaxed);
        const bool level_flush = flush_threshold.has_value() && Level >= *flush_threshold;

        // 格式化与写入必须在同一临界区，否则多线程下 FormattedMsg 会交错。
        // 单线程模式用 monostate 让编译器完全消除锁。
        constexpr bool kCompileRawOnlyPatternSkip =
            ink_log_detail::raw_pattern_legacy_skip_available_v<PatternType, Level> &&
            !SinkListRequirementsTrait<SinksType>::value.needs_rendered_text &&
            sink_list_uses_raw_record_v<SinksType>;
        constexpr bool kRuntimeRawOnlySkipCandidate =
            SinkListRuntimePlanAware<SinksType>::value &&
            ink_log_detail::raw_pattern_legacy_skip_available_v<PatternType, Level> &&
            sink_list_uses_raw_record_v<SinksType>;

        auto emit = [&]()
        {
            RenderedLine rendered_line {};
            LogRecordView record_view {};
            std::chrono::system_clock::time_point sync_event_time {};

            auto fill_raw_record_view = [&](std::string_view message, bool valid)
            {
                record_view.level = Level;
                record_view.source = loc_data;
                record_view.logger_name = Name.view();
                record_view.message = message;
                if constexpr (kNeedsEventTime)
                {
                    sync_event_time = std::chrono::system_clock::now();
                    record_view.event_time = &sync_event_time;
                }
                if constexpr (kNeedsProducerThread)
                {
                    record_view.producer_thread_name = ink_log::thread_name();
                    record_view.producer_thread_id = thread_numeric_id();
                }
                record_view.valid = valid;
            };

            auto write_legacy_raw_skip = [&]()
            {
                // Step 08B-1：legacy-safe raw-only 跳过 format_pattern，直接按
                // 当前 Message 截断/尾部换行规则写入栈上 FormattedMsg 缓冲。
                const auto body = ink_log_detail::legacy_raw_message_from_view(
                    fmt_msg.buf,
                    FormattedMsg::BUFFER_SIZE,
                    msg,
                    ink_log_detail::raw_pattern_header_len<PatternType>(Level));
                fmt_msg.total_len = static_cast<int>(body.size);
                fill_raw_record_view(std::string_view {fmt_msg.buf, body.size}, true);
                dispatch_all_sinks_sync<Level>(sink_tuple,
                                               fmt_msg,
                                               rendered_line,
                                               record_view,
                                               nullptr,
                                               handler);
            };

            auto write_full_pattern = [&]()
            {
                FormatContext ctx {fmt_msg.buf,
                                   fmt_msg.buf + FormattedMsg::BUFFER_SIZE - 1,
                                   Level,
                                   level_name(Level),
                                   msg,
                                   loc_data,
                                   Name.view(),
                                   fmt_msg.header_len};
                char* end = format_pattern(fmt_msg.buf, ctx, PatternType {});
                fmt_msg.total_len = static_cast<int>(end - fmt_msg.buf);
                if (fmt_msg.total_len < static_cast<int>(FormattedMsg::BUFFER_SIZE) - 1)
                {
                    fmt_msg.buf[fmt_msg.total_len] = '\n';
                    fmt_msg.total_len++;
                }
                if constexpr (sink_list_uses_rendered_line_v<SinksType>)
                {
                    if constexpr (kUniversalRuntimeBridge)
                    {
                        if (runtime_flags_.needs_rendered_line)
                        {
                            rendered_line = make_rendered_line(fmt_msg);
                        }
                    }
                    else
                    {
                        rendered_line = make_rendered_line(fmt_msg);
                    }
                }
                if constexpr (sink_list_uses_raw_record_v<SinksType>)
                {
                    if constexpr (kUniversalRuntimeBridge)
                    {
                        if (runtime_flags_.needs_raw_record)
                        {
                            fill_raw_record_view(rendered_body_without_trailing_newline(fmt_msg),
                                                 fmt_msg.total_len != 0);
                        }
                    }
                    else
                    {
                        fill_raw_record_view(rendered_body_without_trailing_newline(fmt_msg),
                                             fmt_msg.total_len != 0);
                    }
                }
                dispatch_all_sinks_sync<Level>(sink_tuple,
                                               fmt_msg,
                                               rendered_line,
                                               record_view,
                                               nullptr,
                                               handler);
            };

            if constexpr (kCompileRawOnlyPatternSkip) { write_legacy_raw_skip(); }
            else if constexpr (kRuntimeRawOnlySkipCandidate)
            {
                if (runtime_flags_.allow_legacy_raw_only_skip) { write_legacy_raw_skip(); }
                else { write_full_pattern(); }
            }
            else
            {
                write_full_pattern();
            }

            const bool count_flush = flush_period != 0 && ++written_since_flush >= flush_period;
            if (count_flush) { written_since_flush = 0; }
            if (level_flush || count_flush) { flush_all_sinks(sink_tuple, handler); }
        };

        if constexpr (ThreadSafety == ThreadSafe::True)
        {
            std::scoped_lock lk {mutex};
            emit();
        }
        else
        {
            emit();
        }
    }

    // 拥有型消息入口：保留原有签名，委托给 impl_view。
    template <LogLevel Level>
    void impl(SourceLocData loc_data, std::string msg)
    { impl_view<Level>(loc_data, msg); }

private:
    // 返回当前错误处理器的引用，不拷贝 std::function。
    // 未设置时返回静态的默认实例：default_error_handler 是函数，直接写
    // `auto handler = error_handler ? error_handler : default_error_handler;`
    // 会为每条日志构造一个 std::function 临时对象（捕获较大时还要堆分配），
    // 实测每条 6~15 ns。异步路径已用同样的写法（empty_error_handler），这里对齐。
    [[nodiscard]] const ErrorHandler& current_error_handler() const noexcept
    {
        if (error_handler) { return error_handler; }
        static const ErrorHandler default_handler {default_error_handler};
        return default_handler;
    }

    SinksTuple sink_tuple;
    [[no_unique_address]] RuntimeFlagsStorage runtime_flags_ {};
    ErrorHandler error_handler;
    std::atomic<LogLevel> min_level {LogLevel::info};
    std::atomic<std::optional<LogLevel>> flush_on {std::nullopt};
    std::atomic<std::size_t> flush_every {0};
    // 仅在被写线程访问：同步引擎本身就在锁内（或单线程）
    std::size_t written_since_flush = 0;
    std::vector<FilterFn> filters;
};

// Step 05B 异步后端格式化路径：
// 默认生产实现为 mode 2（有界连续输出迭代器写入栈上 1024B 缓冲；内置 Pattern
// 字段走该路径，自定义 Pattern Field 回退到完整格式化路径）。
// mode 0/1/3/4 仅用于 Step 05B 对照基准（bench/11_async_format.cpp），
// 通过显式定义 INK_LOG_ASYNC_FORMAT_MODE 选择，不属于公开 API。
#ifndef INK_LOG_ASYNC_FORMAT_MODE
    #define INK_LOG_ASYNC_FORMAT_MODE 2
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iterator>
#include <string_view>
#include <tuple>
#include <type_traits>

namespace ink_log_detail
{

// 仅当 Pattern 的所有字段都是库内置字段时，才可以把格式化正文视图截断到
// 1024B：内置字段中只有 Message 读取 FormatContext::msg，而 Message 只复制
// 不超过剩余缓冲（<=1023B）的前缀，因此 1024B 视图与完整正文输出逐字节一致。
// 任何自定义 Field 可能直接读取 ctx.msg（例如报告 msg.size()），此时回退到
// 完整格式化路径，保持自定义 Pattern 的可观察语义。
template <typename Field>
struct IsBuiltinMsgSafeField : std::false_type
{};
template <>
struct IsBuiltinMsgSafeField<LogLevelField> : std::true_type
{};
template <StringLiteral Text>
struct IsBuiltinMsgSafeField<Literal<Text>> : std::true_type
{};
template <>
struct IsBuiltinMsgSafeField<Time> : std::true_type
{};
template <StringLiteral Format>
struct IsBuiltinMsgSafeField<TimeFmt<Format>> : std::true_type
{};
template <>
struct IsBuiltinMsgSafeField<SourceLocation> : std::true_type
{};
template <>
struct IsBuiltinMsgSafeField<SourceLocationFull> : std::true_type
{};
template <>
struct IsBuiltinMsgSafeField<ThreadId> : std::true_type
{};
template <>
struct IsBuiltinMsgSafeField<ThreadName> : std::true_type
{};
template <>
struct IsBuiltinMsgSafeField<ProcessId> : std::true_type
{};
template <StringLiteral Name>
struct IsBuiltinMsgSafeField<LoggerName<Name>> : std::true_type
{};
template <>
struct IsBuiltinMsgSafeField<Message> : std::true_type
{};

template <typename PatternType>
struct BoundedPatternSafeInfo
{
    static constexpr bool value = false;
};
template <typename... Fields>
struct BoundedPatternSafeInfo<Pattern<Fields...>>
{
    static constexpr bool value = (IsBuiltinMsgSafeField<Fields>::value && ...);
};
template <typename PatternType>
inline constexpr bool bounded_pattern_safe_v = BoundedPatternSafeInfo<PatternType>::value;


// 有界连续输出迭代器：顺序写入前 capacity 个字符，其余只计数不越界。
// 用于单次 vformat_to，不改变 formatter 调用次数；调用方必须自行用
// min(total, capacity) 得到截断后的有效视图。
struct BoundedCharOutput
{
    using iterator_category = std::output_iterator_tag;
    using value_type = void;
    using difference_type = std::ptrdiff_t;
    using pointer = void;
    using reference = void;

    char* buffer = nullptr;
    std::size_t capacity = 0;
    std::size_t total = 0;

    BoundedCharOutput(char* buf, std::size_t cap) noexcept : buffer(buf), capacity(cap) {}

    BoundedCharOutput& operator*() noexcept { return *this; }
    BoundedCharOutput& operator++() noexcept { return *this; }
    BoundedCharOutput operator++(int) noexcept { return *this; }

    BoundedCharOutput& operator=(char c) noexcept
    {
        if (total < capacity) { buffer[total] = c; }
        ++total;
        return *this;
    }
};

// 单次格式化增长缓冲（实验模式 D）：
// - 初始容量 1024B，按 2 倍增长，最大 1 MiB；
// - 容量只增不减（线程局部复用），超过最大容量的字符只计数不存储；
// - 每次扩容统计 reallocations/bytes_copied；
// - 每个模板实例化在每线程有一份，线程退出时释放。
class GrowingTlsBuffer
{
public:
    static constexpr std::size_t initial_capacity = 1024;
    static constexpr std::size_t max_capacity = std::size_t {1} << 20;

    GrowingTlsBuffer() = default;
    GrowingTlsBuffer(const GrowingTlsBuffer&) = delete;
    GrowingTlsBuffer& operator=(const GrowingTlsBuffer&) = delete;

    ~GrowingTlsBuffer() { delete[] data; }

    void reset() noexcept
    {
        size = 0;
        total = 0;
    }

    [[nodiscard]] std::string_view view() const noexcept
    {
        return {data != nullptr ? data : "", size};
    }

    void append(char c)
    {
        if (size == capacity)
        {
            if (capacity >= max_capacity)
            {
                ++total;
                return;
            }
            grow();
        }
        data[size++] = c;
        ++total;
    }

    [[nodiscard]] std::size_t last_reallocations() const noexcept { return last_reallocs; }
    [[nodiscard]] std::size_t last_bytes_copied() const noexcept { return last_copied; }
    [[nodiscard]] std::size_t capacity_bytes() const noexcept { return capacity; }

private:
    void grow()
    {
        std::size_t next = capacity == 0 ? initial_capacity : capacity * 2;
        if (next > max_capacity) { next = max_capacity; }
        char* fresh = new char[next];
        if (size > 0) { std::memcpy(fresh, data, size); }
        last_copied = size;
        delete[] data;
        data = fresh;
        capacity = next;
        ++last_reallocs;
    }

    char* data = nullptr;
    std::size_t capacity = 0;
    std::size_t size = 0;
    std::size_t total = 0;
    std::size_t last_reallocs = 0;
    std::size_t last_copied = 0;
};

struct GrowingOutputIterator
{
    using iterator_category = std::output_iterator_tag;
    using value_type = void;
    using difference_type = std::ptrdiff_t;
    using pointer = void;
    using reference = void;

    GrowingTlsBuffer* target = nullptr;

    GrowingOutputIterator& operator*() noexcept { return *this; }
    GrowingOutputIterator& operator++() noexcept { return *this; }
    GrowingOutputIterator operator++(int) noexcept { return *this; }

    GrowingOutputIterator& operator=(char c)
    {
        target->append(c);
        return *this;
    }
};

// ==========================================
// 直接写入最终 Pattern 缓冲（实验模式 E，仅内置 Message 位于末尾且仅出现一次）
// ==========================================
template <typename PatternType>
struct DirectPatternInfo
{
    static constexpr bool value = false;
};

template <typename... Fields>
struct DirectPatternInfo<Pattern<Fields...>>
{
    static constexpr bool value =
        (sizeof...(Fields) > 0) &&
        ((std::is_same_v<Fields, Message> + ... + 0) == 1) &&
        std::is_same_v<std::tuple_element_t<sizeof...(Fields) - 1, std::tuple<Fields...>>,
                       Message>;
};

template <typename PatternType>
inline constexpr bool direct_pattern_compatible_v = DirectPatternInfo<PatternType>::value;

template <typename Field>
char* format_field_direct(char* pos,
                          FormatContext& ctx,
                          std::string_view fmt,
                          std::format_args args)
{
    if constexpr (std::is_same_v<Field, Message>)
    {
        ctx.header_len = static_cast<int>(pos - ctx.base);
        const auto space = ctx.buf_end - pos;
        const auto cap = static_cast<std::size_t>(space > 0 ? space : 0);
        BoundedCharOutput out {pos, cap};
        auto result = std::vformat_to(out, fmt, args);
        const auto total = static_cast<std::ptrdiff_t>(result.total);
        if (total <= space) { return pos + total; }

        constexpr std::string_view marker = "...<truncated>";
        const auto budget = std::max<std::ptrdiff_t>(0, space - 1);
        const auto keep = std::max<std::ptrdiff_t>(
            0, budget - static_cast<std::ptrdiff_t>(marker.size()));
        const auto marker_len =
            std::min<std::ptrdiff_t>(static_cast<std::ptrdiff_t>(marker.size()), budget - keep);
        if (marker_len > 0)
        {
            std::memcpy(pos + keep,
                        marker.data(),
                        static_cast<std::size_t>(marker_len));
        }
        return pos + keep + marker_len;
    }
    else
    {
        (void)fmt;
        (void)args;
        return Field::format_to(pos, ctx);
    }
}

template <typename PatternType>
struct DirectPatternFormatter;

template <typename... Fields>
struct DirectPatternFormatter<Pattern<Fields...>>
{
    static char* format(char* pos,
                        FormatContext& ctx,
                        std::string_view fmt,
                        std::format_args args)
    {
        ctx.base = pos;
        ctx.header_len = 0;
        auto input = args;
        ((pos = format_field_direct<Fields>(pos, ctx, fmt, input)), ...);
        return pos;
    }
};

} // namespace ink_log_detail

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

// ==========================================
// AsyncLogger：异步日志器
// 镜像SPSC环形缓冲区 + 投机写入 + 每线程队列（借鉴 Quill）
// 多线程安全：每个线程写入自己的 SPSC 队列，后端线程轮询消费
// ==========================================
template <typename PatternType,
          typename SinksType = DefaultSinks,
          StringLiteral Name = "default",
          std::size_t BufferCapacity = 256 * 1024,
          QueueFullPolicy FullPolicy = QueueFullPolicy::Drop,
          bool RuntimeConfigurable = false>
class AsyncLogger : public Logger
{
    using Core = AsyncLoggerCore<SinksType>;
    using ThreadContextAlias = ThreadContext;
    using DispatchFunctionAlias = DispatchFunction<SinksType>;

public:
    static constexpr bool is_async_engine = true;
    static constexpr bool runtime_configurable = RuntimeConfigurable;
    static constexpr RecordRequirements kDispatchRequirements =
        SinkRequirementsForList<PatternType, SinksType>::value;
    static constexpr bool kWithEventTime = kDispatchRequirements.needs_producer_event_time;
    static constexpr bool kWithProducerThread = kDispatchRequirements.needs_producer_thread;
    static_assert(kRecordProducerThreadNameCapacity == ink_log::kThreadNameCapacity);

    // 默认构造：Sinks 默认初始化，后台线程模式
    AsyncLogger() : core(std::make_shared<Core>())
    {
        core->set_shared_time_required(pattern_needs_shared_time_v<PatternType>);
        core->start();
    }

    // 手动驱动模式：不创建后台线程，由调用方周期调用 poll()
    struct ManualPumpTag
    {};

    explicit AsyncLogger(ManualPumpTag) : core(std::make_shared<Core>())
    {
        core->set_shared_time_required(pattern_needs_shared_time_v<PatternType>);
        core->start(typename Core::BackendConfig {.manual_pump = true});
    }

    // 带 Sink 参数 + 手动驱动
    template <typename... Args>
    requires (sizeof...(Args) > 0) && (sizeof...(Args) == std::tuple_size_v<SinkTuple_t<SinksType>>)
    AsyncLogger(ManualPumpTag, Args&&... args)
        : core(std::make_shared<Core>(std::forward<Args>(args)...))
    {
        core->set_shared_time_required(pattern_needs_shared_time_v<PatternType>);
        core->start(typename Core::BackendConfig {.manual_pump = true});
    }

    // 传入 Sink 值初始化 Core 中的 tuple
    template <typename... Args>
    requires (sizeof...(Args) > 0) && (sizeof...(Args) == std::tuple_size_v<SinkTuple_t<SinksType>>)
    explicit AsyncLogger(Args&&... args) : core(std::make_shared<Core>(std::forward<Args>(args)...))
    {
        core->set_shared_time_required(pattern_needs_shared_time_v<PatternType>);
        core->start();
    }

    // 共享后端：注入已启动的 Core。本实例不拥有线程，也不负责停止/排空，
    // 生命周期由 SharedBackend 保证（它持有同一 shared_ptr 的更强引用语义）。
    explicit AsyncLogger(std::shared_ptr<Core> shared_core)
        : core(std::move(shared_core)), owns_core(false)
    {
        if (core != nullptr)
        {
            core->require_shared_time_if_needed(pattern_needs_shared_time_v<PatternType>);
        }
    }


    // Core 由本实例独占：Sink 可能引用调用方的缓冲区，Core 不得长于 Sink。
    // 析构顺序必须是「先排空、再停线程」：stop() 之后后端不再消费，
    // 此时队列里的消息会丢失；而先 flush 能保证已提交的消息全部写入。
    ~AsyncLogger()
    {
        if (core != nullptr && owns_core)
        {
            try
            {
                core->flush_async();
            }
            catch (...)
            {}
        }
    }

    AsyncLogger(const AsyncLogger&) = delete;
    AsyncLogger& operator=(const AsyncLogger&) = delete;

    // 移动：转移 Core 所有权，源对象不再持有 Core
    AsyncLogger(AsyncLogger&& other) noexcept
        : core(std::move(other.core)),
          owns_core(std::exchange(other.owns_core, false)),
          min_level(other.min_level.load(std::memory_order_relaxed)),
          filters(std::move(other.filters)),
          runtime_buffer_capacity_(other.runtime_buffer_capacity_),
          runtime_full_policy_(other.runtime_full_policy_)
    {}

    AsyncLogger& operator=(AsyncLogger&& other) noexcept
    {
        if (this != &other)
        {
            core = std::move(other.core);
            owns_core = std::exchange(other.owns_core, false);
            min_level.store(other.min_level.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
            filters = std::move(other.filters);
            runtime_buffer_capacity_ = other.runtime_buffer_capacity_;
            runtime_full_policy_ = other.runtime_full_policy_;
        }
        return *this;
    }

    /// 设置过滤链（应在开始日志输出前配置；过滤谓词在生产者侧、格式化之前执行）
    void set_filters(std::vector<FilterFn> new_filters) { filters = std::move(new_filters); }

    /// 级别 + 过滤链检查（格式化前、入队前）
    template <LogLevel Level>
    bool should_log(std::string_view fmt, SourceLocData loc_data) const
    {
        if (static_cast<unsigned>(Level) <
            static_cast<unsigned>(min_level.load(std::memory_order_relaxed)))
        {
            return false;
        }
        for (const FilterFn& f : filters)
        {
            if (!f(RecordInfo {Level, loc_data, fmt})) { return false; }
        }
        return true;
    }

    /// 阻塞等待后端线程消费完当前积压消息并刷新所有 Sink
    /// 保证调用线程此前的消息（含其他线程已发布的数据）已写入
    void flush()
    {
        if (core == nullptr || core->is_stopped()) { return; }
        if (!core->is_manual_pump())
        {
            core->flush_async();
            return;
        }
        // 手动驱动没有后台线程：当前线程排空并刷新 Sink
        while (core->poll()) {}
        core->flush_sinks_now();
    }

    /// 手动驱动模式：消费当前可见消息，返回是否有数据被消费。
    /// 后台线程模式下返回 false。
    bool poll()
    {
        if (core == nullptr) { return false; }
        return core->poll();
    }

    /// Step 07A：同步等待此前消息被消费、刷新用户态 Sink 缓冲并执行 Sink::sync()。
    void sync()
    {
        if (core != nullptr) { core->sync_sinks(); }
    }

    /// Step 07A：幂等停止后端线程并排空/刷新；Core::stop 本身处理并发调用。
    void stop() noexcept
    {
        if (core != nullptr)
        {
            try
            {
                core->stop();
            }
            catch (...)
            {}
        }
    }

    /// Step 07A：公开 Runtime 工厂在开始提交前配置运行时队列容量/满队列策略。
    void set_runtime_queue_config(std::size_t capacity, QueueFullPolicy policy) noexcept
    {
        if constexpr (RuntimeConfigurable)
        {
            runtime_buffer_capacity_ = capacity;
            runtime_full_policy_ = policy;
        }
        else
        {
            (void)capacity;
            (void)policy;
        }
    }

    // ==========================================
    // 无宏接口：后台格式化（与宏接口一样延迟格式化）
    // source_location 直接传递给后端线程，逐段格式化，零 heap allocation
    // 格式串和参数延迟到后端线程 vformat
    // ==========================================

    // 带格式化参数
    template <LogLevel Level, typename... Args>
    void log_impl(std::source_location loc, std::string_view fmt, Args&&... args)
    {
        if (!should_log<Level>(fmt, SourceLocData(loc))) { return; }
        // source_location 直接传递，后端逐段格式化，不再生成 std::string
        post<Level>(SourceLocData(loc), fmt, std::forward<Args>(args)...);
    }

    // 纯文本（无格式化参数）
    template <LogLevel Level>
    void log_impl(std::source_location loc, std::string_view msg)
    {
        if (!should_log<Level>(msg, SourceLocData(loc))) { return; }
        // source_location 直接传递，后端逐段格式化
        post_formatted<Level>(SourceLocData(loc), std::string(msg));
    }

    // ==========================================
    // 宏接口入口：延迟格式化
    // loc_data 来自 static constexpr LocText<N>，预格式化 string_view
    // 统一宏 log_dispatch 对异步引擎直接转发原始 fmt+args，检查在此完成
    // ==========================================
    template <LogLevel Level, typename... Args>
    void impl(SourceLocData loc_data, std::string_view fmt_str, Args&&... args)
    {
        if (!should_log<Level>(fmt_str, loc_data)) { return; }
        post<Level>(loc_data, fmt_str, std::forward<Args>(args)...);
    }

    void set_level(LogLevel lvl) noexcept { min_level.store(lvl, std::memory_order_relaxed); }

    /// 设置自动刷新阈值：>= threshold 的日志写入后立即 flush（在后端线程执行）。
    /// std::nullopt 表示关闭。
    void set_flush_on(std::optional<LogLevel> threshold) noexcept { core->set_flush_on(threshold); }

    /// 设置按条数刷新：每消费满 count 条 flush 一次。0 表示关闭。
    void set_flush_every(std::size_t count) noexcept { core->set_flush_every(count); }

    /// 设置错误处理回调（转发到 Core 的后端线程）
    void set_error_handler(ErrorHandler handler) { core->set_error_handler(std::move(handler)); }

    // Step 06C-1：生产者事件元数据仅在编译期需求计划启用时采集/写入。
    static std::chrono::system_clock::time_point capture_producer_event_time() noexcept
    {
#ifdef INK_LOG_ASYNC_TEST_HOOKS
        ink_log_test_hook::invoke(ink_log_test_hook::on_producer_event_time_collect);
#endif
        return std::chrono::system_clock::now();
    }

    static void snapshot_producer_thread_name(
        char (&buffer)[kRecordProducerThreadNameCapacity]) noexcept
    {
        std::memset(buffer, 0, kRecordProducerThreadNameCapacity);
        const auto name = ink_log::thread_name();
        const auto n =
            std::min(name.size(), static_cast<std::size_t>(kRecordProducerThreadNameCapacity - 1));
        if (n > 0) { std::memcpy(buffer, name.data(), n); }
    }

private:
    // 变长参数的 (数据指针, 长度)。提前扫描一次（const char* 只调用一次 strlen），
    // 同时用于帧大小计算与变长区写入，避免双重扫描。
    struct StringSpan
    {
        const char* data = nullptr;
        std::uint32_t size = 0;
    };

    ThreadContextAlias* get_thread_ctx()
    {
        if constexpr (RuntimeConfigurable)
        {
            return core->get_local_context(runtime_buffer_capacity_);
        }
        else
        {
            return core->get_local_context(BufferCapacity);
        }
    }

    // 统一处理永远无法提交的帧：Block 抛出明确长度异常，Drop 计入可观察丢弃。
    void reject_frame(ThreadContextAlias* ctx, std::string_view reason) const
    {
        if constexpr (RuntimeConfigurable)
        {
            if (runtime_full_policy_ == QueueFullPolicy::Block)
            {
                throw std::length_error {std::format("AsyncLogger: {}", reason)};
            }
            ctx->dropped_count.fetch_add(1, std::memory_order_relaxed);
        }
        else if constexpr (FullPolicy == QueueFullPolicy::Block)
        {
            throw std::length_error {std::format("AsyncLogger: {}", reason)};
        }
        else
        {
            ctx->dropped_count.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // 获取至少 total_size 字节的连续写入区间；回绕阻塞重试与 Drop 丢弃策略统一在此处理。
    std::span<std::byte> acquire_write_span(ThreadContextAlias* ctx, std::size_t total_size)
    {
        auto& buf = ctx->ring_buf;
        for (;;)
        {
            auto span = buf.write_span_spec(total_size);
            if (span.size() >= total_size) { return span; }

            span = buf.write_span(total_size);
            if (span.size() >= total_size) { return span; }

            if constexpr (RuntimeConfigurable)
            {
                if (runtime_full_policy_ == QueueFullPolicy::Block)
                {
                    buf.wait_for_space(total_size);
                    continue;
                }
                ctx->dropped_count.fetch_add(1, std::memory_order_relaxed);
                return {};
            }
            else if constexpr (FullPolicy == QueueFullPolicy::Block)
            {
                buf.wait_for_space(total_size);
                continue;
            }
            else
            {
                ctx->dropped_count.fetch_add(1, std::memory_order_relaxed);
                return {};
            }
        }
    }

    // 统一热路径：将日志记录序列化写入 SPSC 环形缓冲区
    // 宏路径：loc_data.is_preformatted() → 直接 memcpy 编译期常量
    // 无宏路径：loc_data 含 source_location → 后端逐段格式化，零 heap allocation
    // 1. 构造 lambda 捕获格式化参数（非字符串直接拷贝，字符串写入变长区）
    // 2. 投机获取可写 span（先估算空间，不足则精确计算）
    // 3. 按帧布局写入: [DispatchFunction][frame_size][padding][lambda][variable_length_data]
    // 4. commit 发布写入，通知消费者
    template <LogLevel Level, typename... Args>
    void post(SourceLocData loc_data, std::string_view fmt_str, Args&&... args)
    {
        using MetadataLayout = FrameMetadataLayout<kWithEventTime, kWithProducerThread>;
        constexpr bool has_metadata = kWithEventTime || kWithProducerThread;
        std::chrono::system_clock::time_point producer_event_time {};
        std::uint64_t producer_thread_id = 0;
        char producer_thread_name[kRecordProducerThreadNameCapacity] {};
        if constexpr (kWithEventTime) { producer_event_time = capture_producer_event_time(); }
        if constexpr (kWithProducerThread)
        {
            producer_thread_id = thread_numeric_id();
            snapshot_producer_thread_name(producer_thread_name);
        }

        // 捕获策略：字符串类参数只捕获占位（内容已写入变长区），
        // 其余类型按值捕获。这样 std::string 左值不会触发堆分配。
        auto lambda = [loc_data, fmt_str, ... caps = capture_arg<Args>(std::forward<Args>(args))](
                          char* out,
                          const std::byte* variable_length_data,
                          std::string_view logger_name,
                          PatternType,
                          int& header_len,
                          const std::chrono::system_clock::time_point* shared_time,
                          SourceLocData& source_out,
                          const RuntimeDispatchFlags& runtime_flags) mutable -> char*
        {
            if constexpr (sink_list_uses_raw_record_v<SinksType>) { source_out = loc_data; }
            [[maybe_unused]] const std::byte* variable_length_position = variable_length_data;
            // 花括号初始化列表保证从左到右求值 [dcl.init.list]，
            // 确保 variable_length_position 按写入顺序推进
            std::tuple all_args {restore_arg<Args>(variable_length_position, caps)...};

            return std::apply(
                [&](auto&... a) -> char*
                {
                    constexpr bool kCompileRawOnlyPatternSkip =
                        ink_log_detail::raw_pattern_legacy_skip_available_v<PatternType, Level> &&
                        !SinkListRequirementsTrait<SinksType>::value.needs_rendered_text &&
                        sink_list_uses_raw_record_v<SinksType>;
                    constexpr bool kRuntimeRawOnlySkipCandidate =
                        SinkListRuntimePlanAware<SinksType>::value &&
                        ink_log_detail::raw_pattern_legacy_skip_available_v<PatternType, Level> &&
                        sink_list_uses_raw_record_v<SinksType>;
                    auto write_legacy_raw_skip = [&]() -> char*
                    {
                        // Step 08B-1：legacy-safe raw-only 跳过 format_pattern；
                        // 直接写入消费端 FormattedMsg 缓冲，消息视图在 dispatch 期间有效。
                        ink_log_detail::BoundedCharOutput skip_out {out, FormattedMsg::BUFFER_SIZE};
                        const auto skip_result =
                            std::vformat_to(skip_out, fmt_str, std::make_format_args(a...));
                        const auto body = ink_log_detail::legacy_raw_message_in_place(
                            out,
                            FormattedMsg::BUFFER_SIZE,
                            static_cast<std::size_t>(skip_result.total),
                            ink_log_detail::raw_pattern_header_len<PatternType>(Level));
                        return out + body.size;
                    };
                    if constexpr (kCompileRawOnlyPatternSkip) { return write_legacy_raw_skip(); }
                    else
                    {
                        if constexpr (kRuntimeRawOnlySkipCandidate)
                        {
                            if (runtime_flags.allow_legacy_raw_only_skip)
                            {
                                return write_legacy_raw_skip();
                            }
                        }
#if INK_LOG_ASYNC_FORMAT_MODE == 0
                        // 复用 thread_local 缓冲：格式化到 string 再整体拷贝进 Pattern。
                        // Step 05B 审计基线（保留为对照）。
                        thread_local std::string msg_buf;
                        msg_buf.clear();
                        std::vformat_to(std::back_inserter(msg_buf),
                                        fmt_str,
                                        std::make_format_args(a...));
                        FormatContext ctx {out,
                                           out + FormattedMsg::BUFFER_SIZE - 1,
                                           Level,
                                           level_name(Level),
                                           msg_buf,
                                           loc_data,
                                           logger_name,
                                           header_len,
                                           shared_time};
                        return format_pattern(out, ctx, PatternType {});
#elif INK_LOG_ASYNC_FORMAT_MODE == 1
                        // 实验 B：复用 thread_local std::string，并预留初始容量。
                        thread_local std::string msg_buf;
                        if (msg_buf.capacity() < 4096) { msg_buf.reserve(4096); }
                        msg_buf.clear();
                        std::vformat_to(std::back_inserter(msg_buf),
                                        fmt_str,
                                        std::make_format_args(a...));
                        FormatContext ctx {out,
                                           out + FormattedMsg::BUFFER_SIZE - 1,
                                           Level,
                                           level_name(Level),
                                           msg_buf,
                                           loc_data,
                                           logger_name,
                                           header_len,
                                           shared_time};
                        return format_pattern(out, ctx, PatternType {});
#elif INK_LOG_ASYNC_FORMAT_MODE == 2
                        // 实验 C：有界连续输出迭代器，直接写入栈上 1024B 缓冲；
                        // 超出部分只计数不写入，视图按 min(total, 1024) 截取。
                        // 仅内置 Pattern 字段安全；自定义 Field 可能读取 ctx.msg，回退到完整路径。
                        if constexpr (ink_log_detail::bounded_pattern_safe_v<PatternType>)
                        {
                            char msg_buf[FormattedMsg::BUFFER_SIZE];
                            ink_log_detail::BoundedCharOutput msg_out {msg_buf, sizeof(msg_buf)};
                            const auto msg_result =
                                std::vformat_to(msg_out, fmt_str, std::make_format_args(a...));
                            const auto stored = msg_result.total < sizeof(msg_buf)
                                                    ? msg_result.total
                                                    : sizeof(msg_buf);
                            FormatContext ctx {out,
                                               out + FormattedMsg::BUFFER_SIZE - 1,
                                               Level,
                                               level_name(Level),
                                               std::string_view(msg_buf, stored),
                                               loc_data,
                                               logger_name,
                                               header_len,
                                               shared_time};
                            return format_pattern(out, ctx, PatternType {});
                        }
                        else
                        {
                            thread_local std::string msg_buf;
                            msg_buf.clear();
                            std::vformat_to(std::back_inserter(msg_buf),
                                            fmt_str,
                                            std::make_format_args(a...));
                            FormatContext ctx {out,
                                               out + FormattedMsg::BUFFER_SIZE - 1,
                                               Level,
                                               level_name(Level),
                                               msg_buf,
                                               loc_data,
                                               logger_name,
                                               header_len,
                                               shared_time};
                            return format_pattern(out, ctx, PatternType {});
                        }
#elif INK_LOG_ASYNC_FORMAT_MODE == 3
                        // 实验 D：单次格式化增长缓冲（1024B 起步，2 倍增长，上限 1 MiB）。
                        thread_local ink_log_detail::GrowingTlsBuffer msg_buf;
                        msg_buf.reset();
                        std::vformat_to(ink_log_detail::GrowingOutputIterator {&msg_buf},
                                        fmt_str,
                                        std::make_format_args(a...));
                        FormatContext ctx {out,
                                           out + FormattedMsg::BUFFER_SIZE - 1,
                                           Level,
                                           level_name(Level),
                                           msg_buf.view(),
                                           loc_data,
                                           logger_name,
                                           header_len,
                                           shared_time};
                        return format_pattern(out, ctx, PatternType {});
#elif INK_LOG_ASYNC_FORMAT_MODE == 4
                        // 实验 E：直接写入最终 FormattedMsg 缓冲；仅适用于
                        // Message 唯一且位于末尾的内置 Pattern，其余回退到有界缓冲。
                        if constexpr (ink_log_detail::direct_pattern_compatible_v<PatternType>)
                        {
                            FormatContext ctx {out,
                                               out + FormattedMsg::BUFFER_SIZE - 1,
                                               Level,
                                               level_name(Level),
                                               std::string_view {},
                                               loc_data,
                                               logger_name,
                                               header_len,
                                               shared_time};
                            return ink_log_detail::DirectPatternFormatter<PatternType>::format(
                                out,
                                ctx,
                                fmt_str,
                                std::make_format_args(a...));
                        }
                        else
                        {
                            char msg_buf[FormattedMsg::BUFFER_SIZE];
                            ink_log_detail::BoundedCharOutput msg_out {msg_buf, sizeof(msg_buf)};
                            const auto msg_result =
                                std::vformat_to(msg_out, fmt_str, std::make_format_args(a...));
                            const auto stored = msg_result.total < sizeof(msg_buf)
                                                    ? msg_result.total
                                                    : sizeof(msg_buf);
                            FormatContext ctx {out,
                                               out + FormattedMsg::BUFFER_SIZE - 1,
                                               Level,
                                               level_name(Level),
                                               std::string_view(msg_buf, stored),
                                               loc_data,
                                               logger_name,
                                               header_len,
                                               shared_time};
                            return format_pattern(out, ctx, PatternType {});
                        }
#else
    #error "unknown INK_LOG_ASYNC_FORMAT_MODE"
#endif
                    }
                },
                all_args);
        };

        using FormatterFunc = decltype(lambda);

        constexpr std::size_t dispatch_fn_size = sizeof(DispatchFunctionAlias);
        constexpr std::size_t header_size = dispatch_fn_size + sizeof(std::uint32_t);
        constexpr std::size_t metadata_offset = align_up(header_size, alignof(std::uint64_t));
        constexpr std::size_t func_offset =
            has_metadata ? align_up(metadata_offset + MetadataLayout::size, alignof(FormatterFunc))
                         : align_up(header_size, alignof(FormatterFunc));
        constexpr std::size_t fixed_end = func_offset + sizeof(FormatterFunc);

        // 字符串参数只扫描一次长度（const char* 的 strlen），随后同时用于
        // 帧大小计算与变长区写入，避免重复扫描；span 不拥有数据，仅在本次
        // post 调用内有效。
        std::array<StringSpan, sizeof...(Args)> string_spans {to_string_span(args)...};
        std::size_t variable_length_size = 0;
        const bool length_ok =
            calc_variable_length_size<Args...>(variable_length_size, string_spans);
        std::size_t total_size = 0;
        const bool frame_ok =
            length_ok && compute_frame_size(fixed_end, variable_length_size, total_size);

        ThreadContextAlias* ctx = get_thread_ctx();
        if (!frame_ok) [[unlikely]]
        {
            reject_frame(ctx, "frame size overflow or exceeds uint32_t range");
            return;
        }
        if (total_size > ctx->ring_buf.capacity()) [[unlikely]]
        {
            reject_frame(ctx, "frame size exceeds buffer capacity");
            return;
        }

        auto frame_size = static_cast<std::uint32_t>(total_size);

        auto span = acquire_write_span(ctx, total_size);
        if (span.size() < total_size) [[unlikely]] { return; }

        DispatchFunctionAlias fptr = &trampoline<SinksType,
                                                 PatternType,
                                                 Level,
                                                 Name,
                                                 FormatterFunc,
                                                 kWithEventTime,
                                                 kWithProducerThread>;
        std::memcpy(span.data(), &fptr, dispatch_fn_size);

        std::memcpy(span.data() + dispatch_fn_size, &frame_size, sizeof(frame_size));
        if constexpr (has_metadata)
        {
            if constexpr (kWithEventTime)
            {
                std::memcpy(span.data() + metadata_offset,
                            &producer_event_time,
                            sizeof(producer_event_time));
            }
            if constexpr (kWithProducerThread)
            {
                std::memcpy(span.data() + metadata_offset +
                                MetadataLayout::producer_thread_id_offset,
                            &producer_thread_id,
                            sizeof(producer_thread_id));
                std::memcpy(span.data() + metadata_offset +
                                MetadataLayout::producer_thread_name_offset,
                            producer_thread_name,
                            kRecordProducerThreadNameCapacity);
            }
        }

        new (span.data() + func_offset) FormatterFunc(std::move(lambda));

        if constexpr ((needs_variable_length_storage<Args>() || ...))
        {
            std::byte* variable_length_cursor = span.data() + fixed_end;
            write_variable_length<Args...>(variable_length_cursor, string_spans);
        }

        ctx->ring_buf.commit(total_size);
        core->notify();
    }

    // 无宏接口专用：投递已格式化纯文本消息
    // lambda 直接使用已格式化的 msg，后端无需再次 vformat；
    // loc_data 仅用于 source_location 等记录来源信息（该入口本身持有 msg 字符串）
    template <LogLevel Level>
    void post_formatted(SourceLocData loc_data, std::string msg)
    {
        using MetadataLayout = FrameMetadataLayout<kWithEventTime, kWithProducerThread>;
        constexpr bool has_metadata = kWithEventTime || kWithProducerThread;
        std::chrono::system_clock::time_point producer_event_time {};
        std::uint64_t producer_thread_id = 0;
        char producer_thread_name[kRecordProducerThreadNameCapacity] {};
        if constexpr (kWithEventTime) { producer_event_time = capture_producer_event_time(); }
        if constexpr (kWithProducerThread)
        {
            producer_thread_id = thread_numeric_id();
            snapshot_producer_thread_name(producer_thread_name);
        }

        auto lambda = [loc_data,
                       msg =
                           std::move(msg)](char* out,
                                           [[maybe_unused]] const std::byte* variable_length_data,
                                           std::string_view logger_name,
                                           PatternType,
                                           int& header_len,
                                           const std::chrono::system_clock::time_point* shared_time,
                                           SourceLocData& source_out,
                                           [[maybe_unused]] const RuntimeDispatchFlags& runtime_flags)
            -> char*
        {
            if constexpr (sink_list_uses_raw_record_v<SinksType>) { source_out = loc_data; }
            FormatContext ctx {out,
                               out + FormattedMsg::BUFFER_SIZE - 1,
                               Level,
                               level_name(Level),
                               msg,
                               loc_data,
                               logger_name,
                               header_len,
                               shared_time};
            return format_pattern(out, ctx, PatternType {});
        };

        using FormatterFunc = decltype(lambda);

        constexpr std::size_t dispatch_fn_size = sizeof(DispatchFunctionAlias);
        constexpr std::size_t header_size = dispatch_fn_size + sizeof(std::uint32_t);
        constexpr std::size_t metadata_offset = align_up(header_size, alignof(std::uint64_t));
        constexpr std::size_t func_offset =
            has_metadata ? align_up(metadata_offset + MetadataLayout::size, alignof(FormatterFunc))
                         : align_up(header_size, alignof(FormatterFunc));
        constexpr std::size_t fixed_end = func_offset + sizeof(FormatterFunc);

        std::size_t total_size = 0;
        const bool frame_ok = compute_frame_size(fixed_end, 0, total_size);

        ThreadContextAlias* ctx = get_thread_ctx();
        if (!frame_ok) [[unlikely]]
        {
            reject_frame(ctx, "frame size overflow or exceeds uint32_t range");
            return;
        }
        if (total_size > ctx->ring_buf.capacity()) [[unlikely]]
        {
            reject_frame(ctx, "frame size exceeds buffer capacity");
            return;
        }

        auto frame_size = static_cast<std::uint32_t>(total_size);

        auto span = acquire_write_span(ctx, total_size);
        if (span.size() < total_size) [[unlikely]] { return; }

        DispatchFunctionAlias fptr = &trampoline<SinksType,
                                                 PatternType,
                                                 Level,
                                                 Name,
                                                 FormatterFunc,
                                                 kWithEventTime,
                                                 kWithProducerThread>;
        std::memcpy(span.data(), &fptr, dispatch_fn_size);
        std::memcpy(span.data() + dispatch_fn_size, &frame_size, sizeof(frame_size));
        if constexpr (has_metadata)
        {
            if constexpr (kWithEventTime)
            {
                std::memcpy(span.data() + metadata_offset,
                            &producer_event_time,
                            sizeof(producer_event_time));
            }
            if constexpr (kWithProducerThread)
            {
                std::memcpy(span.data() + metadata_offset +
                                MetadataLayout::producer_thread_id_offset,
                            &producer_thread_id,
                            sizeof(producer_thread_id));
                std::memcpy(span.data() + metadata_offset +
                                MetadataLayout::producer_thread_name_offset,
                            producer_thread_name,
                            kRecordProducerThreadNameCapacity);
            }
        }
        new (span.data() + func_offset) FormatterFunc(std::move(lambda));

        ctx->ring_buf.commit(total_size);
        core->notify();
    }
    // const char* / string_view / string：从变长区读取字符串内容，返回 string_view
    // 非字符串类型：直接返回 lambda 捕获的副本
    // 注意：返回 string_view 是安全的，因为 trampoline 在 consume 之前完成格式化
    // 变长区数据在 consume 之前始终有效（借鉴 quill 的设计）
    //
    // 三类字符串参数在变长区里的编码完全相同（[uint32_t len][char data...]），
    // 所以恢复逻辑合并为一个分支，避免三段重复的 if constexpr。
    template <typename T>
    static constexpr bool uses_variable_length_storage_v =
        std::is_same_v<std::decay_t<T>, const char*> || std::is_same_v<std::decay_t<T>, char*> ||
        std::is_same_v<std::decay_t<T>, std::string_view> ||
        std::is_same_v<std::decay_t<T>, std::string>;

    template <typename OrigType, typename CapturedType>
    static auto restore_arg(const std::byte*& variable_length_position, CapturedType& captured)
    {
        if constexpr (uses_variable_length_storage_v<OrigType>)
        {
            const auto len = load_scalar<std::uint32_t>(variable_length_position);
            variable_length_position += sizeof(len);
            std::string_view sv(reinterpret_cast<const char*>(variable_length_position), len);
            variable_length_position += len;
            return sv; // string_view 安全：格式化在 consume 之前完成
        }
        else
        {
            (void)variable_length_position;
            return captured;
        }
    }

    // 计算变长数据大小；任何累加溢出都返回 false，避免回绕成小尺寸。
    // 注意：const char* / char* / string_view / std::string 的内容都写入变长区，
    // 捕获里只保留 StringPlaceholder，避免 std::string 左值捕获产生额外堆分配。
    template <typename... Args>
    static bool calc_variable_length_size(
        std::size_t& total,
        const std::array<StringSpan, sizeof...(Args)>& spans) noexcept
    {
        total = 0;
        bool ok = true;
        [&]<std::size_t... I>(std::index_sequence<I...>)
        {
            ((ok = ok && (needs_variable_length_storage<Args>()
                              ? add_checked_length(total, sizeof(std::uint32_t) + spans[I].size)
                              : true)),
             ...);
        }(std::index_sequence_for<Args...> {});
        return ok;
    }

    static bool add_checked_length(std::size_t& total, std::size_t part) noexcept
    {
        if (part > std::numeric_limits<std::size_t>::max() - total) { return false; }
        total += part;
        return true;
    }

    // 计算对齐后的帧大小，并确保可窄化为 uint32_t 帧长字段。
    static bool compute_frame_size(std::size_t fixed_end,
                                   std::size_t variable_size,
                                   std::size_t& total_size) noexcept
    {
        constexpr std::size_t frame_alignment = alignof(std::max_align_t);
        if (variable_size > std::numeric_limits<std::size_t>::max() - fixed_end) { return false; }
        const std::size_t unaligned = fixed_end + variable_size;
        if (unaligned > std::numeric_limits<std::size_t>::max() - (frame_alignment - 1))
        {
            return false;
        }
        total_size = align_up(unaligned, frame_alignment);
        return total_size <= std::numeric_limits<std::uint32_t>::max();
    }

    // 判断类型是否需要写入变长区
    //
    // 三种字符串都写入变长区：
    //   - const char* / string_view：内容本来就在外部，必须拷贝
    //   - std::string：若捕获进 lambda，左值参数会被拷贝构造一次（堆分配），
    //     开销约为写入变长区的 2.5 倍；统一走变长区可消除这次分配。
    template <typename T>
    static constexpr bool needs_variable_length_storage()
    { return uses_variable_length_storage_v<T>; }

    // 字符串类参数只捕获占位符：真实内容在变长区，捕获副本纯属浪费。
    struct StringPlaceholder
    {};

    template <typename T>
    static auto capture_arg(T&& value)
    {
        if constexpr (needs_variable_length_storage<T>()) { return StringPlaceholder {}; }
        else
        {
            return std::decay_t<T>(std::forward<T>(value));
        }
    }

    template <typename T>
    static StringSpan to_string_span(T&& value) noexcept
    {
        using DecayedType = std::decay_t<T>;
        if constexpr (std::is_same_v<DecayedType, std::string_view>)
        {
            return {value.data(), clamp_length(value.size())};
        }
        else if constexpr (std::is_same_v<DecayedType, const char*> ||
                           std::is_same_v<DecayedType, char*>)
        {
            if (value == nullptr) { return {}; }
            return {value, clamp_length(std::strlen(value))};
        }
        else if constexpr (std::is_same_v<DecayedType, std::string>)
        {
            return {value.data(), clamp_length(value.size())};
        }
        else
        {
            return {};
        }
    }

    static constexpr std::uint32_t clamp_length(std::size_t len) noexcept
    {
        return static_cast<std::uint32_t>(
            std::min(len, static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max() - 1)));
    }

    template <bool Stored>
    static void write_string_span(std::byte*& cur, const StringSpan& span) noexcept
    {
        if constexpr (Stored)
        {
            std::memcpy(cur, &span.size, sizeof(span.size));
            cur += sizeof(span.size);
            if (span.size != 0) { std::memcpy(cur, span.data, span.size); }
            cur += span.size;
        }
    }

    // 写入变长数据（复用预扫描的 StringSpan，不再重复 strlen）
    template <typename... Args>
    static void write_variable_length(std::byte*& cur,
                                      const std::array<StringSpan, sizeof...(Args)>& spans) noexcept
    {
        [&]<std::size_t... I>(std::index_sequence<I...>)
        {
            (write_string_span<needs_variable_length_storage<Args>()>(cur, spans[I]), ...);
        }(std::index_sequence_for<Args...> {});
    }

    std::shared_ptr<Core> core;
    // true = 本实例独占 Core，析构时负责排空并停止；false = 共享，由 SharedBackend 负责
    bool owns_core = true;
    std::atomic<LogLevel> min_level {LogLevel::info};
    std::vector<FilterFn> filters;
    std::size_t runtime_buffer_capacity_ = BufferCapacity;
    QueueFullPolicy runtime_full_policy_ = FullPolicy;
};

#include <memory>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
// ==========================================
// 管道式构建 DSL
//
// 用法：
//   auto logger = sync_logger()                       // 引擎选择（默认 ThreadSafe::True）
//       | DefaultPattern{}                            // 可省略，默认 DefaultPattern
//       | MinLevel{LogLevel::info}                    // 可省略，默认 info；格式化前检查
//       | Filter{[](RecordInfo const& r) { ... }}     // 0..n 个，格式化前执行
//       | ConsoleSink{}                               // 0..n 个，可省略，默认 ConsoleSink
//       | FileSink{"/tmp/app.log"};
//
//   auto alog = async_logger<"db", 512 * 1024>() | FullPattern{} | FileSink{"/tmp/db.log"};
//   logger.info("hello {}", "world");                 // 无宏接口
//   LOG_INFO(logger, "hello {}", "world");            // 宏接口（一宏两用，见下）
//
// 语义：
//   - `|` 是配置组合（构建器），不是运行时事件流：
//     Pattern/Sink 按类型累积（Sink 多路扇出），MinLevel/Filter 累积运行时状态
//     （与位置无关，作用于整个 logger）
//   - 管道惰性物化：首次日志调用时才构造具体 SyncLogger/AsyncLogger 引擎，
//     保证 async 管道 `| sink1 | sink2` 的中间类型不启动多余的后端线程
//   - 引擎完整保留零分配/延迟格式化/编译期 Pattern 等性能架构
//
// 与 pipeline_log.cpp（Source|Transform|Sink 事件流）的取舍：
//   LoggerSource{} -> sync_logger()/async_logger()（引擎选择）
//   TimeHeader{}   -> Pattern 的 Time 字段（时间是格式化关注点，且有秒级缓存）
//   LevelFilter{}  -> MinLevel{}（在格式化之前检查，被过滤的日志不付格式化代价）
//   CoutSink{}     -> 现有 Sink 体系（多 sink 扇出由 `| sink | sink` 表达）
// ==========================================

// Pattern 类型识别（Pattern<Fields...> 的任何实例化，含 MinimalPattern 等别名）
template <typename T>
struct is_pattern_type : std::false_type
{};
template <typename... Fields>
struct is_pattern_type<Pattern<Fields...>> : std::true_type
{};
template <typename T>
concept PatternType = is_pattern_type<std::remove_cvref_t<T>>::value;

// 引擎配置标签：携带编译期引擎参数
template <ThreadSafe ThreadSafety_, StringLiteral Name_>
struct SyncEngineConfig
{
    static constexpr bool is_async = false;
    static constexpr ThreadSafe thread_safety = ThreadSafety_;
    static constexpr StringLiteral name = Name_;
};

template <StringLiteral Name_,
          std::size_t Capacity_,
          QueueFullPolicy FullPolicy_ = QueueFullPolicy::Drop,
          bool ManualPump_ = false>
struct AsyncEngineConfig
{
    static constexpr bool is_async = true;
    static constexpr StringLiteral name = Name_;
    static constexpr std::size_t capacity = Capacity_;
    static constexpr QueueFullPolicy full_policy = FullPolicy_;
    static constexpr bool manual_pump = ManualPump_;
};

// 引擎配置是否启用手动驱动（同步引擎恒为 false）
template <typename Config>
inline constexpr bool is_manual_pump_config_v = false;

template <StringLiteral N, std::size_t C, QueueFullPolicy FP, bool MP>
inline constexpr bool is_manual_pump_config_v<AsyncEngineConfig<N, C, FP, MP>> = MP;

// 物化引擎类型计算（应用缺省 Pattern/Sink）
template <typename Config, typename PatternT, typename... Sinks>
struct EngineTypeOf;

template <ThreadSafe TS, StringLiteral N, typename PatternT, typename... Sinks>
struct EngineTypeOf<SyncEngineConfig<TS, N>, PatternT, Sinks...>
{
    using PatternResult =
        std::conditional_t<std::is_same_v<PatternT, void>, DefaultPattern, PatternT>;
    using SinkListResult =
        std::conditional_t<sizeof...(Sinks) == 0, SinkList<ConsoleSink>, SinkList<Sinks...>>;
    using type = SyncLogger<PatternResult, SinkListResult, TS, N>;
};

template <StringLiteral N, std::size_t C, QueueFullPolicy FP, bool MP, typename PatternT,
          typename... Sinks>
struct EngineTypeOf<AsyncEngineConfig<N, C, FP, MP>, PatternT, Sinks...>
{
    using PatternResult =
        std::conditional_t<std::is_same_v<PatternT, void>, DefaultPattern, PatternT>;
    using SinkListResult =
        std::conditional_t<sizeof...(Sinks) == 0, SinkList<ConsoleSink>, SinkList<Sinks...>>;
    using type = AsyncLogger<PatternResult, SinkListResult, N, C, FP>;
};

template <typename EngineConfig, typename PatternT, typename... Sinks>
class LoggerPipe : public Logger
{
public:
    using Engine = typename EngineTypeOf<EngineConfig, PatternT, Sinks...>::type;
    static constexpr bool is_async_engine = EngineConfig::is_async;

    LoggerPipe() = default;

    // 允许不同模板参数的 LoggerPipe 之间访问私有成员（管道重组构造）
    template <typename, typename, typename...>
    friend class LoggerPipe;

    LoggerPipe(const LoggerPipe&) = delete;
    LoggerPipe& operator=(const LoggerPipe&) = delete;

    // 自定义移动：默认移动会让源对象的 optional 仍处于 engaged 状态，
    // 而其中 AsyncLogger 的 Core 已被移空；源对象析构时的 flush 会解引用空指针。
    // 这里显式 reset 源 engine_，保证移动后源对象处于可安全析构的空状态。
    LoggerPipe(LoggerPipe&& other) noexcept
        : sinks_(std::move(other.sinks_)),
          min_level_(other.min_level_),
          flush_on_(other.flush_on_),
          flush_every_(other.flush_every_),
          filters_(std::move(other.filters_)),
          error_handler_(std::move(other.error_handler_)),
          once_flag_(std::move(other.once_flag_)),
          engine_(std::move(other.engine_))
    { other.engine_.reset(); }

    LoggerPipe& operator=(LoggerPipe&& other) noexcept
    {
        if (this != &other)
        {
            flush_noexcept(); // 被覆盖前先排空自身
            sinks_ = std::move(other.sinks_);
            min_level_ = other.min_level_;
            flush_on_ = other.flush_on_;
            flush_every_ = other.flush_every_;
            filters_ = std::move(other.filters_);
            error_handler_ = std::move(other.error_handler_);
            once_flag_ = std::move(other.once_flag_);
            engine_ = std::move(other.engine_);
            other.engine_.reset();
        }
        return *this;
    }

    // 析构时排空：异步引擎的后端线程可能晚于调用方的 sink 状态销毁，
    // 在管道离开作用域时主动 flush，保证已提交消息在 sink 仍然有效时写入。
    ~LoggerPipe() { flush_noexcept(); }

    // 引擎配置变更：ManualPump 等节点会改变 EngineConfig，需要跨配置移动
    template <typename OtherConfig>
    requires (!std::same_as<OtherConfig, EngineConfig>)
    LoggerPipe(LoggerPipe<OtherConfig, PatternT, Sinks...>&& other) noexcept
        : sinks_(std::move(other.sinks_)),
          min_level_(other.min_level_),
          flush_on_(other.flush_on_),
          flush_every_(other.flush_every_),
          filters_(std::move(other.filters_)),
          error_handler_(std::move(other.error_handler_)),
          once_flag_(std::move(other.once_flag_)),
          engine_(std::move(other.engine_))
    { other.engine_.reset(); }

    // Pattern 设置：从 Pattern 为 void 的管道移动（Sink 与运行时状态随之带过去）
    template <typename OtherPattern>
    requires (!std::same_as<OtherPattern, PatternT>)
    LoggerPipe(LoggerPipe<EngineConfig, OtherPattern, Sinks...>&& other) noexcept
        : sinks_(std::move(other.sinks_)),
          min_level_(other.min_level_),
          flush_on_(other.flush_on_),
          flush_every_(other.flush_every_),
          filters_(std::move(other.filters_)),
          error_handler_(std::move(other.error_handler_))
    {}

    // Sink 追加：从 Sink 少一个的管道移动 + 新 Sink
    template <typename... OtherSinks, typename NewSink>
    LoggerPipe(LoggerPipe<EngineConfig, PatternT, OtherSinks...>&& other, NewSink&& sink)
        : sinks_(std::tuple_cat(std::move(other.sinks_),
                                std::tuple<std::decay_t<NewSink>>(std::forward<NewSink>(sink)))),
          min_level_(other.min_level_),
          flush_on_(other.flush_on_),
          flush_every_(other.flush_every_),
          filters_(std::move(other.filters_)),
          error_handler_(std::move(other.error_handler_))
    {}

    // ===== 管道组合（仅右值：管道以链式临时对象构建）=====

    // | Pattern：设置 Pattern（缺省为 DefaultPattern，但只能设置一次）
    template <PatternType Pat>
    requires std::same_as<PatternT, void>
    auto operator|(Pat) &&
    { return LoggerPipe<EngineConfig, Pat, Sinks...>(std::move(*this)); }

    template <PatternType Pat>
    requires (!std::same_as<PatternT, void>)
    auto operator|(Pat) && = delete; // 编译错误：一条管道只能有一个 Pattern

    // | Sink：追加输出目标（多路扇出）
    template <Sink SinkT>
    auto operator|(SinkT&& sink) &&
    {
        return LoggerPipe<EngineConfig, PatternT, Sinks..., std::decay_t<SinkT>>(
            std::move(*this),
            std::forward<SinkT>(sink));
    }

    // | MinLevel：设置最低级别（就地修改，返回同一管道）
    auto operator|(MinLevel ml) &&
    {
        min_level_ = ml.level;
        return std::move(*this);
    }

    // | Filter：追加过滤谓词（就地修改，返回同一管道）
    auto operator|(Filter f) &&
    {
        filters_.push_back(std::move(f.predicate));
        return std::move(*this);
    }

    // | ManualPump：切换为手动驱动（仅异步引擎；返回新的管道类型）
    // 用法：async_logger<"app">() | ManualPump{} | MinimalPattern{} | sink;
    auto operator|(ManualPump) &&
    {
        static_assert(is_async_engine, "ManualPump 只对 async_logger 有意义");
        auto next = LoggerPipe<AsyncEngineConfig<EngineConfig::name,
                                                 EngineConfig::capacity,
                                                 EngineConfig::full_policy,
                                                 true>,
                               PatternT,
                               Sinks...>(std::move(*this));
        return next;
    }

    // | FlushOn：达到该级别的日志写入后立即 flush（就地修改）
    auto operator|(FlushOn f) &&
    {
        flush_on_ = f.threshold;
        if (engine_) { engine_->set_flush_on(flush_on_); }
        return std::move(*this);
    }

    // | FlushEvery：每写满 N 条 flush 一次（就地修改）
    auto operator|(FlushEvery f) &&
    {
        flush_every_ = f.count;
        if (engine_) { engine_->set_flush_every(flush_every_); }
        return std::move(*this);
    }

    // ===== 无宏接口（Logger CRTP 基类转发）=====
    template <LogLevel Level, typename... Args>
    void log_impl(std::source_location loc, std::string_view fmt, Args&&... args)
    {
        ensure_materialized();
        engine().template log_impl<Level>(loc, fmt, std::forward<Args>(args)...);
    }

    // ===== 宏接口入口（统一宏 log_dispatch 转发到引擎）=====
    template <LogLevel Level, typename... Args>
    void impl(SourceLocData loc_data, Args&&... args)
    {
        ensure_materialized();
        engine().template impl<Level>(loc_data, std::forward<Args>(args)...);
    }

    // 同步引擎的非拥有消息视图入口；仅同步引擎提供，调用方以类型检测决定是否使用
    template <LogLevel Level>
    void impl_view(SourceLocData loc_data, std::string_view msg)
    {
        ensure_materialized();
        engine().template impl_view<Level>(loc_data, msg);
    }

    // ===== 级别 + 过滤链检查（供 log_dispatch 在调用点格式化之前调用）=====
    template <LogLevel Level>
    bool should_log(std::string_view fmt, SourceLocData loc_data)
    {
        ensure_materialized();
        return engine().template should_log<Level>(fmt, loc_data);
    }

    /// 设置最低日志级别（物化前后均可调用）
    void set_level(LogLevel lvl)
    {
        min_level_ = lvl;
        if (engine_) { engine_->set_level(lvl); }
    }

    /// 设置自动刷新阈值（物化前后均可调用）
    void set_flush_on(std::optional<LogLevel> threshold)
    {
        flush_on_ = threshold;
        if (engine_) { engine_->set_flush_on(threshold); }
    }

    /// 设置按条数刷新（物化前后均可调用）
    void set_flush_every(std::size_t count)
    {
        flush_every_ = count;
        if (engine_) { engine_->set_flush_every(count); }
    }

    /// 设置错误处理回调（物化前后均可调用）
    void set_error_handler(ErrorHandler handler)
    {
        error_handler_ = handler;
        if (engine_) { engine_->set_error_handler(error_handler_); }
    }

    /// 刷新（异步引擎：阻塞等待后端消费完积压消息并刷新 Sink）
    void flush()
    {
        if (engine_) { engine_->flush(); }
    }

    /// 手动驱动模式下消费当前可见消息；后台模式返回 false
    bool poll()
    {
        if (!engine_) { return false; }
        return engine_->poll();
    }

private:
    // 析构路径专用：日志 I/O 失败不能从 noexcept 析构函数中传播出去。
    void flush_noexcept() noexcept
    {
        try { flush(); }
        catch (...) {}
    }

public:
    void ensure_materialized()
    {
        std::call_once(*once_flag_,
                       [this]()
                       {
                           constexpr bool manual = is_manual_pump_config_v<EngineConfig>;
                           if constexpr (manual)
                           {
                               if constexpr (sizeof...(Sinks) == 0)
                               {
                                   engine_.emplace(typename Engine::ManualPumpTag {});
                               }
                               else
                               {
                                   std::apply(
                                       [this](auto&&... s)
                                       {
                                           engine_.emplace(typename Engine::ManualPumpTag {},
                                                           std::move(s)...);
                                       },
                                       std::move(sinks_));
                               }
                           }
                           else if constexpr (sizeof...(Sinks) == 0)
                           {
                               engine_.emplace(); // 缺省 ConsoleSink（引擎默认构造）
                           }
                           else
                           {
                               std::apply([this](auto&&... s) { engine_.emplace(std::move(s)...); },
                                          std::move(sinks_));
                           }
                           engine_->set_level(min_level_);
                           if (flush_on_) { engine_->set_flush_on(flush_on_); }
                           if (flush_every_ != 0) { engine_->set_flush_every(flush_every_); }
                           if (!filters_.empty()) { engine_->set_filters(std::move(filters_)); }
                           if (error_handler_) { engine_->set_error_handler(error_handler_); }
                       });
    }

    Engine& engine() noexcept { return *engine_; }

    std::tuple<Sinks...> sinks_ {};
    LogLevel min_level_ = LogLevel::info;
    std::optional<LogLevel> flush_on_;
    std::size_t flush_every_ = 0;
    std::vector<FilterFn> filters_;
    ErrorHandler error_handler_;
    std::shared_ptr<std::once_flag> once_flag_ = std::make_shared<std::once_flag>();
    std::optional<Engine> engine_;
};

// 管道头部工厂（零命名空间；裸 sync() 与 POSIX <unistd.h> 的 void sync(void) 冲突，故用全名）
//
//   sync_logger()                                默认：ThreadSafe::True，名 "default"
//   sync_logger<ThreadSafe::False, "app">()      单线程 + 名字
//   async_logger()                               默认：256KB 缓冲，名 "default"
//   async_logger<"app", 512 * 1024>()            名字 + 缓冲区容量
template <ThreadSafe ThreadSafety = ThreadSafe::True, StringLiteral Name = "default">
auto sync_logger()
{ return LoggerPipe<SyncEngineConfig<ThreadSafety, Name>, void> {}; }

//   async_logger<"app", 512*1024, QueueFullPolicy::Block>()   队列满时等待而非丢弃
//
template <StringLiteral Name = "default",
          std::size_t BufferCapacity = 256 * 1024,
          QueueFullPolicy FullPolicy = QueueFullPolicy::Drop>
auto async_logger()
{ return LoggerPipe<AsyncEngineConfig<Name, BufferCapacity, FullPolicy>, void> {}; }

// ==========================================
// 显式共享后端
//
// 动机（实测）：每个 AsyncLogger 独占一个 backend 线程。进程内 logger 增多时，
// N 个后台线程与业务线程争抢 CPU——同一份 10k 消息量，2 个 logger 生产耗时 3.8ms，
// 3 个升到 8–10ms。
//
// 本组件让多个 logger 共用一个 backend 线程。它是**显式**的：不改变
// “每 logger 一个 backend” 的默认行为，由使用者主动选择。
//
// 用法：
//   // 1. 创建共享后端（持有 Sink 与线程）
//   auto backend = ink_log::make_backend<SinkList<FileSink>>(FileSink{"/tmp/app.log"});
//
//   // 2. 基于它创建多个 logger（Pattern/名字可各不相同）
//   auto db   = ink_log::shared_logger<"db">(backend)   | MinimalPattern{};
//   auto http = ink_log::shared_logger<"http">(backend) | MinimalPattern{};
//
// 生命周期契约：
//   - backend 必须比所有使用它的 logger 活得久。
//   - logger 只持有 Core 的 weak 语义（shared_ptr 但 owns_core=false），
//     不负责停止线程，也不在析构时排空；排空由 backend.flush() 或
//     backend 析构负责。
// ==========================================

#include <memory>
#include <utility>

namespace ink_log {

template <typename SinksType = DefaultSinks>
class SharedBackend
{
public:
    using Core = AsyncLoggerCore<SinksType>;

    // 默认构造：Sink 默认初始化。
    // Step 06A：共享后端初始不采集共享时间，由注入的 AsyncLogger 按 PatternRequirements
    // 通过 require_shared_time_if_needed 升级为 true（混合 Pattern 时保守采集）。
    SharedBackend() : core_(std::make_shared<Core>())
    {
        core_->set_shared_time_required(false);
        core_->start();
    }

    explicit SharedBackend(typename Core::BackendConfig config)
        : core_(std::make_shared<Core>())
    {
        core_->set_shared_time_required(false);
        core_->start(config);
    }

    // 传入 Sink 值
    template <typename... Args>
    requires (sizeof...(Args) == std::tuple_size_v<SinkTuple_t<SinksType>>) &&
             (sizeof...(Args) > 0)
    explicit SharedBackend(Args&&... args)
        : core_(std::make_shared<Core>(std::forward<Args>(args)...))
    {
        core_->set_shared_time_required(false);
        core_->start();
    }

    // Sink 值 + 配置
    template <typename... Args>
    requires (sizeof...(Args) == std::tuple_size_v<SinkTuple_t<SinksType>>) &&
             (sizeof...(Args) > 0)
    SharedBackend(typename Core::BackendConfig config, Args&&... args)
        : core_(std::make_shared<Core>(std::forward<Args>(args)...))
    {
        core_->set_shared_time_required(false);
        core_->start(config);
    }

    SharedBackend(const SharedBackend&) = delete;
    SharedBackend& operator=(const SharedBackend&) = delete;

    ~SharedBackend()
    {
        // 独占持有（没有其他 logger 引用）时才排空；Core 的析构会 stop()
        if (core_ && core_.use_count() == 1)
        {
            try
            {
                core_->flush_async();
            }
            catch (...)
            {}
        }
    }

    // 供 logger 注入
    [[nodiscard]] std::shared_ptr<Core> core() const noexcept { return core_; }

    /// 排空所有已提交消息并刷新 Sink
    void flush()
    {
        if (!core_) { return; }

        if (core_->is_manual_pump())
        {
            while (core_->poll()) {}
            core_->flush_sinks_now();
            return;
        }
        core_->flush_async();
    }

    /// 手动驱动模式下消费当前可见消息
    bool poll()
    {
        if (!core_) { return false; }
        return core_->poll();
    }

private:
    std::shared_ptr<Core> core_;
};

template <typename SinksType = DefaultSinks, typename... Args>
[[nodiscard]] SharedBackend<SinksType> make_backend(Args&&... args)
{
    return SharedBackend<SinksType> {std::forward<Args>(args)...};
}

} // namespace ink_log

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

#ifndef INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE
    #define INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE 1
#endif

// ==========================================
// Step 07A：公开 Runtime / Logger / Sink 配置入口
//
// 设计约束：
// - 复用 AsyncLoggerCore/SyncLogger/AsyncLogger/SPSC/flush/stop 与 RuntimeSinkAdapter；
// - Runtime 拥有 Backend、Sink 与不可变 DispatchPlan，Logger 是轻量共享句柄；
// - 运行中不支持增删 Sink；配置对象为拥有型值类型；
// - 旧 sync_logger<> / async_logger<> / LoggerPipe / FormattedMsg 路径保持不变。
// ==========================================

#include <atomic>
#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <format>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#if defined(__GNUC__) || defined(__clang__)
    #define INK_LOG_PUBLIC_ALWAYS_INLINE __attribute__((always_inline))
    #define INK_LOG_PUBLIC_NOINLINE __attribute__((noinline))
#else
    #define INK_LOG_PUBLIC_ALWAYS_INLINE
    #define INK_LOG_PUBLIC_NOINLINE
#endif

namespace ink_log
{

using RuntimeSink = ::RuntimeSink;
using JsonMetadataMode = ::JsonMetadataMode;

enum class Overflow
{
    drop,
    block,
};

enum class Polling
{
    balanced,
    low_latency,
    power_saving,
};

enum class PatternPreset
{
    default_pattern,
    minimal_pattern,
};

struct SyncOptions
{
    LogLevel level = LogLevel::info;
    PatternPreset pattern = PatternPreset::default_pattern;
};

struct AsyncOptions
{
    std::size_t queue_capacity = 256 * 1024;
    Overflow overflow = Overflow::drop;
    Polling polling = Polling::balanced;
    LogLevel level = LogLevel::info;
    PatternPreset pattern = PatternPreset::default_pattern;
    bool manual_pump = false;
};

using RuntimeOptions = AsyncOptions;

// Sink 配置是拥有型值类型：
// - 复制共享同一底层 Sink 实例（不复制 Sink 对象、不引用临时对象）；
// - 移动后源配置为空（empty()==true），空配置不能用于 Runtime 绑定；
// - 同一个 RuntimeSink 实例在配置阶段至多绑定一个 Runtime（跨 Runtime 绑定抛 LogError），
//   从而避免非线程安全自定义 Sink 被多个后端隐式并发调用。
class SinkConfig
{
public:
    explicit SinkConfig(std::shared_ptr<::RuntimeSink> sink) : sink_(std::move(sink))
    {
        if (!sink_) { throw LogError {"SinkConfig: sink must not be null"}; }
    }

    SinkConfig(const SinkConfig&) = default;
    SinkConfig& operator=(const SinkConfig&) = default;
    SinkConfig(SinkConfig&&) noexcept = default;
    SinkConfig& operator=(SinkConfig&&) noexcept = default;

    [[nodiscard]] const std::shared_ptr<::RuntimeSink>& sink() const noexcept { return sink_; }
    [[nodiscard]] bool empty() const noexcept { return sink_ == nullptr; }
    explicit operator bool() const noexcept { return !empty(); }

private:
    std::shared_ptr<::RuntimeSink> sink_;
};

} // namespace ink_log

namespace ink_log::detail
{

// 运行时 Sink 集合与不可变计划；公开 RuntimeState 同时持有它和引擎。
struct PublicDispatchState
{
    std::vector<std::shared_ptr<::RuntimeSink>> sinks;
    DispatchPlan plan {};
    bool configured = false;

    PublicDispatchState() = default;
    PublicDispatchState(const PublicDispatchState&) = delete;
    PublicDispatchState& operator=(const PublicDispatchState&) = delete;
    PublicDispatchState(PublicDispatchState&&) = delete;
    PublicDispatchState& operator=(PublicDispatchState&&) = delete;

    ~PublicDispatchState() = default;

    // 配置阶段一次性事务：
    // 1) 校验空配置/同 Runtime 重复 Sink；
    // 2) 每个 RuntimeSink 以单次 atomic CAS 声明独占绑定（失败则全部回滚）；
    // 3) requirements() 仅在此处由 make_dispatch_plan 调用一次；
    // 4) 任一失败都不留下 plan/绑定/线程。
    void configure(PatternPreset preset, std::vector<SinkConfig> configs)
    {
        if (configured)
        {
            throw LogError {"Runtime: dispatch plan is immutable and already configured"};
        }
        std::vector<std::shared_ptr<::RuntimeSink>> new_sinks;
        std::vector<::RuntimeSink*> ptrs;
        std::vector<::RuntimeSink*> claimed;
        new_sinks.reserve(configs.size());
        ptrs.reserve(configs.size());
        try
        {
            for (auto& cfg : configs)
            {
                const auto& holder = cfg.sink();
                if (!holder) { throw LogError {"Runtime: SinkConfig is empty (moved-from)"}; }
                for (const auto& existing : new_sinks)
                {
                    if (existing.get() == holder.get())
                    {
                        throw LogError {
                            "Runtime: duplicate RuntimeSink instance in the same Runtime"};
                    }
                }
                auto* raw = holder.get();
                if (!raw->claim_owner(this))
                {
                    if (raw->owned_by(this))
                    {
                        throw LogError {
                            "Runtime: duplicate RuntimeSink instance in the same Runtime"};
                    }
                    throw LogError {
                        "Runtime: RuntimeSink instance is already bound to another Runtime"};
                }
                claimed.push_back(raw);
                new_sinks.push_back(holder);
                ptrs.push_back(raw);
            }
            DispatchPlan new_plan;
            if (preset == PatternPreset::minimal_pattern)
            {
                new_plan = make_dispatch_plan<MinimalPattern>(ptrs);
            }
            else
            {
                new_plan = make_dispatch_plan<DefaultPattern>(ptrs);
            }
            plan = std::move(new_plan);
            sinks = std::move(new_sinks);
            configured = true;
            claimed.clear();
        }
        catch (...)
        {
            for (auto* raw : claimed) { raw->release_owner(this); }
            throw;
        }
    }

    // 仅在 RuntimeState 构造失败（engine 启动/分配异常）时回滚；正常 RuntimeState 销毁
    // 不解除 RuntimeSink 的归属关系，保证同一 Sink 实例终身只归属一个 Runtime。
    void release_all_bindings() noexcept
    {
        for (auto& sink : sinks)
        {
            if (sink) { sink->release_owner(this); }
        }
        sinks.clear();
        plan = DispatchPlan {};
        configured = false;
    }
};

// 引擎的固定桥接 Sink：编译期 SinkList 仍走既有引擎，桥接内部按不可变计划
// 调用公开/旧 RuntimeSink；raw 与 rendered 分成两个桥接入口共享同一计划。
template <bool WithProducerMeta>
struct PublicRawBridge
{
    PublicDispatchState* state = nullptr;

    void write_record(const LogRecordView& record, const ErrorHandler& handler)
    {
        if (state != nullptr && state->plan.runtime_flags.has_raw_sinks)
        {
            dispatch_runtime_plan_raw(state->plan, record, handler);
        }
    }

    // 保持旧 Sink 概念兼容（实际路径优先调用 write_record）。
    void write(const FormattedMsg&, const ErrorHandler&) {}
    void flush(const ErrorHandler&) noexcept {}
    void sync(const ErrorHandler&) noexcept {}
};

template <bool WithProducerMeta>
struct PublicLineBridge
{
    PublicDispatchState* state = nullptr;

    void write_line(const RenderedLine& line, const ErrorHandler& handler)
    {
        if (state != nullptr && state->plan.runtime_flags.has_rendered_sinks)
        {
            dispatch_runtime_plan_rendered(state->plan, line, handler);
        }
    }

    void write(const FormattedMsg& msg, const ErrorHandler& handler)
    { write_line(make_rendered_line(msg), handler); }

    // 保持 raw-only/rendered-only/mixed 在 24 变体旧路径下的 flush/sync 调用语义：
    // 仅存在 rendered Sink 的旧组合通过 PublicLineBridge 调用计划 flush/sync；
    // Universal 混合桥接中的 raw-only plan 不额外触发 Sink flush/sync。
    void flush(const ErrorHandler& handler) noexcept
    {
        if (state != nullptr && state->plan.runtime_flags.has_rendered_sinks)
        {
            flush_runtime_plan(state->plan, handler);
        }
    }

    void sync(const ErrorHandler& handler) noexcept
    {
        if (state != nullptr && state->plan.runtime_flags.has_rendered_sinks)
        {
            sync_runtime_plan(state->plan, handler);
        }
    }
};

// 拥有型旧 Sink 适配器：把旧 Sink concept 接到 RuntimeSink 虚接口。
template <typename SinkType>
class OwningRuntimeSink final : public ::RuntimeSink
{
public:
    template <typename... Args>
    explicit OwningRuntimeSink(Args&&... args) : sink_(std::forward<Args>(args)...), adapter_(sink_)
    {}

    [[nodiscard]] SinkRequirements requirements() const noexcept override
    { return adapter_.requirements(); }

    void write_record(const LogRecordView& record, const ErrorHandler& handler) noexcept override
    { adapter_.write_record(record, handler); }

    void write_line(const RenderedLine& line, const ErrorHandler& handler) noexcept override
    { adapter_.write_line(line, handler); }

    void flush(const ErrorHandler& handler) noexcept override { adapter_.flush(handler); }
    void sync(const ErrorHandler& handler) noexcept override { adapter_.sync(handler); }

private:
    SinkType sink_;
    RuntimeSinkAdapter<SinkType> adapter_;
};

template <typename SinkType, typename... Args>
std::shared_ptr<::RuntimeSink> make_owned_legacy_sink(Args&&... args)
{ return std::make_shared<OwningRuntimeSink<SinkType>>(std::forward<Args>(args)...); }

} // namespace ink_log::detail

// 公开桥接 Sink 的编译期需求：只用单一 SinkRequirementsTrait 来源决定生产者帧布局。
template <>
struct SinkRequirementsTrait<ink_log::detail::PublicRawBridge<false>>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = field_bit(LogField::message),
        .mode = SinkMode::raw_record,
        .time_source = TimeSource::none,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

template <>
struct SinkRequirementsTrait<ink_log::detail::PublicRawBridge<true>>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = field_bit(LogField::time) | field_bit(LogField::message) |
                  field_bit(LogField::thread_name) | field_bit(LogField::thread_id),
        .mode = SinkMode::raw_record,
        .time_source = TimeSource::event_time,
        .needs_producer_event_time = true,
        .needs_producer_thread = true,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

template <>
struct SinkRequirementsTrait<ink_log::detail::PublicLineBridge<false>>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = true,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

template <>
struct SinkRequirementsTrait<ink_log::detail::PublicLineBridge<true>>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_producer_event_time = true,
        .needs_producer_thread = true,
        .needs_multiline_metadata = true,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

namespace ink_log
{

// ===== Sink 工厂 =====
inline SinkConfig console(ConsoleSink::ColorMode mode = ConsoleSink::ColorMode::Auto,
                          ConsoleSink::ColorStyle style = ConsoleSink::ColorStyle::HeaderOnly)
{ return SinkConfig {detail::make_owned_legacy_sink<ConsoleSink>(mode, style)}; }

inline SinkConfig file(const char* path, FileSink::Mode mode = FileSink::Mode::Append)
{ return SinkConfig {detail::make_owned_legacy_sink<FileSink>(path, mode)}; }

inline SinkConfig file(const std::filesystem::path& path,
                       FileSink::Mode mode = FileSink::Mode::Append)
{ return SinkConfig {detail::make_owned_legacy_sink<FileSink>(path, mode)}; }

inline SinkConfig file(const std::string& path, FileSink::Mode mode = FileSink::Mode::Append)
{ return file(path.c_str(), mode); }

inline SinkConfig rotating_file(const char* path,
                                RotatingFileSink::Config config = RotatingFileSink::Config {})
{ return SinkConfig {detail::make_owned_legacy_sink<RotatingFileSink>(path, config)}; }

inline SinkConfig rotating_file(const std::filesystem::path& path,
                                RotatingFileSink::Config config = RotatingFileSink::Config {})
{ return SinkConfig {detail::make_owned_legacy_sink<RotatingFileSink>(path, config)}; }

inline SinkConfig json(const char* path, JsonSink::Mode mode = JsonSink::Mode::Append)
{ return SinkConfig {detail::make_owned_legacy_sink<JsonSink>(path, mode)}; }

inline SinkConfig json_event(const char* path,
                             JsonEventSink::Mode mode = JsonEventSink::Mode::Append)
{ return SinkConfig {detail::make_owned_legacy_sink<JsonEventSink>(path, mode)}; }

// 旧 Sink concept 通过 RuntimeSinkAdapter 接入公开 API。
template <typename SinkType>
requires Sink<std::decay_t<SinkType>>
SinkConfig sink(SinkType&& legacy_sink)
{
    using SinkT = std::decay_t<SinkType>;
    return SinkConfig {detail::make_owned_legacy_sink<SinkT>(std::forward<SinkType>(legacy_sink))};
}

// 自定义 RuntimeSink 直接接入并共享所有权。
template <typename SinkType>
requires std::derived_from<SinkType, ::RuntimeSink>
SinkConfig runtime_sink(std::shared_ptr<SinkType> sink)
{ return SinkConfig {std::static_pointer_cast<::RuntimeSink>(std::move(sink))}; }

} // namespace ink_log

namespace ink_log::detail
{

enum class PublicSinkCombo
{
    raw_only,
    rendered_only,
    mixed,
};

using RawPlainRuntimeSinks = SinkList<PublicRawBridge<false>>;
using RawMetaRuntimeSinks = SinkList<PublicRawBridge<true>>;
using RenderedPlainRuntimeSinks = SinkList<PublicLineBridge<false>>;
using RenderedMetaRuntimeSinks = SinkList<PublicLineBridge<true>>;
using MixedPlainRuntimeSinks = SinkList<PublicRawBridge<false>, PublicLineBridge<false>>;
using MixedMetaRuntimeSinks = SinkList<PublicRawBridge<true>, PublicLineBridge<false>>;

#if INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE
// Universal Public Bridge：所有公开 Sink 组合共用 mixed(raw+rendered) 桥接集，
// 实际 raw/rendered/raw-only skip 由配置期 DispatchPlan 的不可变 RuntimeDispatchFlags 决定。
template <PublicSinkCombo Combo, bool WithMeta>
struct PublicSinksFor
{
    using type = std::conditional_t<WithMeta, MixedMetaRuntimeSinks, MixedPlainRuntimeSinks>;
};
#else
template <PublicSinkCombo Combo, bool WithMeta>
struct PublicSinksFor;

template <>
struct PublicSinksFor<PublicSinkCombo::raw_only, false>
{
    using type = RawPlainRuntimeSinks;
};
template <>
struct PublicSinksFor<PublicSinkCombo::raw_only, true>
{
    using type = RawMetaRuntimeSinks;
};
template <>
struct PublicSinksFor<PublicSinkCombo::rendered_only, false>
{
    using type = RenderedPlainRuntimeSinks;
};
template <>
struct PublicSinksFor<PublicSinkCombo::rendered_only, true>
{
    using type = RenderedMetaRuntimeSinks;
};
template <>
struct PublicSinksFor<PublicSinkCombo::mixed, false>
{
    using type = MixedPlainRuntimeSinks;
};
template <>
struct PublicSinksFor<PublicSinkCombo::mixed, true>
{
    using type = MixedMetaRuntimeSinks;
};
#endif

} // namespace ink_log::detail

#if INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE
// Universal 引擎从已配置完成的不可变 DispatchPlan 初始化运行时标志；
// 热路径不查询 requirements()、不遍历 Sink 列表判断组合。
template <>
struct SinkListRuntimePlanAware<ink_log::detail::MixedPlainRuntimeSinks> : std::true_type
{
    static RuntimeDispatchFlags flags_from_sinks(
        const SinkTuple_t<ink_log::detail::MixedPlainRuntimeSinks>& sinks) noexcept
    {
        const auto* state = std::get<0>(sinks).state;
        return state != nullptr ? state->plan.runtime_flags : RuntimeDispatchFlags {};
    }
};

template <>
struct SinkListRuntimePlanAware<ink_log::detail::MixedMetaRuntimeSinks> : std::true_type
{
    static RuntimeDispatchFlags flags_from_sinks(
        const SinkTuple_t<ink_log::detail::MixedMetaRuntimeSinks>& sinks) noexcept
    {
        const auto* state = std::get<0>(sinks).state;
        return state != nullptr ? state->plan.runtime_flags : RuntimeDispatchFlags {};
    }
};
#endif

namespace ink_log::detail
{

template <typename SinkListType>
struct BridgeArgsFor;
template <typename... BridgeTypes>
struct BridgeArgsFor<SinkList<BridgeTypes...>>
{
    static std::tuple<BridgeTypes...> make(PublicDispatchState* dispatch)
    { return std::tuple<BridgeTypes...> {BridgeTypes {dispatch}...}; }
};

template <typename PatternType, bool WithMeta, PublicSinkCombo Combo>
using AsyncPublicEngine = AsyncLogger<PatternType,
                                      typename PublicSinksFor<Combo, WithMeta>::type,
                                      "runtime",
                                      256 * 1024,
                                      QueueFullPolicy::Drop,
                                      true>;

template <typename PatternType, bool WithMeta, PublicSinkCombo Combo>
using SyncPublicEngine = SyncLogger<PatternType,
                                    typename PublicSinksFor<Combo, WithMeta>::type,
                                    ThreadSafe::True,
                                    "runtime">;

template <bool WithMeta>
using PublicRawBridgeT = PublicRawBridge<WithMeta>;
using PublicLineBridgeT = PublicLineBridge<false>;

template <typename EngineType>
using EnginePtr = std::unique_ptr<EngineType>;

#if INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE
// 24 -> 8：仅保留 Pattern(Default/Minimal) × sync/async × producer metadata on/off。
// Sink 组合由 DispatchPlan 的不可变 RuntimeDispatchFlags 决定，不再实例化引擎组合。
using EngineVariant = std::variant<
    EnginePtr<AsyncPublicEngine<DefaultPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<AsyncPublicEngine<DefaultPattern, true, PublicSinkCombo::mixed>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, true, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, true, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, true, PublicSinkCombo::mixed>>>;

static_assert(std::variant_size_v<EngineVariant> == 8);
#else
using EngineVariant = std::variant<
    EnginePtr<AsyncPublicEngine<DefaultPattern, false, PublicSinkCombo::raw_only>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, false, PublicSinkCombo::raw_only>>,
    EnginePtr<AsyncPublicEngine<DefaultPattern, true, PublicSinkCombo::raw_only>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, true, PublicSinkCombo::raw_only>>,
    EnginePtr<AsyncPublicEngine<DefaultPattern, false, PublicSinkCombo::rendered_only>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, false, PublicSinkCombo::rendered_only>>,
    EnginePtr<AsyncPublicEngine<DefaultPattern, true, PublicSinkCombo::rendered_only>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, true, PublicSinkCombo::rendered_only>>,
    EnginePtr<AsyncPublicEngine<DefaultPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<AsyncPublicEngine<DefaultPattern, true, PublicSinkCombo::mixed>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, true, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, false, PublicSinkCombo::raw_only>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, false, PublicSinkCombo::raw_only>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, true, PublicSinkCombo::raw_only>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, true, PublicSinkCombo::raw_only>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, false, PublicSinkCombo::rendered_only>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, false, PublicSinkCombo::rendered_only>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, true, PublicSinkCombo::rendered_only>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, true, PublicSinkCombo::rendered_only>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, true, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, true, PublicSinkCombo::mixed>>>;

static_assert(std::variant_size_v<EngineVariant> == 24);
#endif
static_assert(!SinkListRequirementsTrait<RawPlainRuntimeSinks>::value.needs_rendered_text);
static_assert(SinkListRequirementsTrait<RawPlainRuntimeSinks>::value.needs_raw_record);
static_assert(SinkListRequirementsTrait<RenderedPlainRuntimeSinks>::value.needs_rendered_text);
static_assert(!SinkListRequirementsTrait<RenderedPlainRuntimeSinks>::value.needs_raw_record);
static_assert(SinkListRequirementsTrait<MixedPlainRuntimeSinks>::value.needs_rendered_text);
static_assert(SinkListRequirementsTrait<MixedPlainRuntimeSinks>::value.needs_raw_record);
static_assert(!SinkListProducerMetadataTrait<RawPlainRuntimeSinks>::needs_any_metadata);
static_assert(SinkListProducerMetadataTrait<RawMetaRuntimeSinks>::needs_event_time);
static_assert(SinkListProducerMetadataTrait<RawMetaRuntimeSinks>::needs_producer_thread);
static_assert(!SinkListProducerMetadataTrait<RenderedPlainRuntimeSinks>::needs_any_metadata);
static_assert(SinkListProducerMetadataTrait<RenderedMetaRuntimeSinks>::needs_event_time);
static_assert(SinkListProducerMetadataTrait<RenderedMetaRuntimeSinks>::needs_producer_thread);
static_assert(!SinkListProducerMetadataTrait<MixedPlainRuntimeSinks>::needs_any_metadata);
static_assert(SinkListProducerMetadataTrait<MixedMetaRuntimeSinks>::needs_event_time);
static_assert(SinkListProducerMetadataTrait<MixedMetaRuntimeSinks>::needs_producer_thread);
static_assert(sink_list_uses_raw_record_v<RawPlainRuntimeSinks>);
static_assert(!sink_list_uses_raw_record_v<RenderedPlainRuntimeSinks>);
static_assert(sink_list_uses_raw_record_v<MixedPlainRuntimeSinks>);
static_assert(!sink_list_uses_rendered_line_v<RawPlainRuntimeSinks>);
static_assert(sink_list_uses_rendered_line_v<RenderedPlainRuntimeSinks>);
static_assert(sink_list_uses_rendered_line_v<MixedPlainRuntimeSinks>);

// 同步宏路径：保留编译期格式串与栈上格式化，先 should_log 再格式化（不产生临时 string/分配）。
template <LogLevel Level, typename EngineType, typename... Args>
void public_sync_macro_format(EngineType& engine,
                              SourceLocData loc,
                              std::format_string<Args...> fmt,
                              Args&&... args)
{
    if (!engine.template should_log<Level>(fmt.get(), loc)) { return; }
    constexpr std::size_t capacity = FormattedMsg::BUFFER_SIZE;
    char stack_buf[capacity];
    const auto result = std::format_to_n(stack_buf,
                                         static_cast<std::ptrdiff_t>(capacity),
                                         fmt,
                                         std::forward<Args>(args)...);
    if (result.size <= static_cast<std::ptrdiff_t>(capacity))
    {
        engine.template impl_view<Level>(loc,
                                         std::string_view {stack_buf,
                                                           static_cast<std::size_t>(result.size)});
    }
    else
    {
        engine.template impl_view<Level>(loc, std::format(fmt, std::forward<Args>(args)...));
    }
}

// 单个引擎分支的重逻辑放在 out-of-line helper：Logger/Runtime 的访问器保持极小，
// 避免每个调用点内联 8 个引擎分支造成热循环代码膨胀；helper 不含虚调用/分配。
template <LogLevel Level, typename EngineType, typename... Args>
INK_LOG_PUBLIC_NOINLINE void public_engine_macro(EngineType& engine,
                                                 SourceLocData loc,
                                                 std::format_string<Args...> fmt,
                                                 Args&&... args)
{
    if constexpr (EngineType::is_async_engine)
    {
        engine.template impl<Level>(loc, fmt.get(), std::forward<Args>(args)...);
    }
    else
    {
        public_sync_macro_format<Level>(engine, loc, fmt, std::forward<Args>(args)...);
    }
}

template <LogLevel Level, typename EngineType, typename... Args>
void public_sync_runtime_impl(EngineType& engine,
                              SourceLocData loc,
                              std::string_view fmt,
                              Args&&... args)
{
    if (!engine.template should_log<Level>(fmt, loc)) { return; }
    char stack_buf[FormattedMsg::BUFFER_SIZE];
    ink_log_detail::BoundedCharOutput out {stack_buf, sizeof(stack_buf)};
    const auto result = std::vformat_to(out, fmt, std::make_format_args(args...));
    if (result.total <= sizeof(stack_buf))
    {
        engine.template impl_view<Level>(loc,
                                         std::string_view {stack_buf,
                                                           static_cast<std::size_t>(result.total)});
    }
    else
    {
        engine.template impl_view<Level>(loc, std::vformat(fmt, std::make_format_args(args...)));
    }
}

// 配置期引擎构造：复用 AsyncLogger/SyncLogger 现有构造函数与 Core 生命周期。
template <typename PatternType, bool WithMeta, PublicSinkCombo Combo>
std::unique_ptr<AsyncPublicEngine<PatternType, WithMeta, Combo>> make_async_public_engine(
    PublicDispatchState* dispatch,
    const AsyncOptions& options)
{
    using Engine = AsyncPublicEngine<PatternType, WithMeta, Combo>;
    using Sinks = typename PublicSinksFor<Combo, WithMeta>::type;
    auto bridge_args = BridgeArgsFor<Sinks>::make(dispatch);
    std::unique_ptr<Engine> engine;
    if (options.manual_pump)
    {
        engine = std::apply(
            [&](auto&... bridges)
            { return std::make_unique<Engine>(typename Engine::ManualPumpTag {}, bridges...); },
            bridge_args);
    }
    else
    {
        engine = std::apply([&](auto&... bridges) { return std::make_unique<Engine>(bridges...); },
                            bridge_args);
    }
    engine->set_runtime_queue_config(options.queue_capacity,
                                     options.overflow == Overflow::block ? QueueFullPolicy::Block
                                                                         : QueueFullPolicy::Drop);
    engine->set_level(options.level);
    return engine;
}

template <typename PatternType, bool WithMeta, PublicSinkCombo Combo>
std::unique_ptr<SyncPublicEngine<PatternType, WithMeta, Combo>> make_sync_public_engine(
    PublicDispatchState* dispatch,
    const SyncOptions& options)
{
    using Engine = SyncPublicEngine<PatternType, WithMeta, Combo>;
    using Sinks = typename PublicSinksFor<Combo, WithMeta>::type;
    auto bridge_args = BridgeArgsFor<Sinks>::make(dispatch);
    auto engine = std::apply([&](auto&... bridges) { return std::make_unique<Engine>(bridges...); },
                             bridge_args);
    engine->set_level(options.level);
    return engine;
}

class RuntimeState
{
public:
    RuntimeState(AsyncOptions options, std::vector<SinkConfig> configs)
        : async_(true), queue_capacity_(options.queue_capacity), overflow_(options.overflow)
    {
        try
        {
            validate_async(options);
            if (configs.empty()) { configs.push_back(ink_log::console()); }
            dispatch_.configure(options.pattern, std::move(configs));
            const bool with_meta =
                dispatch_.plan.needs_event_metadata || dispatch_.plan.needs_producer_thread;
            const PublicSinkCombo combo = select_combo(dispatch_.plan);
            if (options.pattern == PatternPreset::minimal_pattern)
            {
                build_async<MinimalPattern>(options, with_meta, combo);
            }
            else
            {
                build_async<DefaultPattern>(options, with_meta, combo);
            }
        }
        catch (...)
        {
            dispatch_.release_all_bindings();
            throw;
        }
    }

    RuntimeState(SyncOptions options, std::vector<SinkConfig> configs) : async_(false)
    {
        try
        {
            if (configs.empty()) { configs.push_back(ink_log::console()); }
            dispatch_.configure(options.pattern, std::move(configs));
            const bool with_meta =
                dispatch_.plan.needs_event_metadata || dispatch_.plan.needs_producer_thread;
            const PublicSinkCombo combo = select_combo(dispatch_.plan);
            if (options.pattern == PatternPreset::minimal_pattern)
            {
                build_sync<MinimalPattern>(options, with_meta, combo);
            }
            else
            {
                build_sync<DefaultPattern>(options, with_meta, combo);
            }
        }
        catch (...)
        {
            dispatch_.release_all_bindings();
            throw;
        }
    }

    RuntimeState(const RuntimeState&) = delete;
    RuntimeState& operator=(const RuntimeState&) = delete;

    ~RuntimeState() { stop(); }

    [[nodiscard]] bool is_async() const noexcept { return async_; }
    [[nodiscard]] bool accepting() const noexcept
    { return accepting_.load(std::memory_order_acquire); }
    [[nodiscard]] std::size_t queue_capacity() const noexcept { return queue_capacity_; }

    void stop() noexcept
    {
        std::unique_lock lk(stop_mutex_);
        if (stop_completed_) { return; }
        if (stopping_)
        {
            stop_cv_.wait(lk, [this] { return stop_completed_; });
            return;
        }
        stopping_ = true;
        accepting_.store(false, std::memory_order_release);
        lk.unlock();
        try
        {
            std::visit(
                [](auto& ptr)
                {
                    if (ptr) { ptr->stop(); }
                },
                engine_);
        }
        catch (...)
        {}
        lk.lock();
        stop_completed_ = true;
        stopping_ = false;
        lk.unlock();
        stop_cv_.notify_all();
    }

    void flush()
    {
        std::visit(
            [](auto& ptr)
            {
                if (ptr) { ptr->flush(); }
            },
            engine_);
    }

    void sync()
    {
        std::visit(
            [](auto& ptr)
            {
                if (ptr) { ptr->sync(); }
            },
            engine_);
    }

    bool poll()
    {
        return std::visit(
            [](auto& ptr) -> bool
            {
                if (!ptr) { return false; }
                using EngineType = std::remove_cvref_t<decltype(*ptr)>;
                if constexpr (EngineType::is_async_engine) { return ptr->poll(); }
                else
                {
                    return false;
                }
            },
            engine_);
    }

    void set_level(LogLevel level)
    {
        std::visit(
            [&](auto& ptr)
            {
                if (ptr) { ptr->set_level(level); }
            },
            engine_);
    }

    void set_flush_on(std::optional<LogLevel> threshold)
    {
        std::visit(
            [&](auto& ptr)
            {
                if (ptr) { ptr->set_flush_on(threshold); }
            },
            engine_);
    }

    void set_flush_every(std::size_t count)
    {
        std::visit(
            [&](auto& ptr)
            {
                if (ptr) { ptr->set_flush_every(count); }
            },
            engine_);
    }

    void set_filters(std::vector<FilterFn> filters)
    {
        std::visit(
            [&](auto& ptr)
            {
                if (ptr) { ptr->set_filters(std::move(filters)); }
            },
            engine_);
    }

    void set_error_handler(ErrorHandler handler)
    {
        std::visit(
            [&](auto& ptr)
            {
                if (ptr) { ptr->set_error_handler(std::move(handler)); }
            },
            engine_);
    }

    template <LogLevel Level>
    bool should_log(std::string_view fmt, SourceLocData loc) const
    {
        if (!accepting()) { return false; }
        return std::visit(
            [&](const auto& ptr) -> bool
            {
                if (!ptr) { return false; }
                return ptr->template should_log<Level>(fmt, loc);
            },
            engine_);
    }

    template <LogLevel Level, typename... Args>
    INK_LOG_PUBLIC_ALWAYS_INLINE void impl(SourceLocData loc, std::string_view fmt, Args&&... args)
    {
        if (!accepting()) { return; }
        std::visit(
            [&](auto& ptr)
            {
                if (!ptr) { return; }
                using EngineType = std::remove_cvref_t<decltype(*ptr)>;
                if constexpr (EngineType::is_async_engine)
                {
                    ptr->template impl<Level>(loc, fmt, std::forward<Args>(args)...);
                }
                else
                {
                    public_sync_runtime_impl<Level>(*ptr, loc, fmt, std::forward<Args>(args)...);
                }
            },
            engine_);
    }

    template <LogLevel Level, typename... Args>
    INK_LOG_PUBLIC_ALWAYS_INLINE void log_macro(SourceLocData loc,
                                                std::format_string<Args...> fmt,
                                                Args&&... args)
    {
        if (!accepting()) { return; }
        std::visit(
            [&](auto& ptr)
            {
                if (ptr)
                {
                    public_engine_macro<Level>(*ptr, loc, fmt, std::forward<Args>(args)...);
                }
            },
            engine_);
    }

    template <LogLevel Level, typename... Args>
    INK_LOG_PUBLIC_ALWAYS_INLINE void log_impl(std::source_location loc,
                                               std::string_view fmt,
                                               Args&&... args)
    {
        if (!accepting()) { return; }
        std::visit(
            [&](auto& ptr)
            {
                if (ptr) { ptr->template log_impl<Level>(loc, fmt, std::forward<Args>(args)...); }
            },
            engine_);
    }

    template <LogLevel Level>
    INK_LOG_PUBLIC_ALWAYS_INLINE void log_impl(std::source_location loc, std::string_view msg)
    {
        if (!accepting()) { return; }
        std::visit(
            [&](auto& ptr)
            {
                if (ptr) { ptr->template log_impl<Level>(loc, msg); }
            },
            engine_);
    }

    template <LogLevel Level>
    void impl_view(SourceLocData loc, std::string_view msg)
    {
        if (!accepting()) { return; }
        std::visit(
            [&](auto& ptr)
            {
                if (!ptr) { return; }
                using EngineType = std::remove_cvref_t<decltype(*ptr)>;
                if constexpr (!EngineType::is_async_engine)
                {
                    ptr->template impl_view<Level>(loc, msg);
                }
            },
            engine_);
    }

private:
    static void validate_async(const AsyncOptions& options)
    {
        if (options.queue_capacity == 0) { throw LogError {"Runtime: queue_capacity must be > 0"}; }
        if (options.polling != Polling::balanced)
        {
            throw LogError {"Runtime: only Polling::balanced is supported in Step 07A"};
        }
    }

    static PublicSinkCombo select_combo(const DispatchPlan& plan) noexcept
    {
        const bool raw = plan.requirements.needs_raw_record;
        const bool rendered = plan.requirements.needs_rendered_text;
        if (raw && rendered) { return PublicSinkCombo::mixed; }
        if (raw) { return PublicSinkCombo::raw_only; }
        return PublicSinkCombo::rendered_only;
    }

    template <typename PatternType>
    void build_async(const AsyncOptions& options, bool with_meta, PublicSinkCombo combo)
    {
#if INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE
        (void)combo;
        if (with_meta)
        {
            engine_ = make_async_public_engine<PatternType, true, PublicSinkCombo::mixed>(
                &dispatch_,
                options);
        }
        else
        {
            engine_ =
                make_async_public_engine<PatternType, false, PublicSinkCombo::mixed>(
                    &dispatch_,
                    options);
        }
#else
        switch (combo)
        {
        case PublicSinkCombo::raw_only:
            if (with_meta)
            {
                engine_ = make_async_public_engine<PatternType, true, PublicSinkCombo::raw_only>(
                    &dispatch_,
                    options);
            }
            else
            {
                engine_ = make_async_public_engine<PatternType, false, PublicSinkCombo::raw_only>(
                    &dispatch_,
                    options);
            }
            break;
        case PublicSinkCombo::rendered_only:
            if (with_meta)
            {
                engine_ =
                    make_async_public_engine<PatternType, true, PublicSinkCombo::rendered_only>(
                        &dispatch_,
                        options);
            }
            else
            {
                engine_ =
                    make_async_public_engine<PatternType, false, PublicSinkCombo::rendered_only>(
                        &dispatch_,
                        options);
            }
            break;
        case PublicSinkCombo::mixed:
            if (with_meta)
            {
                engine_ =
                    make_async_public_engine<PatternType, true, PublicSinkCombo::mixed>(&dispatch_,
                                                                                        options);
            }
            else
            {
                engine_ =
                    make_async_public_engine<PatternType, false, PublicSinkCombo::mixed>(&dispatch_,
                                                                                         options);
            }
            break;
        }
#endif
    }

    template <typename PatternType>
    void build_sync(const SyncOptions& options, bool with_meta, PublicSinkCombo combo)
    {
#if INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE
        (void)combo;
        if (with_meta)
        {
            engine_ = make_sync_public_engine<PatternType, true, PublicSinkCombo::mixed>(&dispatch_,
                                                                                        options);
        }
        else
        {
            engine_ = make_sync_public_engine<PatternType, false, PublicSinkCombo::mixed>(&dispatch_,
                                                                                         options);
        }
#else
        switch (combo)
        {
        case PublicSinkCombo::raw_only:
            if (with_meta)
            {
                engine_ = make_sync_public_engine<PatternType, true, PublicSinkCombo::raw_only>(
                    &dispatch_,
                    options);
            }
            else
            {
                engine_ = make_sync_public_engine<PatternType, false, PublicSinkCombo::raw_only>(
                    &dispatch_,
                    options);
            }
            break;
        case PublicSinkCombo::rendered_only:
            if (with_meta)
            {
                engine_ =
                    make_sync_public_engine<PatternType, true, PublicSinkCombo::rendered_only>(
                        &dispatch_,
                        options);
            }
            else
            {
                engine_ =
                    make_sync_public_engine<PatternType, false, PublicSinkCombo::rendered_only>(
                        &dispatch_,
                        options);
            }
            break;
        case PublicSinkCombo::mixed:
            if (with_meta)
            {
                engine_ =
                    make_sync_public_engine<PatternType, true, PublicSinkCombo::mixed>(&dispatch_,
                                                                                       options);
            }
            else
            {
                engine_ =
                    make_sync_public_engine<PatternType, false, PublicSinkCombo::mixed>(&dispatch_,
                                                                                        options);
            }
            break;
        }
#endif
    }

    PublicDispatchState dispatch_;
    EngineVariant engine_;
    bool async_ = false;
    std::size_t queue_capacity_ = 256 * 1024;
    Overflow overflow_ = Overflow::drop;
    std::atomic<bool> accepting_ {true};
    std::mutex stop_mutex_;
    std::condition_variable stop_cv_;
    bool stopping_ = false;
    bool stop_completed_ = false;
};

} // namespace ink_log::detail

namespace ink_log
{

class Logger;
class Runtime;

Logger async(std::string name, std::initializer_list<SinkConfig> sinks, AsyncOptions options);
Logger async(std::string name, AsyncOptions options);
Logger async(std::string name);
Logger sync(std::string name, std::initializer_list<SinkConfig> sinks, SyncOptions options);
Logger sync(std::string name, SyncOptions options);
Logger sync(std::string name);

// ==========================================
// 公开 Logger：轻量、可复制、可移动句柄
//
// - 复制共享同一 RuntimeState/Backend/Sink；析构单个句柄不停止共享 Runtime；
// - 最后一个句柄/Runtime 释放时 RuntimeState 析构先 stop/flush 再销毁 Sink；
// - Runtime 显式 stop() 后提交的新日志为 no-op；flush/sync 仍可安全完成。
// ==========================================
class Logger : public ::Logger
{
public:
    static constexpr bool is_async_engine = true; // 宏路径统一走 log_macro（内部判同步/异步）

    Logger() = default;
    Logger(const Logger&) = default;
    Logger& operator=(const Logger&) = default;
    Logger(Logger&& other) noexcept : state_(std::move(other.state_)), name_(std::move(other.name_))
    {}
    Logger& operator=(Logger&& other) noexcept
    {
        if (this != &other)
        {
            state_ = std::move(other.state_);
            name_ = std::move(other.name_);
        }
        return *this;
    }
    ~Logger() = default;

    [[nodiscard]] bool valid() const noexcept { return state_ != nullptr; }
    [[nodiscard]] std::string_view name() const noexcept { return name_; }

    /// 刷用户态 Sink 缓冲并等待此前提交的目标消息被消费；不宣称 fsync 落盘保证。
    void flush() const
    {
        if (state_) { state_->flush(); }
    }

    /// 更强持久化语义：先 flush，再在消费线程/互斥区内执行 Sink::sync()（文件 Sink fsync）。
    void sync() const
    {
        if (state_) { state_->sync(); }
    }

    /// 仅 ManualPump 模式有实际意义；后台线程/同步引擎返回 false。
    bool poll() const
    {
        if (!state_) { return false; }
        return state_->poll();
    }

    /// 幂等停止共享 Runtime 后端并排空/刷新；影响同一 Runtime 的所有 Logger 句柄。
    void stop() const noexcept
    {
        if (state_) { state_->stop(); }
    }

    void set_level(LogLevel level) const
    {
        if (state_) { state_->set_level(level); }
    }

    void set_flush_on(std::optional<LogLevel> threshold) const
    {
        if (state_) { state_->set_flush_on(threshold); }
    }

    void set_flush_every(std::size_t count) const
    {
        if (state_) { state_->set_flush_every(count); }
    }

    void set_filters(std::vector<FilterFn> filters) const
    {
        if (state_) { state_->set_filters(std::move(filters)); }
    }

    void set_error_handler(ErrorHandler handler) const
    {
        if (state_) { state_->set_error_handler(std::move(handler)); }
    }

    template <LogLevel Level>
    bool should_log(std::string_view fmt, SourceLocData loc) const
    { return state_ && state_->template should_log<Level>(fmt, loc); }

    // 宏入口（旧 LOG_* 宏通过 log_dispatch 优先调用 log_macro 保留编译期格式与同步栈缓冲）。
    template <LogLevel Level, typename... Args>
    INK_LOG_PUBLIC_ALWAYS_INLINE void log_macro(SourceLocData loc,
                                                std::format_string<Args...> fmt,
                                                Args&&... args) const
    {
        if (state_) { state_->template log_macro<Level>(loc, fmt, std::forward<Args>(args)...); }
    }

    // 兼容直接调用与 LoggerLike 概念（同步/异步引擎在此分支）。
    template <LogLevel Level, typename... Args>
    INK_LOG_PUBLIC_ALWAYS_INLINE void impl(SourceLocData loc,
                                           std::string_view fmt,
                                           Args&&... args) const
    {
        if (state_) { state_->template impl<Level>(loc, fmt, std::forward<Args>(args)...); }
    }

    template <LogLevel Level>
    INK_LOG_PUBLIC_ALWAYS_INLINE void impl_view(SourceLocData loc, std::string_view msg) const
    {
        if (state_) { state_->template impl_view<Level>(loc, msg); }
    }

    // 无宏接口由 ::Logger CRTP 基类转发至 log_impl；保持与旧 SyncLogger/AsyncLogger 相同时机。
    template <LogLevel Level, typename... Args>
    INK_LOG_PUBLIC_ALWAYS_INLINE void log_impl(std::source_location loc,
                                               std::string_view fmt,
                                               Args&&... args)
    {
        if (state_) { state_->template log_impl<Level>(loc, fmt, std::forward<Args>(args)...); }
    }

    template <LogLevel Level>
    INK_LOG_PUBLIC_ALWAYS_INLINE void log_impl(std::source_location loc, std::string_view msg)
    {
        if (state_) { state_->template log_impl<Level>(loc, msg); }
    }

private:
    friend class Runtime;
    friend Logger async(std::string, std::initializer_list<SinkConfig>, AsyncOptions);
    friend Logger async(std::string, AsyncOptions);
    friend Logger async(std::string);
    friend Logger sync(std::string, std::initializer_list<SinkConfig>, SyncOptions);
    friend Logger sync(std::string, SyncOptions);
    friend Logger sync(std::string);

    Logger(std::shared_ptr<detail::RuntimeState> state, std::string name)
        : state_(std::move(state)), name_(std::move(name))
    {}

    std::shared_ptr<detail::RuntimeState> state_;
    std::string name_;
};

// ==========================================
// 公开 Runtime：拥有一个共享异步 Backend 与不可变 Sink/DispatchPlan
//
// - Sink 集合在构造或第一个 async_logger(带 sinks) 时确定，之后不可变；
// - 多个 Logger 句柄共享同一 Backend/队列/Sink；不同 Runtime 各自拥有后端；
// - 析构先停止生产、排空并刷新，再释放 Sink（若仍有 Logger 句柄则 Sink 存活到
//   最后一个句柄释放；此时 Runtime 持有的状态已被 stop 标记为不再接受新日志）。
// ==========================================
class Runtime
{
public:
    explicit Runtime(AsyncOptions options = {}, std::initializer_list<SinkConfig> sinks = {})
        : options_(options)
    {
        validate_options(options_);
        if (sinks.size() > 0)
        {
            std::vector<SinkConfig> configs(sinks.begin(), sinks.end());
            state_ = std::make_shared<detail::RuntimeState>(options_, std::move(configs));
        }
    }

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    ~Runtime()
    {
        // 线性化点：先禁止新的配置/控制调用，再等待已进入调用的方法完成
        // （这些方法持有 active_calls_ 计数），最后停止并释放 RuntimeState。
        {
            std::scoped_lock lk(config_mutex_);
            destroying_ = true;
            stopped_ = true;
        }
        // CallGuard 析构的最后一步是 fetch_sub；这里轮询到 0 后不再与任何活动调用
        // 共享 Runtime 成员，避免在销毁 mutex/atomic 时仍有通知竞态。
        while (active_calls_.load(std::memory_order_acquire) != 0) { std::this_thread::yield(); }
        std::shared_ptr<detail::RuntimeState> state;
        {
            std::scoped_lock lk(config_mutex_);
            state = std::move(state_);
            state_.reset();
        }
        if (state) { state->stop(); }
    }

    Logger async_logger(std::string name) { return async_logger_impl(std::move(name), {}); }

    Logger async_logger(std::string name, std::initializer_list<SinkConfig> sinks)
    {
        std::vector<SinkConfig> configs(sinks.begin(), sinks.end());
        return async_logger_impl(std::move(name), std::move(configs));
    }

    void flush() const
    {
        CallGuard guard {const_cast<Runtime&>(*this)};
        std::shared_ptr<detail::RuntimeState> state;
        {
            std::scoped_lock lk(config_mutex_);
            state = state_;
        }
        if (state) { state->flush(); }
    }

    void sync() const
    {
        CallGuard guard {const_cast<Runtime&>(*this)};
        std::shared_ptr<detail::RuntimeState> state;
        {
            std::scoped_lock lk(config_mutex_);
            state = state_;
        }
        if (state) { state->sync(); }
    }

    bool poll() const
    {
        CallGuard guard {const_cast<Runtime&>(*this)};
        std::shared_ptr<detail::RuntimeState> state;
        {
            std::scoped_lock lk(config_mutex_);
            state = state_;
        }
        if (!state) { return false; }
        return state->poll();
    }

    void stop() noexcept
    {
        try
        {
            CallGuard guard {*this};
            std::shared_ptr<detail::RuntimeState> state;
            {
                std::scoped_lock lk(config_mutex_);
                stopped_ = true;
                state = state_;
            }
            if (state) { state->stop(); }
        }
        catch (...)
        {}
    }

    [[nodiscard]] bool initialized() const noexcept
    {
        try
        {
            CallGuard guard {const_cast<Runtime&>(*this)};
            std::scoped_lock lk(config_mutex_);
            return state_ != nullptr;
        }
        catch (...)
        {
            return false;
        }
    }

    [[nodiscard]] std::size_t queue_capacity() const noexcept { return options_.queue_capacity; }

private:
    class CallGuard
    {
    public:
        explicit CallGuard(Runtime& runtime) noexcept : runtime_(&runtime)
        { runtime_->active_calls_.fetch_add(1, std::memory_order_acq_rel); }
        CallGuard(const CallGuard&) = delete;
        CallGuard& operator=(const CallGuard&) = delete;
        ~CallGuard()
        {
            // 最后一步只递减计数；Runtime 析构在观察到 0 之前不会销毁任何成员。
            runtime_->active_calls_.fetch_sub(1, std::memory_order_acq_rel);
        }

    private:
        Runtime* runtime_;
    };

    static void validate_options(const AsyncOptions& options)
    {
        if (options.queue_capacity == 0) { throw LogError {"Runtime: queue_capacity must be > 0"}; }
        if (options.polling != Polling::balanced)
        {
            throw LogError {"Runtime: only Polling::balanced is supported in Step 07A"};
        }
    }

    Logger async_logger_impl(std::string name, std::vector<SinkConfig> configs)
    {
        CallGuard guard {*this};
        std::shared_ptr<detail::RuntimeState> state;
        {
            std::scoped_lock lk(config_mutex_);
            if (destroying_)
            {
                throw LogError {"Runtime: cannot create logger during destruction"};
            }
            if (stopped_) { throw LogError {"Runtime: cannot create logger after stop()"}; }
            if (!state_)
            {
                if (configs.empty()) { configs.push_back(ink_log::console()); }
                state_ = std::make_shared<detail::RuntimeState>(options_, std::move(configs));
            }
            else if (!configs.empty())
            {
                throw LogError {"Runtime: sink set is immutable; create a new Runtime instead"};
            }
            state = state_;
        }
        return Logger {state, std::move(name)};
    }

    AsyncOptions options_;
    mutable std::mutex config_mutex_;
    std::shared_ptr<detail::RuntimeState> state_;
    bool stopped_ = false;
    bool destroying_ = false;
    mutable std::atomic<std::size_t> active_calls_ {0};
};
// ===== 工厂函数 =====
inline Logger async(std::string name,
                    std::initializer_list<SinkConfig> sinks,
                    AsyncOptions options = {})
{
    std::vector<SinkConfig> configs(sinks.begin(), sinks.end());
    auto state = std::make_shared<detail::RuntimeState>(options, std::move(configs));
    return Logger {std::move(state), std::move(name)};
}

inline Logger async(std::string name, AsyncOptions options)
{
    auto state = std::make_shared<detail::RuntimeState>(options, std::vector<SinkConfig> {});
    return Logger {std::move(state), std::move(name)};
}

inline Logger async(std::string name)
{
    auto state =
        std::make_shared<detail::RuntimeState>(AsyncOptions {}, std::vector<SinkConfig> {});
    return Logger {std::move(state), std::move(name)};
}

inline Logger sync(std::string name,
                   std::initializer_list<SinkConfig> sinks,
                   SyncOptions options = {})
{
    std::vector<SinkConfig> configs(sinks.begin(), sinks.end());
    auto state = std::make_shared<detail::RuntimeState>(options, std::move(configs));
    return Logger {std::move(state), std::move(name)};
}

inline Logger sync(std::string name, SyncOptions options)
{
    auto state = std::make_shared<detail::RuntimeState>(options, std::vector<SinkConfig> {});
    return Logger {std::move(state), std::move(name)};
}

inline Logger sync(std::string name)
{
    auto state = std::make_shared<detail::RuntimeState>(SyncOptions {}, std::vector<SinkConfig> {});
    return Logger {std::move(state), std::move(name)};
}

} // namespace ink_log
