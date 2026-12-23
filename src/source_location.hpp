#pragma once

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
