// generic_to_string
// Created by kiki on 2022/9/25.17:29
#pragma once

#include <algorithm>
#include <any>
#include <array>
#include <charconv>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <concepts>
#include <iostream>
#include <iomanip>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <ranges>
#include <source_location>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <variant>
#include <vector>

#if __has_include(<cxxabi.h>)
    #include <cxxabi.h>
    #define FASTPS_HAS_CXXABI 1
#else
    #define FASTPS_HAS_CXXABI 0
#endif

using namespace std;

namespace fastps {

inline constexpr bool need_demangle = FASTPS_HAS_CXXABI != 0;

// ==========================================
// CharSink —— 极简字符缓冲区 sink
//
// 提供与 ostream 相同的 operator<< 接口，但内部直接写连续字符缓冲区：
//   - 无 locale / num_put facet 查找
//   - 无流状态检查、无虚函数分派
//   - 无 sentry 构造
//
// PrintStream 的全部格式化逻辑（concept/requires 分派、to_chars、
// 容器递归）原样复用，只把这个 sink 换进 OutStream 位置。
//
// 两种模式：
//   - 固定缓冲（栈上，零分配）：写满后截断并置 overflow 标志
//   - 动态增长（std::string）：写满后扩容
// ==========================================
class CharSink
{
public:
    // 固定缓冲模式：不分配，写满截断
    CharSink(char* buffer, size_t capacity) noexcept
        : buffer_(buffer), capacity_(capacity)
    {}

    // 动态模式：写入 std::string
    explicit CharSink(std::string& target) noexcept : dynamic_(&target), capacity_(SIZE_MAX) {}

    [[nodiscard]] size_t size() const noexcept { return len_ + (dynamic_ ? 0 : 0); }
    [[nodiscard]] bool overflowed() const noexcept { return overflow_; }
    [[nodiscard]] char* data() noexcept { return buffer_; }

    // ---- 字符 ----
    CharSink& operator<<(char c) noexcept
    {
        put(c);
        return *this;
    }

    // ---- C 字符串 ----
    CharSink& operator<<(const char* s)
    {
        if (s == nullptr) { return *this; }
        const size_t n = std::strlen(s);
        write_bytes(s, n);
        return *this;
    }

    // ---- 字符串视图 / std::string ----
    CharSink& operator<<(std::string_view s)
    {
        write_bytes(s.data(), s.size());
        return *this;
    }

    CharSink& operator<<(const std::string& s)
    {
        write_bytes(s.data(), s.size());
        return *this;
    }

    // ---- 整数 ----
    template <typename T>
    requires is_integral_v<T> && (!is_same_v<T, char>) && (!is_same_v<T, bool>)
    CharSink& operator<<(T value)
    {
        char buf[24];
        const auto r = std::to_chars(buf, buf + sizeof(buf), value);
        if (r.ec == std::errc {}) { write_bytes(buf, static_cast<size_t>(r.ptr - buf)); }
        return *this;
    }

    // ---- 浮点 ----
    template <typename T>
    requires is_floating_point_v<T>
    CharSink& operator<<(T value)
    {
        char buf[64];
        const auto r = std::to_chars(buf, buf + sizeof(buf), value);
        if (r.ec == std::errc {}) { write_bytes(buf, static_cast<size_t>(r.ptr - buf)); }
        return *this;
    }

    // ---- bool：与 ostream 默认一致（输出 1 / 0）----
    CharSink& operator<<(bool value)
    {
        put(value ? '1' : '0');
        return *this;
    }

    // ---- 指针（与 ostream 行为一致：打印地址）----
    CharSink& operator<<(const void* p)
    {
        if (p == nullptr) { write_bytes("0", 1); return *this; }
        char buf[24];
        auto r = std::to_chars(buf, buf + sizeof(buf), reinterpret_cast<std::uintptr_t>(p), 16);
        write_bytes("0x", 2);
        if (r.ec == std::errc {}) { write_bytes(buf, static_cast<size_t>(r.ptr - buf)); }
        return *this;
    }

    // ---- 流操纵器（std::hex / std::dec / std::setw 等）：忽略 ----
    // PrintStream 自己管理数值格式，不需要 iostream 的 manipulator
    CharSink& operator<<(std::ios_base& (*)(std::ios_base&)) noexcept { return *this; }

    // 对应 ostream::write(ptr, n)，原版整数格式化直接调用
    CharSink& write(const char* data, std::streamsize n)
    {
        if (n > 0) { write_bytes(data, static_cast<size_t>(n)); }
        return *this;
    }

    void flush() noexcept {}   // 无缓冲，无需 flush

private:
    void put(char c) noexcept
    {
        if (dynamic_ != nullptr)
        {
            dynamic_->push_back(c);
            return;
        }
        if (len_ < capacity_) { buffer_[len_++] = c; }
        else { overflow_ = true; }
    }

    void write_bytes(const char* data, size_t size)
    {
        if (dynamic_ != nullptr)
        {
            dynamic_->append(data, size);
            return;
        }

        // 不变量：len_ <= capacity_（构造后保持，写入时逐步推进）
        assert(len_ <= capacity_);
        const size_t room = capacity_ - len_;

        if (size > room)
        {
            // 尽可能填满剩余空间，然后标记溢出
            if (room > 0)
            {
                std::memcpy(buffer_ + len_, data, room);
                len_ = capacity_;
            }
            overflow_ = true;
            return;
        }
        std::memcpy(buffer_ + len_, data, size);
        len_ += size;
    }

    char* buffer_ = nullptr;
    std::string* dynamic_ = nullptr;
    size_t capacity_ = 0;
    size_t len_ = 0;
    bool overflow_ = false;
};



template <typename T>
concept is_int = std::is_integral_v<T> && !std::is_same_v<T, char> &&
                 !std::is_same_v<T, bool> && !std::is_same_v<T, signed char> &&
                 !std::is_same_v<T, unsigned char>;

template <typename T>
concept is_string = std::is_same_v<std::remove_cvref_t<T>, std::string_view> ||
                    std::is_same_v<std::remove_cvref_t<T>, std::string>;

template <typename T>
concept is_c_string =
    std::is_pointer_v<std::decay_t<T>> &&
    std::is_same_v<char, std::remove_cv_t<std::remove_pointer_t<std::decay_t<T>>>>;

template <typename T>
concept tuple_like = requires(T t) { std::tuple_size<T> {}; };

template <typename T>
concept is_map = requires(T t) {
    typename T::key_type;
    typename T::mapped_type;
};

template <typename T>
concept is_set = requires { typename T::key_type; } && (!requires { typename T::mapped_type; });

template <typename OutStream>
requires requires(OutStream& s, char c, const char* p, int i) {
    { s << c };
    { s << p };
    { s << i };
}
class FastPrintStream
{
    OutStream* out;

    int base {10};
    bool show_base {true};

    int precision {6};
    chars_format float_fmt {chars_format::general};

    size_t size_threshold {8};
    size_t max_print {8};

    bool micro {false};
    bool nano {false};
    bool milli {true};
    bool second {false};

    void print_char(char c)
    {
        if (c >= ' ' && c <= '~' && c != '\\') [[likely]] // c >= 32 && c <= 126
        {
            *out << c;
            return;
        }

        switch (c)
        {
        case '\n':
            *out << R"(\n)";
            break;
        case '\t':
            *out << R"(\t)";
            break;
        case '\r':
            *out << R"(\r)";
            break;
        case '\v':
            *out << R"(\v)";
            break;
        case '\f':
            *out << R"(\f)";
            break;
        case '\a':
            *out << R"(\a)";
            break;
        case '\\':
            *out << R"(\\)";
            break;
        case '\"':
            *out << R"(\")";
            break;
        default:
            // 直接输出 \xNN，不依赖 iostream 的 hex/setw/setfill 操纵器
            *out << "\\x";
            {
                constexpr char hex_digits[] = "0123456789abcdef";
                const unsigned byte = static_cast<unsigned char>(c);
                *out << hex_digits[(byte >> 4) & 0xF] << hex_digits[byte & 0xF];
            }
        }
    }

public:
    explicit FastPrintStream(OutStream& out_) : out {&out_} {}
    OutStream& get() { return *out; }

    FastPrintStream& print_size_threshold(size_t size)
    {
        size_threshold = size;
        return *this;
    }

    FastPrintStream& max_print_count(size_t size)
    {
        max_print = size;
        return *this;
    }

    FastPrintStream& int_base(int b)
    {
        if (b >= 2 && b <= 36) { base = b; }
        return *this;
    }
    FastPrintStream& show_int_base(bool show = true)
    {
        show_base = show;
        return *this;
    }
    FastPrintStream& float_precision(int p = 6)
    {
        precision = p;
        return *this;
    }
    FastPrintStream& float_hex()
    {
        float_fmt = chars_format::hex;
        return *this;
    }
    FastPrintStream& float_fixed()
    {
        float_fmt = chars_format::fixed;
        return *this;
    }
    FastPrintStream& float_scientific()
    {
        float_fmt = chars_format::scientific;
        return *this;
    }
    FastPrintStream& float_general()
    {
        float_fmt = chars_format::general;
        return *this;
    }
    FastPrintStream& nanoseconds()
    {
        nano = true;
        micro = false;
        milli = false;
        second = false;

        return *this;
    }
    FastPrintStream& microseconds()
    {
        nano = false;
        micro = true;
        milli = false;
        second = false;

        return *this;
    }
    FastPrintStream& milliseconds()
    {
        nano = false;
        micro = false;
        milli = true;
        second = false;

        return *this;
    }
    FastPrintStream& seconds()
    {
        nano = false;
        micro = false;
        milli = false;
        second = true;

        return *this;
    }

public:
    template <typename T>
    static constexpr auto type_name()
    {
        const string_view func_name {source_location::current().function_name()};
        auto begin {func_name.find_first_of('=') + 2};
        auto end {func_name.find_first_of(';')};
        return func_name.substr(begin, end - begin);
    }

    static constexpr auto type_name(auto&& arg) { return type_name<decltype(arg)>(); }

    template <typename T, T t>
    static constexpr auto enum_name()
    {
        // static constexpr auto FastPrintStream<OutStream>::enum_name() [with T = Color; T t = Color::Green; OutStream = std::basic_ostream<char>]
        const string_view func_name {source_location::current().function_name()};

        auto begin {func_name.find(';') + 8};
        auto end {func_name.find(';', begin)};
        return func_name.substr(begin, end - begin);
    }

    template <typename T, T t>
    static constexpr auto c_enum_name()
    {
        // static constexpr auto FastPrintStream<OutStream>::c_enum_name() [with T = CColor; T t = Red; OutStream = std::basic_ostream<char>]
        const string_view func_name {source_location::current().function_name()};
        auto name_begin {func_name.find('=') + 2};
        auto name_end {func_name.find(';', name_begin)};
        auto value_begin {func_name.find('=', name_begin) + 2};
        auto value_end {func_name.find(';', value_begin)};
        return string {func_name.substr(name_begin, name_end - name_begin)} +
               "::" + string {func_name.substr(value_begin, value_end - value_begin)};
    }

public:
    template <typename T>
    requires is_string<T>
    FastPrintStream& operator<<(const T& s)
    {
        *out << '"';
        for (char c : s) { print_char(c); }
        *out << '"';
        return *this;
    }

    template <size_t N>
    FastPrintStream& operator<<(const char (&s)[N])
    {
        *out << '"';
        for (char c : s) { print_char(c); }
        *out << '"';
        return *this;
    }

    FastPrintStream& operator<<(const char* s)
    {
        if (s == nullptr)
        {
            *out << "<null>";
            return *this;
        }

        *out << '"';
        for (const char* p = s; *p != 0; ++p) { print_char(*p); }
        *out << '"';
        return *this;
    }

    template <typename T>
    requires requires(OutStream& o, const T& obj) { o << obj; } && (!is_int<T>) &&
             (!is_floating_point_v<T>) && (!requires(T t) { typename T::element_type; }) &&
             (!is_array_v<T>) && (!is_string<T>) && (!is_c_string<T>)
    FastPrintStream& operator<<(const T& obj)
    {
        *out << obj;

        return *this;
    }

    FastPrintStream& operator<<(ostream& (*f)(ostream&))
    {
        *out << f;
        return *this;
    }

    template <typename T>
    requires ranges::input_range<const T> && (!is_string<T>) && (!tuple_like<T>) && (!is_set<T>) &&
             (!is_map<T>)
    FastPrintStream& operator<<(const T& list)
    {
        size_t list_size {};
        if constexpr (ranges::sized_range<T>) { list_size = ranges::size(list); }
        else { list_size = ranges::distance(list); }

        if (list_size > max_print)
        {
            *out << '[' << "<size = " << list_size << "> ";
            for (const auto& elem : list | views::take(max_print / 2))
            {
                *this << elem;
                *out << ',';
            }
            *out << "...";
            for (const auto& elem : list | views::drop(list_size - (max_print / 2)))
            {
                *out << ',';
                *this << elem;
            }
            *out << ']';

            return *this;
        }

        *out << '[';
        if (list_size > size_threshold) { *out << "(size = " << list_size << ") "; }
        for (const auto& elem : list | views::take(1)) { *this << elem; }
        for (const auto& elem : list | views::drop(1))
        {
            *out << ',';
            *this << elem;
        }
        *out << ']';

        return *this;
    }

    template <typename T>
    requires tuple_like<T>
    FastPrintStream& operator<<(const T& tuple) // pair、array、tuple
    {
        if constexpr (tuple_size_v<T> == 0)
        {
            *out << "()";
            return *this;
        }
        else
        {
            *out << '(';
            apply(
                [this](const auto& arg, const auto&... args)
                {
                    *this << arg;
                    (..., (*out << ' ', *this << args));
                },
                tuple);
            *out << ')';

            return *this;
        }
    }

    template <typename T>
    requires is_set<T>
    FastPrintStream& operator<<(const T& set)
    {
        size_t set_size {ranges::size(set)};

        if (set_size > max_print)
        {
            *out << '{' << "<size = " << set_size << "> ";
            for (const auto& key : set | views::take(max_print / 2))
            {
                *this << key;
                *out << ',';
            }
            *out << "...";
            for (const auto& key : set | views::drop(set_size - (max_print / 2)))
            {
                *out << ',';
                *this << key;
            }
            *out << '}';

            return *this;
        }

        *out << '{';
        if (set_size > size_threshold) { *out << "<size = " << set_size << "> "; }
        for (const auto& key : set | views::take(1)) { *this << key; }
        for (const auto& key : set | views::drop(1))
        {
            *out << ',';
            *this << key;
        }
        *out << '}';

        return *this;
    }

    template <typename T>
    requires is_map<T>
    FastPrintStream& operator<<(const T& map)
    {
        size_t map_size {ranges::size(map)};

        if (map_size > max_print)
        {
            *out << '{' << "<size = " << map_size << "> ";
            for (const auto& [key, value] : map | views::take(max_print / 2))
            {
                *this << key;
                *out << ':';
                *this << value;
                *out << ',';
            }
            *out << "...";
            for (const auto& [key, value] : map | views::drop(map_size - (max_print / 2)))
            {
                *out << ',';
                *this << key;
                *out << ':';
                *this << value;
            }
            *out << '}';

            return *this;
        }

        *out << '{';
        if (map_size > size_threshold) { *out << "<size = " << map_size << "> "; }
        for (const auto& [key, value] : map | views::take(1))
        {
            *this << key;
            *out << ':';
            *this << value;
        }
        for (const auto& [key, value] : map | views::drop(1))
        {
            *out << ',';
            *this << key;
            *out << ':';
            *this << value;
        }
        *out << '}';

        return *this;
    }

    template <typename T>
    requires requires { typename T::container_type; }
    FastPrintStream& operator<<(const T& adapter)
    {
        struct AdapterVisitor : T
        {
            static const auto& get(const T& adapter) { return adapter.*(&AdapterVisitor::c); }
        };

        *this << AdapterVisitor::get(adapter);

        return *this;
    }

    template <typename T>
    requires is_int<T>
    FastPrintStream& operator<<(const T& number)
    {
        // 64 字节足够容纳任意 64 位整数（含符号与前缀），不零初始化
        char buf[64];
        to_chars_result res = to_chars(buf, buf + sizeof(buf), number, base);

        if (auto [end_ptr, err] = res; err == errc {}) [[likely]]
        {
            if (show_base)
            {
                if (base == 2) { out->write("0b", 2); }
                else if (base == 8) { out->write("0o", 2); }
                else if (base == 16) { out->write("0x", 2); }
            }
            out->write(buf, end_ptr - buf);

            return *this;
        }

        cerr << "std::to_chars() failed";
        *out << number;

        return *this;
    }


    template <typename T>
    requires is_floating_point_v<T>
    FastPrintStream& operator<<(const T& number)
    {
        // 需要容纳 scientific/hex 格式 + 大精度（long double 可达数百字符）。
        // 不写 {} 零初始化——原版慢正是因为 1024 字节清零。
        char buf[1024];
        to_chars_result res = to_chars(buf, buf + sizeof(buf), number, float_fmt, precision);

        if (auto [end_ptr, err] = res; err == errc {}) [[likely]]
        {
            out->write(buf, end_ptr - buf);
            return *this;
        }

        cerr << "std::to_chars() failed";
        *out << number;

        return *this;
    }

    FastPrintStream& operator<<(const byte& b)
    {
        *out << static_cast<char>(b) << '(' << static_cast<unsigned int>(b) << ')';
        return *this;
    }

    template <typename T>
    requires requires(T t) { typename T::element_type; }
    FastPrintStream& operator<<(const T& smart_pointer)
    {
        if constexpr (requires { T {}.expired(); })
        {
            *out << "weak_ptr with use_count = " << smart_pointer.use_count();
        }
        else if constexpr (requires { T {}.use_count(); })
        {
            *out << "shared_ptr with use_count = " << smart_pointer.use_count()
                 << ", addr = " << smart_pointer;
        }
        else if constexpr (requires { T {}.release(); })
        {
            *out << "unique_ptr with addr = " << smart_pointer;
        }
        else { *out << "smart pointer"; }

        return *this;
    }

    template <typename T>
    requires input_or_output_iterator<T> && (!is_pointer_v<T>)
    FastPrintStream& operator<<(const T&)
    {
        if constexpr (contiguous_iterator<T>)
        {
            *out << "contiguous_iterator";
            return *this;
        }
        if constexpr (random_access_iterator<T>)
        {
            *out << "random_access_iterator";
            return *this;
        }
        if constexpr (bidirectional_iterator<T>)
        {
            *out << "bidirectional_iterator";
            return *this;
        }
        if constexpr (forward_iterator<T>)
        {
            *out << "forward_iterator";
            return *this;
        }
        if constexpr (input_iterator<T>)
        {
            *out << "input_iterator";
            return *this;
        }
        if constexpr (same_as<typename iterator_traits<T>::iterator_category, output_iterator_tag>)
        {
            *out << "output_iterator";
            return *this;
        }

        *out << "unknown_iterator_type";
        return *this;
    }

    template <typename T>
    requires is_enum_v<T>
    FastPrintStream& generic_to_string(const T& enumer)
    {
        *out << type_name<T>() << '(' << static_cast<underlying_type_t<T>>(enumer) << ')';
        return *this;
    }

    template <typename T>
    requires is_base_of_v<istream, T>
    FastPrintStream& operator<<(T& in)
    {
        *out << "input stream with state = ";

        auto state {in.rdstate()};

        if (state == ios::goodbit) { *out << "good, "; }
        else
        {
            if ((state & ios::badbit) != 0) { *out << "bad "; }
            if ((state & ios::failbit) != 0) { *out << "fail "; }
            if ((state & ios::eofbit) != 0) { *out << "eof "; }
            *out << '\n';

            return *this;
        }

        auto beg_pos {in.tellg()};
        if (beg_pos == -1)
        {
            *out << "This input stream is not seekable.";
            return *this;
        }
        in.seekg(0, istream::end);
        auto stream_size {in.tellg() - beg_pos};
        in.seekg(beg_pos);

        *out << "size = " << stream_size << ", line = "
             << count_if(istreambuf_iterator<char> {in}, {}, [](char c) { return c == '\n'; })
             << '\n';
        in.seekg(beg_pos);

        if (stream_size > 0)
        {
            *out << in.rdbuf();
            in.seekg(beg_pos);
        }

        return *this;
    }

    template <typename T>
    FastPrintStream& operator<<(const optional<T>& opt)
    {
        if (opt.has_value())
        {
            *out << "optional with value = ";
            return *this << opt.value();
        }

        *out << "nullopt";
        return *this;
    }

    FastPrintStream& operator<<(const nullopt_t& opt)
    {
        *out << "nullopt";
        return *this;
    }

    template <typename... Types>
    FastPrintStream& operator<<(const variant<Types...>& var)
    {
        if (var.valueless_by_exception()) [[unlikely]]
        {
            *out << "variant: valueless by exception";
            return *this;
        }

        *out << "variant(" << var.index() << ", ";

        visit(
            [this]<typename T>(const T& arg)
            {
                *out << type_name<T>() << ") = ";
                *this << arg;
            },
            var);

        return *this;
    }

    FastPrintStream& operator<<(const type_info& type)
    {
        if constexpr (need_demangle)
        {
            unique_ptr<char, decltype(&free)> demangled {
                abi::__cxa_demangle(type.name(), nullptr, nullptr, nullptr),
                free};

            if (demangled) { *out << demangled.get(); }
            else { *out << type.name(); }
        }
        else { *out << type.name(); }

        return *this;
    }

    template <typename T>
    requires same_as<T, any>
    FastPrintStream& operator<<(const T& any)
    {
        *out << "any<";
        *this << any.type();
        *out << '>';

        return *this;
    }

    template <typename Rep, typename Period>
    FastPrintStream& operator<<(const chrono::duration<Rep, Period>& duration)
    {
        if (nano) { *out << chrono::duration_cast<chrono::nanoseconds>(duration).count() << "ns"; }
        else if (micro)
        {
            *out << chrono::duration_cast<chrono::microseconds>(duration).count() << "us";
        }
        else if (milli)
        {
            *out << chrono::duration_cast<chrono::milliseconds>(duration).count() << "ms";
        }
        else { *out << chrono::duration_cast<chrono::seconds>(duration).count() << "s"; }

        return *this;
    }

    FastPrintStream& operator<<(const chrono::system_clock::time_point point)
    {
        static const auto* zone {chrono::current_zone()};
        *out << chrono::zoned_time {zone, point};

        return *this;
    }

    template <typename T>
    FastPrintStream& operator<<(const T&)
    {
        *out << type_name<T>();

        return *this;
    }
};

// ==========================================
// 便捷接口：参数间空格 + 末尾换行
//
// 实现要点：不用 lambda 包装（会引入闭包构造与间接调用），
// 改用模板递归直接展开，编译器可完全内联。
// ==========================================

namespace detail {

// 折叠表达式：实测比递归展开快（递归版慢 40%，见 bench/08）。
// 参数间空格由 first 标志控制，避免前导空格。
template <typename Ps, typename... Args>
inline void write_all(Ps& ps, const Args&... args)
{
    bool first = true;
    auto one = [&](const auto& value)
    {
        if (!first) { ps << ' '; }
        first = false;
        ps << value;
    };
    (one(args), ...);
}

} // namespace detail

// 写入栈缓冲：返回写入长度（不含末尾 NUL）。
// 只要还有 1 字节余量就补 NUL，方便直接用 printf("%s")；
// 缓冲区完全写满时不补，调用方应按返回值截断。
template <typename... Args>
size_t fprint_to(char* buffer, size_t capacity, const Args&... args)
{
    // 预留 1 字节给 NUL
    CharSink sink {buffer, capacity > 0 ? capacity - 1 : 0};
    FastPrintStream<CharSink> ps {sink};
    detail::write_all(ps, args...);
    ps << '\n';
    const auto len = sink.size();
    if (capacity > 0) { buffer[len < capacity ? len : capacity - 1] = '\0'; }
    return len;
}

// 写入 C 字符串缓冲区并补 NUL（安全版本）
template <typename... Args>
size_t fprint_to(char* buffer, size_t capacity, size_t* /*tag*/, const Args&... args) = delete;

// 写入 std::string（动态扩容）
template <typename... Args>
void fprint_to(std::string& target, const Args&... args)
{
    CharSink sink {target};
    FastPrintStream<CharSink> ps {sink};
    detail::write_all(ps, args...);
    ps << '\n';
}

// 写入 FILE*：先在栈缓冲拼好，再一次 fwrite
template <typename... Args>
size_t fprint(FILE* file, const Args&... args)
{
    char buffer[512];
    const auto len = fprint_to(buffer, sizeof(buffer), args...);
    return std::fwrite(buffer, 1, len, file);
}

} // namespace fastps
