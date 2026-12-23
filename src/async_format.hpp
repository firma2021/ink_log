#pragma once

// Step 05B 异步后端格式化路径：
// 默认生产实现为 mode 2（有界连续输出迭代器写入栈上 1024B 缓冲；内置 Pattern
// 字段走该路径，自定义 Pattern Field 回退到完整格式化路径）。
// mode 0/1/3/4 仅用于 Step 05B 对照基准（bench/11_async_format.cpp），
// 通过显式定义 INK_LOG_ASYNC_FORMAT_MODE 选择，不属于公开 API。
#ifndef INK_LOG_ASYNC_FORMAT_MODE
    #define INK_LOG_ASYNC_FORMAT_MODE 2
#endif

#include "format.hpp"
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
