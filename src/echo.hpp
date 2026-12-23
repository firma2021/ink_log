#pragma once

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
