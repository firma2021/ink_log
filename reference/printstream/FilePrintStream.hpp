#pragma once

#include <charconv>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

// ==========================================
// FilePrintStream —— PrintStream 的 FILE* 版本（对照实现）
//
// 动机：原版 PrintStream 包装 ostream，每个值都走 operator<<，
// 涉及 num_put facet 查找、流状态检查、虚函数分派。
// 本实现直接写 FILE*，数值走 to_chars，跳过整个 iostream 体系。
//
// 用法：
//   FilePrintStream ps{stdout};
//   ps.print("value", 42, 3.14);     // 参数间空格，末尾换行
//
// 与原版的取舍：
//   - 原版：流式 operator<<，可混用 iomanip 逐值控制
//   - 本版：变参 print，自动空格 + 换行，不支持 iomanip
//
// 实测对比见 bench/08_echo_vs_printstream.cpp。
// ==========================================

namespace fprintstream {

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

template <typename T>
inline constexpr bool use_to_chars_v =
    (std::is_integral_v<std::remove_cvref_t<T>> &&
     !std::is_same_v<std::remove_cvref_t<T>, bool> &&
     !std::is_same_v<std::remove_cvref_t<T>, char>) ||
    std::is_floating_point_v<std::remove_cvref_t<T>>;

// 把单个值渲染到 append(data, size) 回调。成功返回 true。
template <typename Append, typename T>
bool render_one(Append& append, T const& value)
{
    using D = std::remove_cvref_t<T>;

    if constexpr (is_char_array_v<D>)
    {
        std::size_t len = 0;
        while (len < std::extent_v<D> && value[len] != '\0') { ++len; }
        return append(value, len);
    }
    else if constexpr (is_c_string_v<D>)
    {
        if (value == nullptr) { return append("(null)", 6); }
        return append(value, std::strlen(value));
    }
    else if constexpr (is_string_like_v<D>)
    {
        return append(value.data(), value.size());
    }
    else if constexpr (std::is_same_v<D, bool>)
    {
        return value ? append("true", 4) : append("false", 5);
    }
    else if constexpr (std::is_same_v<D, char>)
    {
        return append(&value, 1);
    }
    else if constexpr (use_to_chars_v<D>)
    {
        char buffer[64];
        const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
        if (result.ec != std::errc {}) { return true; }
        return append(buffer, static_cast<std::size_t>(result.ptr - buffer));
    }
    else
    {
        return append("<unsupported>", 13);
    }
}

} // namespace fprintstream

class FilePrintStream
{
public:
    static constexpr std::size_t kStackBufferSize = 512;

    explicit FilePrintStream(FILE* file = stdout) : file_(file) {}

    [[nodiscard]] FILE* file() const noexcept { return file_; }

    // 参数间空格 + 末尾换行，返回写入字节数
    template <typename... Args>
    std::size_t print(Args&&... args)
    {
        char buffer[kStackBufferSize];
        auto state = append_all(buffer, sizeof(buffer), std::forward<Args>(args)...);

        if (state.fits) { return std::fwrite(buffer, 1, state.len, file_); }

        // 超长行：分次写入（重新遍历参数，不重复格式化数值）
        return write_slow(std::forward<Args>(args)...);
    }

    void flush() { std::fflush(file_); }

private:
    struct AppendState
    {
        std::size_t len = 0;
        bool fits = true;
    };

    // 在栈缓冲里拼出整行（含末尾换行）
    template <typename... Args>
    static AppendState append_all(char* buffer, std::size_t capacity, Args&&... args)
    {
        AppendState state;

        auto append = [&](const char* data, std::size_t size) -> bool
        {
            if (state.len + size > capacity)
            {
                state.fits = false;
                return false;
            }
            std::memcpy(buffer + state.len, data, size);
            state.len += size;
            return true;
        };

        bool first = true;
        auto one = [&](auto&& value)
        {
            if (!state.fits) { return; }
            if (!first && !append(" ", 1)) { return; }
            first = false;
            fprintstream::render_one(append, value);
        };
        (one(std::forward<Args>(args)), ...);

        if (state.fits) { append("\n", 1); }
        return state;
    }

    // 长行路径：数值渲染到小栈缓冲后写出，字符串类直接写（不截断）。
    template <typename... Args>
    std::size_t write_slow(Args&&... args)
    {
        std::size_t written = 0;
        bool first = true;

        auto one = [&](auto&& value)
        {
            if (!first) { written += std::fwrite(" ", 1, 1, file_); }
            first = false;
            written += write_one(value);
        };
        (one(std::forward<Args>(args)), ...);

        return written + std::fwrite("\n", 1, 1, file_);
    }

    // 直接写出单个值。字符串走 fwrite 本体，不受小缓冲限制。
    template <typename T>
    std::size_t write_one(T const& value)
    {
        using D = std::remove_cvref_t<T>;

        if constexpr (fprintstream::is_char_array_v<D>)
        {
            std::size_t len = 0;
            while (len < std::extent_v<D> && value[len] != '\0') { ++len; }
            return std::fwrite(value, 1, len, file_);
        }
        else if constexpr (fprintstream::is_c_string_v<D>)
        {
            if (value == nullptr) { return std::fwrite("(null)", 1, 6, file_); }
            return std::fwrite(value, 1, std::strlen(value), file_);
        }
        else if constexpr (fprintstream::is_string_like_v<D>)
        {
            return std::fwrite(value.data(), 1, value.size(), file_);
        }
        else
        {
            char buffer[64];
            std::size_t len = 0;
            auto append = [&](const char* data, std::size_t size) -> bool
            {
                if (len + size > sizeof(buffer)) { return false; }
                std::memcpy(buffer + len, data, size);
                len += size;
                return true;
            };
            fprintstream::render_one(append, value);
            return len > 0 ? std::fwrite(buffer, 1, len, file_) : 0;
        }
    }

    FILE* file_;
};

// 便捷：直接打印到指定流
template <typename... Args>
std::size_t fprint(FILE* file, Args&&... args)
{
    FilePrintStream ps {file};
    return ps.print(std::forward<Args>(args)...);
}
