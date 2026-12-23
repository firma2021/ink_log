// Step 05A: 同步格式化路径 A/B/C/D 隔离基准
//
// A: 当前实现——std::format / std::vformat 返回 std::string，移入 impl
// B: 复用缓冲区——thread_local std::string + std::format_to / std::vformat_to
// C: 固定缓冲区——栈上 1024B + std::format_to_n / 有界 output iterator，
//    超容量回退到拥有型 std::string（保留完整消息后再由 FormattedMsg 截断）
// D: std::println(FILE*, ...) 单 FILE 对照（仅宏路径；不作为默认实现）
//
// A/B/C 都走完整的同步日志路径：should_log -> 格式化 -> Pattern -> FormattedMsg
// -> Sink。计时使用 CountingSink（避免校验哈希污染热路径），另外用 CaptureSink
// 做完整输出字节校验和异常/长消息回归。D 直接写到与 A/B/C FileSink 对照相同的
// /dev/null FILE*，只为观察 std::println 单 Sink 路径的潜力。
//
// 输出字段：
//   RESULT ... cold_ns= p50_ns= p99_ns= max_ns= samples= calls=
//          allocs_per_msg= bytes= writes_ok= fallbacks=
//          verify_bytes= verify_checksum= verify_ok=
// p50/p99 是 batch 平均每条日志耗时（batch=1000，降低时钟开销占比），
// samples 是计时样本数（batches * rounds），calls 是实际日志调用数。

#include "step04_bench_common.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iterator>
#include <new>
#include <optional>
#include <print>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{

std::atomic<long long> g_allocations {0};
thread_local bool g_track_allocations = false;

} // namespace

void* operator new(std::size_t size)
{
    if (g_track_allocations) { g_allocations.fetch_add(1, std::memory_order_relaxed); }
    if (void* p = std::malloc(size)) { return p; }
    throw std::bad_alloc {};
}
void* operator new[](std::size_t size)
{
    if (g_track_allocations) { g_allocations.fetch_add(1, std::memory_order_relaxed); }
    if (void* p = std::malloc(size)) { return p; }
    throw std::bad_alloc {};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace
{

using namespace step04;

constexpr std::size_t kFixedBufferSize = FormattedMsg::BUFFER_SIZE;
std::atomic<unsigned long long> g_fallback_count {0};

std::string& tls_format_buffer()
{
    static thread_local std::string buffer;
    return buffer;
}

std::uint64_t checksum_of(std::string_view text) noexcept
{
    std::uint64_t hash = 1469598103934665603ULL;
    for (unsigned char c : text)
    {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}

enum class FormatVariant
{
    A,
    B,
    C,
};

enum class CallPath
{
    Macro,
    NoMacro,
};

enum class PatternId
{
    Minimal,
    Default,
    Full,
};

enum class PayloadId
{
    Int,
    IntDouble,
    ShortLiteral,
    ShortStr,
    Str64,
    Str256,
};

const char* variant_name(FormatVariant v)
{
    switch (v)
    {
    case FormatVariant::A:
        return "A";
    case FormatVariant::B:
        return "B";
    case FormatVariant::C:
        return "C";
    }
    return "?";
}

const char* path_name(CallPath p) { return p == CallPath::Macro ? "macro" : "nomacro"; }

const char* pattern_name(PatternId p)
{
    switch (p)
    {
    case PatternId::Minimal:
        return "minimal";
    case PatternId::Default:
        return "default";
    case PatternId::Full:
        return "full";
    }
    return "?";
}

const char* payload_name(PayloadId p)
{
    switch (p)
    {
    case PayloadId::Int:
        return "int";
    case PayloadId::IntDouble:
        return "int_double";
    case PayloadId::ShortLiteral:
        return "short_literal";
    case PayloadId::ShortStr:
        return "short_str";
    case PayloadId::Str64:
        return "str64";
    case PayloadId::Str256:
        return "str256";
    }
    return "?";
}

template <PatternId P>
struct PatternOf;

template <>
struct PatternOf<PatternId::Minimal>
{
    using type = MinimalPattern;
};
template <>
struct PatternOf<PatternId::Default>
{
    using type = DefaultPattern;
};
template <>
struct PatternOf<PatternId::Full>
{
    using type = FullPattern;
};

struct Payloads
{
    std::string s64 = std::string(64, 'x');
    std::string s256 = std::string(256, 'y');
    std::string_view sv_short = "short-text"; // 10B，低于 SSO 阈值
    std::string_view sv64 {s64};
    std::string_view sv256 {s256};
};

constexpr std::string_view kMacroLocText = "bench10_sync_format.cpp:1 in bench_sync_format";

// ============================================================
// Sink
// ============================================================

struct CountingSink
{
    std::uint64_t writes = 0;
    std::uint64_t bytes = 0;
    std::uint64_t flushes = 0;

    template <LogLevel Level>
    void write(const FormattedMsg& msg, ErrorHandler const&) noexcept
    {
        ++writes;
        bytes += static_cast<std::uint64_t>(msg.total_len);
    }

    void write(const FormattedMsg& msg, ErrorHandler const& handler) noexcept
    { write<LogLevel::info>(msg, handler); }

    void flush(ErrorHandler const&) noexcept { ++flushes; }
};

struct CaptureSink
{
    std::string out;
    std::uint64_t flushes = 0;

    template <LogLevel Level>
    void write(const FormattedMsg& msg, ErrorHandler const&) { out.append(msg.view()); }

    void write(const FormattedMsg& msg, ErrorHandler const& handler)
    { write<LogLevel::info>(msg, handler); }

    void flush(ErrorHandler const&) noexcept { ++flushes; }
};

struct DevNullSink
{
    FILE* fp = nullptr;
    std::uint64_t writes = 0;
    std::uint64_t bytes = 0;
    std::uint64_t flushes = 0;

    DevNullSink() = default;
    explicit DevNullSink(FILE* f) : fp(f) {}

    template <LogLevel Level>
    void write(const FormattedMsg& msg, ErrorHandler const& handler) noexcept
    {
        if (fp != nullptr)
        {
            write_stream_unlocked(msg.buf,
                                  1,
                                  static_cast<std::size_t>(msg.total_len),
                                  fp,
                                  handler);
        }
        ++writes;
        bytes += static_cast<std::uint64_t>(msg.total_len);
    }

    void write(const FormattedMsg& msg, ErrorHandler const& handler) noexcept
    { write<LogLevel::info>(msg, handler); }

    void flush(ErrorHandler const& handler) noexcept
    {
        if (fp != nullptr) { flush_stream_unlocked(fp, handler); }
        ++flushes;
    }
};

struct ProdSinkState
{
    std::uint64_t writes = 0;
    std::uint64_t bytes = 0;
};

struct ProdSink
{
    ProdSinkState* state = nullptr;

    ProdSink() = default;
    explicit ProdSink(ProdSinkState* s) : state(s) {}

    template <LogLevel Level>
    void write(const FormattedMsg& msg, ErrorHandler const&) noexcept
    {
        if (state != nullptr)
        {
            ++state->writes;
            state->bytes += static_cast<std::uint64_t>(msg.total_len);
        }
    }

    void write(const FormattedMsg& msg, ErrorHandler const& handler) noexcept
    { write<LogLevel::info>(msg, handler); }

    void flush(ErrorHandler const&) noexcept {}
};

// ============================================================
// 实验用同步引擎：忠实复刻 SyncLogger::impl 的单线程路径
// （should_log + FormattedMsg + Pattern + Sink + flush 检查）
// 只把消息入口分成 owned(std::string) / view(std::string_view)
// ============================================================

template <typename PatternT, typename SinkT>
class ProtoSyncLogger
{
public:
    explicit ProtoSyncLogger(SinkT sink = SinkT {}) : sink_(std::move(sink)) {}

    template <LogLevel Level>
    bool should_log(std::string_view fmt, SourceLocData loc_data) const
    {
        if (static_cast<unsigned char>(Level) <
            static_cast<unsigned char>(min_level_.load(std::memory_order_relaxed)))
        {
            return false;
        }
        for (const FilterFn& f : filters_)
        {
            if (!f(RecordInfo {Level, loc_data, fmt})) { return false; }
        }
        return true;
    }

    template <LogLevel Level>
    void emit_owned(SourceLocData loc_data, std::string msg)
    { render_and_sink<Level>(loc_data, msg); }

    template <LogLevel Level>
    void emit_view(SourceLocData loc_data, std::string_view msg)
    { render_and_sink<Level>(loc_data, msg); }

    void flush() { sink_.flush(current_error_handler()); }

    SinkT& sink() noexcept { return sink_; }
    const SinkT& sink() const noexcept { return sink_; }

private:
    ErrorHandler const& current_error_handler() const noexcept
    {
        if (error_handler_) { return error_handler_; }
        static ErrorHandler const default_handler {default_error_handler};
        return default_handler;
    }

    template <LogLevel Level>
    void render_and_sink(SourceLocData loc_data, std::string_view msg)
    {
        FormattedMsg fmt_msg;
        fmt_msg.level = Level;
        fmt_msg.header_len = 0;

        ErrorHandler const& handler = current_error_handler();
        const auto flush_threshold = flush_on_.load(std::memory_order_relaxed);
        const auto flush_period = flush_every_.load(std::memory_order_relaxed);
        const bool level_flush = flush_threshold.has_value() && Level >= *flush_threshold;

        FormatContext ctx {fmt_msg.buf,
                           fmt_msg.buf + FormattedMsg::BUFFER_SIZE - 1,
                           Level,
                           level_name(Level),
                           msg,
                           loc_data,
                           std::string_view {"bench10"},
                           fmt_msg.header_len};
        char* end = format_pattern(fmt_msg.buf, ctx, PatternT {});
        fmt_msg.total_len = static_cast<int>(end - fmt_msg.buf);
        if (fmt_msg.total_len < static_cast<int>(FormattedMsg::BUFFER_SIZE) - 1)
        {
            fmt_msg.buf[fmt_msg.total_len] = '\n';
            fmt_msg.total_len++;
        }
        sink_write<Level>(sink_, fmt_msg, handler);

        const bool count_flush =
            flush_period != 0 && ++written_since_flush_ >= flush_period;
        if (count_flush) { written_since_flush_ = 0; }
        if (level_flush || count_flush) { sink_.flush(handler); }
    }

    SinkT sink_;
    ErrorHandler error_handler_;
    std::atomic<LogLevel> min_level_ {LogLevel::info};
    std::atomic<std::optional<LogLevel>> flush_on_ {std::nullopt};
    std::atomic<std::size_t> flush_every_ {0};
    std::size_t written_since_flush_ = 0;
    std::vector<FilterFn> filters_;
};

template <PatternId P, typename SinkT>
using ProtoFor = ProtoSyncLogger<typename PatternOf<P>::type, SinkT>;

// ============================================================
// 有界输出迭代器：宏无宏路径 C 的固定缓冲区格式化
// （标准库没有 std::vformat_to_n，用固定栈缓冲区 + 计数溢出）
// ============================================================

struct FixedBufferOutput
{
    using difference_type = std::ptrdiff_t;
    using value_type = char;
    using pointer = char*;
    using reference = char&;
    using iterator_category = std::output_iterator_tag;

    char* buf = nullptr;
    std::size_t capacity = 0;
    std::size_t written = 0;
    std::size_t total = 0;

    FixedBufferOutput& operator=(char c) noexcept
    {
        if (written < capacity) { buf[written++] = c; }
        ++total;
        return *this;
    }

    FixedBufferOutput& operator*() noexcept { return *this; }
    FixedBufferOutput& operator++() noexcept { return *this; }
    FixedBufferOutput operator++(int) noexcept { return *this; }
};

// ============================================================
// 宏路径/无宏路径 dispatch
// ============================================================

template <FormatVariant V, LogLevel Level, typename LoggerT, typename... Args>
void macro_log(LoggerT& logger, SourceLocData loc_data, std::format_string<Args...> fmt,
               Args&&... args)
{
    if (!logger.template should_log<Level>(fmt.get(), loc_data)) { return; }

    if constexpr (V == FormatVariant::A)
    {
        logger.template emit_owned<Level>(loc_data,
                                          std::format(fmt, std::forward<Args>(args)...));
    }
    else if constexpr (V == FormatVariant::B)
    {
        std::string& buffer = tls_format_buffer();
        buffer.clear();
        std::format_to(std::back_inserter(buffer), fmt, std::forward<Args>(args)...);
        logger.template emit_view<Level>(loc_data, buffer);
    }
    else
    {
        char stack_buf[kFixedBufferSize];
        auto result = std::format_to_n(stack_buf,
                                       static_cast<std::ptrdiff_t>(kFixedBufferSize),
                                       fmt,
                                       std::forward<Args>(args)...);
        if (result.size <= static_cast<std::ptrdiff_t>(kFixedBufferSize))
        {
            logger.template emit_view<Level>(
                loc_data,
                std::string_view(stack_buf, static_cast<std::size_t>(result.size)));
        }
        else
        {
            g_fallback_count.fetch_add(1, std::memory_order_relaxed);
            logger.template emit_owned<Level>(
                loc_data, std::format(fmt, std::forward<Args>(args)...));
        }
    }
}

template <FormatVariant V, LogLevel Level, typename LoggerT, typename... Args>
void nomacro_log(LoggerT& logger, SourceLocData loc_data, std::string_view fmt, Args&&... args)
{
    if (!logger.template should_log<Level>(fmt, loc_data)) { return; }

    if constexpr (V == FormatVariant::A)
    {
        logger.template emit_owned<Level>(
            loc_data, std::vformat(fmt, std::make_format_args(args...)));
    }
    else if constexpr (V == FormatVariant::B)
    {
        std::string& buffer = tls_format_buffer();
        buffer.clear();
        std::vformat_to(std::back_inserter(buffer), fmt, std::make_format_args(args...));
        logger.template emit_view<Level>(loc_data, buffer);
    }
    else
    {
        char stack_buf[kFixedBufferSize];
        FixedBufferOutput out {stack_buf, kFixedBufferSize};
        auto result = std::vformat_to(out, fmt, std::make_format_args(args...));
        if (result.total <= kFixedBufferSize)
        {
            logger.template emit_view<Level>(
                loc_data, std::string_view(stack_buf, result.written));
        }
        else
        {
            g_fallback_count.fetch_add(1, std::memory_order_relaxed);
            logger.template emit_owned<Level>(
                loc_data, std::vformat(fmt, std::make_format_args(args...)));
        }
    }
}

template <FormatVariant V, LogLevel Level, typename LoggerT>
void nomacro_text_log(LoggerT& logger, SourceLocData loc_data, std::string_view msg)
{
    if (!logger.template should_log<Level>(msg, loc_data)) { return; }

    if constexpr (V == FormatVariant::A)
    {
        logger.template emit_owned<Level>(loc_data, std::string(msg));
    }
    else
    {
        // 纯文本无格式化；view 在同步调用返回前始终有效，并立即复制进 FormattedMsg
        logger.template emit_view<Level>(loc_data, msg);
    }
}

template <FormatVariant V, CallPath Path, PatternId Pid, PayloadId Pl, typename LoggerT>
void emit_one(LoggerT& logger, const Payloads& payloads, int i)
{
    static constexpr std::source_location kNoMacroLoc = std::source_location::current();
    SourceLocData macro_loc {kMacroLocText};
    SourceLocData nomacro_loc {kNoMacroLoc};

    if constexpr (Pl == PayloadId::Int)
    {
        if constexpr (Path == CallPath::Macro)
        {
            macro_log<V, LogLevel::info>(logger, macro_loc, "value {}", i);
        }
        else
        {
            nomacro_log<V, LogLevel::info>(logger, nomacro_loc, "value {}", i);
        }
    }
    else if constexpr (Pl == PayloadId::IntDouble)
    {
        if constexpr (Path == CallPath::Macro)
        {
            macro_log<V, LogLevel::info>(logger, macro_loc, "value {} {}", i, 1.25);
        }
        else
        {
            nomacro_log<V, LogLevel::info>(logger, nomacro_loc, "value {} {}", i, 1.25);
        }
    }
    else if constexpr (Pl == PayloadId::ShortLiteral)
    {
        if constexpr (Path == CallPath::Macro)
        {
            macro_log<V, LogLevel::info>(logger, macro_loc, "short literal message");
        }
        else
        {
            nomacro_text_log<V, LogLevel::info>(logger, nomacro_loc, "short literal message");
        }
    }
    else if constexpr (Pl == PayloadId::ShortStr)
    {
        if constexpr (Path == CallPath::Macro)
        {
            macro_log<V, LogLevel::info>(logger, macro_loc, "{}", payloads.sv_short);
        }
        else
        {
            nomacro_log<V, LogLevel::info>(logger, nomacro_loc, "{}", payloads.sv_short);
        }
    }
    else if constexpr (Pl == PayloadId::Str64)
    {
        if constexpr (Path == CallPath::Macro)
        {
            macro_log<V, LogLevel::info>(logger, macro_loc, "{}", payloads.sv64);
        }
        else
        {
            nomacro_log<V, LogLevel::info>(logger, nomacro_loc, "{}", payloads.sv64);
        }
    }
    else
    {
        if constexpr (Path == CallPath::Macro)
        {
            macro_log<V, LogLevel::info>(logger, macro_loc, "{}", payloads.sv256);
        }
        else
        {
            nomacro_log<V, LogLevel::info>(logger, nomacro_loc, "{}", payloads.sv256);
        }
    }
}

// ============================================================
// 验证输出
// ============================================================

template <PayloadId Pl>
std::string payload_message(const Payloads& payloads, int i)
{
    if constexpr (Pl == PayloadId::Int) { return std::format("value {}", i); }
    else if constexpr (Pl == PayloadId::IntDouble)
    {
        return std::format("value {} {}", i, 1.25);
    }
    else if constexpr (Pl == PayloadId::ShortLiteral)
    {
        return "short literal message";
    }
    else if constexpr (Pl == PayloadId::ShortStr)
    {
        return std::string(payloads.sv_short);
    }
    else if constexpr (Pl == PayloadId::Str64)
    {
        return std::string(payloads.sv64);
    }
    else
    {
        return std::string(payloads.sv256);
    }
}

bool validate_output(PatternId pattern,
                     std::string_view captured,
                     const std::vector<std::string>& messages)
{
    if (pattern == PatternId::Minimal)
    {
        std::string expected;
        for (const auto& msg : messages) { expected += "INFO: " + msg + "\n"; }
        return captured == expected;
    }

    if (pattern == PatternId::Default)
    {
        std::size_t pos = 0;
        for (const auto& msg : messages)
        {
            const auto nl = captured.find('\n', pos);
            if (nl == std::string_view::npos) { return false; }
            const auto line = captured.substr(pos, nl - pos + 1);
            // "[" + 23 字符时间 + "] [INFO] " + msg + "\n"
            constexpr std::size_t prefix_len = 1 + 23 + 3 + 4 + 2;
            if (line.size() != prefix_len + msg.size() + 1) { return false; }
            if (line[0] != '[' || line[24] != ']' || line[25] != ' ' || line[26] != '[' ||
                line[31] != ']' || line[32] != ' ')
            {
                return false;
            }
            const std::string suffix = "] [INFO] " + msg + "\n";
            if (!line.ends_with(suffix)) { return false; }
            pos = nl + 1;
        }
        return pos == captured.size();
    }

    // FullPattern: [time] [INFO] [tid] loc: msg\n
    std::size_t pos = 0;
    for (const auto& msg : messages)
    {
        const auto nl = captured.find('\n', pos);
        if (nl == std::string_view::npos) { return false; }
        const auto line = captured.substr(pos, nl - pos + 1);
        if (line.size() < 1 + 23 + 3 + 4 + 3 + 1) { return false; }
        if (line[0] != '[' || line[24] != ']' || line[25] != ' ' || line[26] != '[' ||
            line[31] != ']')
        {
            return false;
        }
        const auto tid_open = line.find("[", 32);
        if (tid_open == std::string_view::npos) { return false; }
        const auto tid_close = line.find("] ", tid_open);
        if (tid_close == std::string_view::npos) { return false; }
        if (tid_close == tid_open + 1) { return false; } // 空 tid
        const auto tail = line.substr(tid_close + 2);
        const auto colon = tail.rfind(": ");
        if (colon == std::string_view::npos) { return false; }
        if (tail.substr(colon + 2) != msg + "\n") { return false; }
        if (colon == 0) { return false; } // 空 loc
        pos = nl + 1;
    }
    return pos == captured.size();
}

struct VerifyResult
{
    std::size_t bytes = 0;
    std::uint64_t checksum = 0;
    bool ok = false;
};

template <FormatVariant V, CallPath Path, PatternId Pid, PayloadId Pl>
VerifyResult verify_one(const Payloads& payloads, int count, FILE* dump)
{
    ProtoFor<Pid, CaptureSink> logger {};
    for (int i = 0; i < count; ++i)
    {
        emit_one<V, Path, Pid, Pl>(logger, payloads, i);
    }
    const auto& captured = logger.sink().out;
    std::vector<std::string> messages;
    messages.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) { messages.push_back(payload_message<Pl>(payloads, i)); }
    VerifyResult result;
    result.bytes = captured.size();
    result.checksum = checksum_of(captured);
    result.ok = validate_output(Pid, captured, messages);
    if (dump != nullptr)
    {
        std::fprintf(dump,
                     "=== variant=%s path=%s pattern=%s payload=%s ===\n",
                     variant_name(V),
                     path_name(Path),
                     pattern_name(Pid),
                     payload_name(Pl));
        std::fwrite(captured.data(), 1, captured.size(), dump);
        if (captured.empty() || captured.back() != '\n') { std::fputc('\n', dump); }
    }
    return result;
}

// ============================================================
// 计时/分配测量（A/B/C 完整同步路径，Null 或 /dev/null FILE Sink）
// ============================================================

template <FormatVariant V, CallPath Path, PatternId Pid, PayloadId Pl, bool FileSink>
void run_one_common(const Payloads& payloads,
                    int messages,
                    int rounds,
                    int batch_size,
                    bool do_verify,
                    FILE* dump)
{
    FILE* fp = nullptr;
    if constexpr (FileSink)
    {
        fp = std::fopen("/dev/null", "wb");
        if (fp == nullptr)
        {
            std::perror("fopen /dev/null");
            return;
        }
    }
    using SinkT = std::conditional_t<FileSink, DevNullSink, CountingSink>;
    auto logger = [&]() -> ProtoFor<Pid, SinkT>
    {
        if constexpr (FileSink) { return ProtoFor<Pid, SinkT> {DevNullSink {fp}}; }
        else
        {
            return ProtoFor<Pid, SinkT> {};
        }
    }();

    auto emit_batch = [&](int count)
    {
        for (int i = 0; i < count; ++i)
        {
            emit_one<V, Path, Pid, Pl>(logger, payloads, i);
        }
    };

    const int cold_count = std::min(batch_size, messages);
    const auto c0 = now();
    emit_batch(cold_count);
    const auto c1 = now();
    const double cold_ns = elapsed_ns(c0, c1) / cold_count;

    logger.sink().writes = 0;
    logger.sink().bytes = 0;
    logger.sink().flushes = 0;
    g_fallback_count.store(0, std::memory_order_relaxed);

    std::vector<double> samples;
    const int batches_per_round = (messages + batch_size - 1) / batch_size;
    samples.reserve(static_cast<std::size_t>(rounds) *
                    static_cast<std::size_t>(batches_per_round));

    for (int r = 0; r < rounds; ++r)
    {
        int remaining = messages;
        while (remaining > 0)
        {
            const int n = std::min(batch_size, remaining);
            const auto t0 = now();
            emit_batch(n);
            const auto t1 = now();
            samples.push_back(elapsed_ns(t0, t1) / n);
            remaining -= n;
        }
    }
    const auto summary = summarize(samples);
    const auto fallbacks = g_fallback_count.load(std::memory_order_relaxed);
    const bool writes_ok = logger.sink().writes ==
                           static_cast<std::uint64_t>(messages) *
                               static_cast<std::uint64_t>(rounds);
    const std::uint64_t steady_bytes = logger.sink().bytes;

    const int alloc_messages = std::min(messages, 20000);
    double allocs_per_msg = 0;
    if (alloc_messages > 0)
    {
        g_allocations.store(0, std::memory_order_relaxed);
        g_track_allocations = true;
        emit_batch(alloc_messages);
        g_track_allocations = false;
        allocs_per_msg = static_cast<double>(g_allocations.load(std::memory_order_relaxed)) /
                         alloc_messages;
    }

    VerifyResult verify;
    if (do_verify) { verify = verify_one<V, Path, Pid, Pl>(payloads, 4, dump); }

    std::printf("RESULT variant=%s path=%s pattern=%s payload=%s sink=%s messages=%d "
                "rounds=%d batch=%d samples=%zu calls=%lld cold_ns=%.2f p50_ns=%.2f "
                "p99_ns=%.2f max_ns=%.2f allocs_per_msg=%.4f bytes=%llu writes_ok=%d "
                "fallbacks=%llu verify_bytes=%zu verify_checksum=%016llx verify_ok=%d\n",
                variant_name(V),
                path_name(Path),
                pattern_name(Pid),
                payload_name(Pl),
                FileSink ? "devnull" : "null",
                messages,
                rounds,
                batch_size,
                summary.samples,
                static_cast<long long>(messages) * rounds,
                cold_ns,
                summary.p50,
                summary.p99,
                summary.max,
                allocs_per_msg,
                static_cast<unsigned long long>(steady_bytes),
                writes_ok ? 1 : 0,
                static_cast<unsigned long long>(fallbacks),
                verify.bytes,
                static_cast<unsigned long long>(verify.checksum),
                verify.ok ? 1 : 0);
    if constexpr (FileSink)
    {
        std::fflush(fp);
        std::fclose(fp);
    }
}

// ============================================================
// D: std::println(FILE*, ...) 单 FILE 对照（宏路径）
// ============================================================

template <PatternId Pid, PayloadId Pl>
void emit_d(FILE* fp, const Payloads& payloads, int i)
{
    if constexpr (Pid == PatternId::Minimal)
    {
        if constexpr (Pl == PayloadId::Int) { std::println(fp, "INFO: value {}", i); }
        else if constexpr (Pl == PayloadId::IntDouble)
        {
            std::println(fp, "INFO: value {} {}", i, 1.25);
        }
        else if constexpr (Pl == PayloadId::ShortLiteral)
        {
            std::println(fp, "INFO: short literal message");
        }
        else if constexpr (Pl == PayloadId::ShortStr)
        {
            std::println(fp, "INFO: {}", payloads.sv_short);
        }
        else if constexpr (Pl == PayloadId::Str64)
        {
            std::println(fp, "INFO: {}", payloads.sv64);
        }
        else
        {
            std::println(fp, "INFO: {}", payloads.sv256);
        }
    }
    else if constexpr (Pid == PatternId::Default)
    {
        char tbuf[24];
        char* tend = TimeFormatter::format_to(tbuf, std::chrono::system_clock::now());
        std::string_view ts {tbuf, static_cast<std::size_t>(tend - tbuf)};
        if constexpr (Pl == PayloadId::Int) { std::println(fp, "[{}] [INFO] value {}", ts, i); }
        else if constexpr (Pl == PayloadId::IntDouble)
        {
            std::println(fp, "[{}] [INFO] value {} {}", ts, i, 1.25);
        }
        else if constexpr (Pl == PayloadId::ShortLiteral)
        {
            std::println(fp, "[{}] [INFO] short literal message", ts);
        }
        else if constexpr (Pl == PayloadId::ShortStr)
        {
            std::println(fp, "[{}] [INFO] {}", ts, payloads.sv_short);
        }
        else if constexpr (Pl == PayloadId::Str64)
        {
            std::println(fp, "[{}] [INFO] {}", ts, payloads.sv64);
        }
        else
        {
            std::println(fp, "[{}] [INFO] {}", ts, payloads.sv256);
        }
    }
    else
    {
        char tbuf[24];
        char* tend = TimeFormatter::format_to(tbuf, std::chrono::system_clock::now());
        std::string_view ts {tbuf, static_cast<std::size_t>(tend - tbuf)};
        const auto tid = thread_id();
        if constexpr (Pl == PayloadId::Int)
        {
            std::println(fp, "[{}] [INFO] [{}] {}: value {}", ts, tid, kMacroLocText, i);
        }
        else if constexpr (Pl == PayloadId::IntDouble)
        {
            std::println(fp, "[{}] [INFO] [{}] {}: value {} {}",
                         ts, tid, kMacroLocText, i, 1.25);
        }
        else if constexpr (Pl == PayloadId::ShortLiteral)
        {
            std::println(fp, "[{}] [INFO] [{}] {}: short literal message",
                         ts, tid, kMacroLocText);
        }
        else if constexpr (Pl == PayloadId::ShortStr)
        {
            std::println(fp, "[{}] [INFO] [{}] {}: {}", ts, tid, kMacroLocText, payloads.sv_short);
        }
        else if constexpr (Pl == PayloadId::Str64)
        {
            std::println(fp, "[{}] [INFO] [{}] {}: {}", ts, tid, kMacroLocText, payloads.sv64);
        }
        else
        {
            std::println(fp, "[{}] [INFO] [{}] {}: {}", ts, tid, kMacroLocText, payloads.sv256);
        }
    }
}

template <PatternId Pid, PayloadId Pl>
VerifyResult verify_d(const Payloads& payloads, int count, FILE* dump)
{
    FILE* tmp = std::tmpfile();
    if (tmp == nullptr)
    {
        std::perror("tmpfile");
        return {};
    }
    for (int i = 0; i < count; ++i) { emit_d<Pid, Pl>(tmp, payloads, i); }
    std::fflush(tmp);
    std::rewind(tmp);
    std::string captured;
    char chunk[1024];
    for (;;)
    {
        const std::size_t n = std::fread(chunk, 1, sizeof(chunk), tmp);
        if (n == 0) { break; }
        captured.append(chunk, n);
    }
    std::fclose(tmp);

    std::vector<std::string> messages;
    messages.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) { messages.push_back(payload_message<Pl>(payloads, i)); }
    VerifyResult result;
    result.bytes = captured.size();
    result.checksum = checksum_of(captured);
    result.ok = validate_output(Pid, captured, messages);
    if (dump != nullptr)
    {
        std::fprintf(dump,
                     "=== variant=D path=macro pattern=%s payload=%s ===\n",
                     pattern_name(Pid),
                     payload_name(Pl));
        std::fwrite(captured.data(), 1, captured.size(), dump);
    }
    return result;
}

template <PatternId Pid, PayloadId Pl>
void run_d_one(const Payloads& payloads,
               int messages,
               int rounds,
               int batch_size,
               bool do_verify,
               FILE* dump)
{
    FILE* fp = std::fopen("/dev/null", "wb");
    if (fp == nullptr)
    {
        std::perror("fopen /dev/null");
        return;
    }
    auto emit_batch = [&](int count)
    {
        for (int i = 0; i < count; ++i) { emit_d<Pid, Pl>(fp, payloads, i); }
    };

    const int cold_count = std::min(batch_size, messages);
    const auto c0 = now();
    emit_batch(cold_count);
    const auto c1 = now();
    const double cold_ns = elapsed_ns(c0, c1) / cold_count;

    std::vector<double> samples;
    const int batches_per_round = (messages + batch_size - 1) / batch_size;
    samples.reserve(static_cast<std::size_t>(rounds) *
                    static_cast<std::size_t>(batches_per_round));
    for (int r = 0; r < rounds; ++r)
    {
        int remaining = messages;
        while (remaining > 0)
        {
            const int n = std::min(batch_size, remaining);
            const auto t0 = now();
            emit_batch(n);
            const auto t1 = now();
            samples.push_back(elapsed_ns(t0, t1) / n);
            remaining -= n;
        }
    }
    const auto summary = summarize(samples);
    std::fflush(fp);
    std::fclose(fp);

    const int alloc_messages = std::min(messages, 20000);
    double allocs_per_msg = 0;
    FILE* alloc_fp = std::fopen("/dev/null", "wb");
    if (alloc_fp != nullptr)
    {
        // 预热 FILE 缓冲，不计入
        emit_d<Pid, Pl>(alloc_fp, payloads, 0);
        g_allocations.store(0, std::memory_order_relaxed);
        g_track_allocations = true;
        for (int i = 0; i < alloc_messages; ++i)
        {
            emit_d<Pid, Pl>(alloc_fp, payloads, i);
        }
        g_track_allocations = false;
        allocs_per_msg = static_cast<double>(g_allocations.load(std::memory_order_relaxed)) /
                         alloc_messages;
        std::fflush(alloc_fp);
        std::fclose(alloc_fp);
    }

    VerifyResult verify;
    if (do_verify) { verify = verify_d<Pid, Pl>(payloads, 4, dump); }

    std::printf("RESULT variant=D path=macro pattern=%s payload=%s sink=devnull messages=%d "
                "rounds=%d batch=%d samples=%zu calls=%lld cold_ns=%.2f p50_ns=%.2f "
                "p99_ns=%.2f max_ns=%.2f allocs_per_msg=%.4f verify_bytes=%zu "
                "verify_checksum=%016llx verify_ok=%d\n",
                pattern_name(Pid),
                payload_name(Pl),
                messages,
                rounds,
                batch_size,
                summary.samples,
                static_cast<long long>(messages) * rounds,
                cold_ns,
                summary.p50,
                summary.p99,
                summary.max,
                allocs_per_msg,
                verify.bytes,
                static_cast<unsigned long long>(verify.checksum),
                verify.ok ? 1 : 0);
}

// ============================================================
// 生产路径完整同步调用对照（旧路径模拟 vs 新实现）
// 使用真实 LoggerPipe/SyncLogger/Sink；旧路径模拟改前 log_dispatch/log_impl：
//   std::format / std::vformat -> impl(std::string)
// ============================================================

template <LogLevel Level, typename LoggerT, typename... Args>
void legacy_macro_log(LoggerT& logger,
                      SourceLocData loc_data,
                      std::format_string<Args...> fmt,
                      Args&&... args)
{
    if (!logger.template should_log<Level>(fmt.get(), loc_data)) { return; }
    logger.template impl<Level>(loc_data,
                                std::format(fmt, std::forward<Args>(args)...));
}

template <LogLevel Level, typename LoggerT, typename... Args>
void legacy_nomacro_log(LoggerT& logger,
                        SourceLocData loc_data,
                        std::string_view fmt,
                        Args&&... args)
{
    logger.ensure_materialized();
    auto& engine = logger.engine();
    if (!engine.template should_log<Level>(fmt, loc_data)) { return; }
    engine.template impl<Level>(loc_data, std::vformat(fmt, std::make_format_args(args...)));
}

template <LogLevel Level, typename LoggerT>
void legacy_nomacro_text(LoggerT& logger, SourceLocData loc_data, std::string_view msg)
{
    logger.ensure_materialized();
    auto& engine = logger.engine();
    if (!engine.template should_log<Level>(msg, loc_data)) { return; }
    engine.template impl<Level>(loc_data, std::string(msg));
}

template <bool Legacy, CallPath Path, PatternId Pid, PayloadId Pl, typename LoggerT>
void emit_prod_one(LoggerT& logger, const Payloads& payloads, int i)
{
    if constexpr (Path == CallPath::Macro)
    {
        if constexpr (Legacy)
        {
            SourceLocData loc {kMacroLocText};
            if constexpr (Pl == PayloadId::Int)
            {
                legacy_macro_log<LogLevel::info>(logger, loc, "value {}", i);
            }
            else if constexpr (Pl == PayloadId::IntDouble)
            {
                legacy_macro_log<LogLevel::info>(logger, loc, "value {} {}", i, 1.25);
            }
            else if constexpr (Pl == PayloadId::ShortLiteral)
            {
                legacy_macro_log<LogLevel::info>(logger, loc, "short literal message");
            }
            else if constexpr (Pl == PayloadId::ShortStr)
            {
                legacy_macro_log<LogLevel::info>(logger, loc, "{}", payloads.sv_short);
            }
            else if constexpr (Pl == PayloadId::Str64)
            {
                legacy_macro_log<LogLevel::info>(logger, loc, "{}", payloads.sv64);
            }
            else
            {
                legacy_macro_log<LogLevel::info>(logger, loc, "{}", payloads.sv256);
            }
        }
        else
        {
            if constexpr (Pl == PayloadId::Int) { LOG_INFO(logger, "value {}", i); }
            else if constexpr (Pl == PayloadId::IntDouble)
            {
                LOG_INFO(logger, "value {} {}", i, 1.25);
            }
            else if constexpr (Pl == PayloadId::ShortLiteral)
            {
                LOG_INFO(logger, "short literal message");
            }
            else if constexpr (Pl == PayloadId::ShortStr)
            {
                LOG_INFO(logger, "{}", payloads.sv_short);
            }
            else if constexpr (Pl == PayloadId::Str64)
            {
                LOG_INFO(logger, "{}", payloads.sv64);
            }
            else
            {
                LOG_INFO(logger, "{}", payloads.sv256);
            }
        }
    }
    else
    {
        static constexpr std::source_location kLoc = std::source_location::current();
        if constexpr (Legacy)
        {
            SourceLocData loc {kLoc};
            if constexpr (Pl == PayloadId::Int)
            {
                legacy_nomacro_log<LogLevel::info>(logger, loc, "value {}", i);
            }
            else if constexpr (Pl == PayloadId::IntDouble)
            {
                legacy_nomacro_log<LogLevel::info>(logger, loc, "value {} {}", i, 1.25);
            }
            else if constexpr (Pl == PayloadId::ShortLiteral)
            {
                legacy_nomacro_text<LogLevel::info>(logger, loc, "short literal message");
            }
            else if constexpr (Pl == PayloadId::ShortStr)
            {
                legacy_nomacro_log<LogLevel::info>(logger, loc, "{}", payloads.sv_short);
            }
            else if constexpr (Pl == PayloadId::Str64)
            {
                legacy_nomacro_log<LogLevel::info>(logger, loc, "{}", payloads.sv64);
            }
            else
            {
                legacy_nomacro_log<LogLevel::info>(logger, loc, "{}", payloads.sv256);
            }
        }
        else
        {
            if constexpr (Pl == PayloadId::Int) { logger.info("value {}", i); }
            else if constexpr (Pl == PayloadId::IntDouble)
            {
                logger.info("value {} {}", i, 1.25);
            }
            else if constexpr (Pl == PayloadId::ShortLiteral)
            {
                logger.info("short literal message");
            }
            else if constexpr (Pl == PayloadId::ShortStr)
            {
                logger.info("{}", payloads.sv_short);
            }
            else if constexpr (Pl == PayloadId::Str64)
            {
                logger.info("{}", payloads.sv64);
            }
            else
            {
                logger.info("{}", payloads.sv256);
            }
        }
    }
}

template <bool Legacy, CallPath Path, PatternId Pid, PayloadId Pl>
void run_prod_one(const Payloads& payloads,
                  int messages,
                  int rounds,
                  int batch_size)
{
    ProdSinkState state;
    auto logger = sync_logger<ThreadSafe::False, "prod_bench">() |
                  typename PatternOf<Pid>::type {} | ProdSink {&state};

    auto emit_batch = [&](int count)
    {
        for (int i = 0; i < count; ++i)
        {
            emit_prod_one<Legacy, Path, Pid, Pl>(logger, payloads, i);
        }
    };

    const int cold_count = std::min(batch_size, messages);
    const auto c0 = now();
    emit_batch(cold_count);
    const auto c1 = now();
    const double cold_ns = elapsed_ns(c0, c1) / cold_count;

    state.writes = 0;
    state.bytes = 0;
    std::vector<double> samples;
    const int batches_per_round = (messages + batch_size - 1) / batch_size;
    samples.reserve(static_cast<std::size_t>(rounds) *
                    static_cast<std::size_t>(batches_per_round));
    for (int r = 0; r < rounds; ++r)
    {
        int remaining = messages;
        while (remaining > 0)
        {
            const int n = std::min(batch_size, remaining);
            const auto t0 = now();
            emit_batch(n);
            const auto t1 = now();
            samples.push_back(elapsed_ns(t0, t1) / n);
            remaining -= n;
        }
    }
    const auto summary = summarize(samples);
    const bool writes_ok = state.writes ==
                           static_cast<std::uint64_t>(messages) *
                               static_cast<std::uint64_t>(rounds);
    const auto steady_bytes = state.bytes;

    const int alloc_messages = std::min(messages, 20000);
    g_allocations.store(0, std::memory_order_relaxed);
    g_track_allocations = true;
    emit_batch(alloc_messages);
    g_track_allocations = false;
    const double allocs_per_msg =
        static_cast<double>(g_allocations.load(std::memory_order_relaxed)) / alloc_messages;

    std::printf("PROD variant=%s path=%s pattern=%s payload=%s messages=%d rounds=%d "
                "batch=%d samples=%zu calls=%lld cold_ns=%.2f p50_ns=%.2f p99_ns=%.2f "
                "max_ns=%.2f allocs_per_msg=%.4f bytes=%llu writes_ok=%d\n",
                Legacy ? "old" : "new",
                path_name(Path),
                pattern_name(Pid),
                payload_name(Pl),
                messages,
                rounds,
                batch_size,
                summary.samples,
                static_cast<long long>(messages) * rounds,
                cold_ns,
                summary.p50,
                summary.p99,
                summary.max,
                allocs_per_msg,
                static_cast<unsigned long long>(steady_bytes),
                writes_ok ? 1 : 0);
}

template <PatternId Pid, PayloadId Pl>
void dispatch_prod_payload(const Payloads& payloads,
                           int messages,
                           int rounds,
                           int batch_size)
{
    run_prod_one<true, CallPath::Macro, Pid, Pl>(payloads, messages, rounds, batch_size);
    run_prod_one<false, CallPath::Macro, Pid, Pl>(payloads, messages, rounds, batch_size);
    run_prod_one<true, CallPath::NoMacro, Pid, Pl>(payloads, messages, rounds, batch_size);
    run_prod_one<false, CallPath::NoMacro, Pid, Pl>(payloads, messages, rounds, batch_size);
}

template <PatternId Pid>
void dispatch_prod_pattern(const Payloads& payloads,
                           int messages,
                           int rounds,
                           int batch_size)
{
    dispatch_prod_payload<Pid, PayloadId::Int>(payloads, messages, rounds, batch_size);
    dispatch_prod_payload<Pid, PayloadId::IntDouble>(payloads, messages, rounds, batch_size);
    dispatch_prod_payload<Pid, PayloadId::ShortLiteral>(payloads, messages, rounds, batch_size);
    dispatch_prod_payload<Pid, PayloadId::ShortStr>(payloads, messages, rounds, batch_size);
    dispatch_prod_payload<Pid, PayloadId::Str64>(payloads, messages, rounds, batch_size);
    dispatch_prod_payload<Pid, PayloadId::Str256>(payloads, messages, rounds, batch_size);
}

void run_prod_matrix(const Payloads& payloads,
                     int messages,
                     int rounds,
                     int batch_size)
{
    dispatch_prod_pattern<PatternId::Minimal>(payloads, messages, rounds, batch_size);
    dispatch_prod_pattern<PatternId::Default>(payloads, messages, rounds, batch_size);
    dispatch_prod_pattern<PatternId::Full>(payloads, messages, rounds, batch_size);
}

// ============================================================
// 分发矩阵：按同一场景相邻运行 A/B/C（各自变体），减少 CPU 频率漂移偏差
// ============================================================

template <CallPath Path, PatternId Pid, PayloadId Pl>
void dispatch_variants_payload(const Payloads& payloads,
                               int messages,
                               int rounds,
                               int batch_size,
                               bool do_verify,
                               FILE* dump)
{
    run_one_common<FormatVariant::A, Path, Pid, Pl, false>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    run_one_common<FormatVariant::B, Path, Pid, Pl, false>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    run_one_common<FormatVariant::C, Path, Pid, Pl, false>(
        payloads, messages, rounds, batch_size, do_verify, dump);
}

template <CallPath Path, PatternId Pid>
void dispatch_variants_pattern(const Payloads& payloads,
                               int messages,
                               int rounds,
                               int batch_size,
                               bool do_verify,
                               FILE* dump)
{
    dispatch_variants_payload<Path, Pid, PayloadId::Int>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    dispatch_variants_payload<Path, Pid, PayloadId::IntDouble>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    dispatch_variants_payload<Path, Pid, PayloadId::ShortLiteral>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    dispatch_variants_payload<Path, Pid, PayloadId::ShortStr>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    dispatch_variants_payload<Path, Pid, PayloadId::Str64>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    dispatch_variants_payload<Path, Pid, PayloadId::Str256>(
        payloads, messages, rounds, batch_size, do_verify, dump);
}

template <CallPath Path>
void dispatch_null_path(const Payloads& payloads,
                        int messages,
                        int rounds,
                        int batch_size,
                        bool do_verify,
                        FILE* dump)
{
    dispatch_variants_pattern<Path, PatternId::Minimal>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    dispatch_variants_pattern<Path, PatternId::Default>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    dispatch_variants_pattern<Path, PatternId::Full>(
        payloads, messages, rounds, batch_size, do_verify, dump);
}

template <PatternId Pid, PayloadId Pl>
void dispatch_file_scenario(const Payloads& payloads,
                            int messages,
                            int rounds,
                            int batch_size,
                            bool do_verify,
                            FILE* dump)
{
    run_one_common<FormatVariant::A, CallPath::Macro, Pid, Pl, true>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    run_one_common<FormatVariant::B, CallPath::Macro, Pid, Pl, true>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    run_one_common<FormatVariant::C, CallPath::Macro, Pid, Pl, true>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    run_d_one<Pid, Pl>(payloads, messages, rounds, batch_size, do_verify, dump);
}

template <PatternId Pid>
void dispatch_file_pattern(const Payloads& payloads,
                           int messages,
                           int rounds,
                           int batch_size,
                           bool do_verify,
                           FILE* dump)
{
    dispatch_file_scenario<Pid, PayloadId::Int>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    dispatch_file_scenario<Pid, PayloadId::IntDouble>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    dispatch_file_scenario<Pid, PayloadId::ShortLiteral>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    dispatch_file_scenario<Pid, PayloadId::ShortStr>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    dispatch_file_scenario<Pid, PayloadId::Str64>(
        payloads, messages, rounds, batch_size, do_verify, dump);
    dispatch_file_scenario<Pid, PayloadId::Str256>(
        payloads, messages, rounds, batch_size, do_verify, dump);
}

void warm_up_cpu()
{
    ProtoFor<PatternId::Minimal, CountingSink> logger {};
    for (int i = 0; i < 1500000; ++i)
    {
        macro_log<FormatVariant::A, LogLevel::info>(
            logger, SourceLocData {kMacroLocText}, "value {} {}", i, 1.25);
    }
}

// ============================================================
// 行为验证：长消息 / 异常 / 宏与无宏输出一致性
// ============================================================

struct ThrowingValue
{};

} // namespace

template <>
struct std::formatter<ThrowingValue> : std::formatter<std::string_view>
{
    template <typename Context>
    auto format(const ThrowingValue&, Context& ctx) const -> decltype(ctx.out())
    {
        throw std::runtime_error {"formatter boom"};
    }
};

namespace
{

template <FormatVariant V, CallPath Path, PatternId Pid>
void run_one_long(std::string_view payload,
                  int length,
                  const std::string& minimal_baseline,
                  FILE* dump)
{
    ProtoFor<Pid, CountingSink> logger {};

    auto emit_to = [&](auto& target)
    {
        if constexpr (Path == CallPath::Macro)
        {
            macro_log<V, LogLevel::info>(
                target, SourceLocData {kMacroLocText}, "{}", payload);
        }
        else
        {
            static constexpr std::source_location kLoc = std::source_location::current();
            nomacro_log<V, LogLevel::info>(target, SourceLocData {kLoc}, "{}", payload);
        }
    };

    g_allocations.store(0, std::memory_order_relaxed);
    g_fallback_count.store(0, std::memory_order_relaxed);
    g_track_allocations = true;
    emit_to(logger);
    g_track_allocations = false;
    const int first_allocs = static_cast<int>(g_allocations.load(std::memory_order_relaxed));
    const int first_fallbacks =
        static_cast<int>(g_fallback_count.load(std::memory_order_relaxed));

    g_allocations.store(0, std::memory_order_relaxed);
    g_fallback_count.store(0, std::memory_order_relaxed);
    g_track_allocations = true;
    for (int i = 0; i < 8; ++i) { emit_to(logger); }
    g_track_allocations = false;
    const int steady_allocs = static_cast<int>(g_allocations.load(std::memory_order_relaxed));
    const int steady_fallbacks =
        static_cast<int>(g_fallback_count.load(std::memory_order_relaxed));

    ProtoFor<Pid, CaptureSink> capture_logger {};
    emit_to(capture_logger);
    const auto& out = capture_logger.sink().out;
    const bool has_marker = out.find("<truncated>") != std::string::npos;
    const bool ends_newline = !out.empty() && out.back() == '\n';
    const bool baseline_equal =
        Pid == PatternId::Minimal ? (out == minimal_baseline)
                                  : (has_marker && ends_newline &&
                                     out.find("INFO") != std::string::npos);
    std::printf("LONG variant=%s path=%s pattern=%s length=%d output_bytes=%zu "
                "checksum=%016llx baseline_equal=%d has_marker=%d ends_newline=%d "
                "fallbacks_first=%d fallbacks_steady8=%d first_allocs=%d steady8_allocs=%d\n",
                variant_name(V),
                path_name(Path),
                pattern_name(Pid),
                length,
                out.size(),
                static_cast<unsigned long long>(checksum_of(out)),
                baseline_equal ? 1 : 0,
                has_marker ? 1 : 0,
                ends_newline ? 1 : 0,
                first_fallbacks,
                steady_fallbacks,
                first_allocs,
                steady_allocs);
    if (dump != nullptr)
    {
        std::fprintf(dump,
                     "=== LONG variant=%s path=%s pattern=%s length=%d ===\n",
                     variant_name(V),
                     path_name(Path),
                     pattern_name(Pid),
                     length);
        std::fwrite(out.data(), 1, out.size(), dump);
    }
}

template <FormatVariant V, CallPath Path>
void run_long_for_path(std::string_view payload,
                       int length,
                       const std::string& minimal_baseline,
                       FILE* dump)
{
    run_one_long<V, Path, PatternId::Minimal>(payload, length, minimal_baseline, dump);
    run_one_long<V, Path, PatternId::Default>(payload, length, minimal_baseline, dump);
    run_one_long<V, Path, PatternId::Full>(payload, length, minimal_baseline, dump);
}

template <FormatVariant V>
void run_long_for_variant(std::string_view payload,
                          int length,
                          const std::string& minimal_baseline,
                          FILE* dump)
{
    run_long_for_path<V, CallPath::Macro>(payload, length, minimal_baseline, dump);
    run_long_for_path<V, CallPath::NoMacro>(payload, length, minimal_baseline, dump);
}

template <FormatVariant V, CallPath Path>
void run_exception_one()
{
    ProtoFor<PatternId::Minimal, CaptureSink> logger {};
    bool thrown = false;
    std::string what;
    try
    {
        ThrowingValue tv;
        if constexpr (Path == CallPath::Macro)
        {
            macro_log<V, LogLevel::info>(
                logger, SourceLocData {kMacroLocText}, "boom {}", tv);
        }
        else
        {
            static constexpr std::source_location kLoc = std::source_location::current();
            nomacro_log<V, LogLevel::info>(logger, SourceLocData {kLoc}, "boom {}", tv);
        }
    }
    catch (const std::runtime_error& e)
    {
        thrown = true;
        what = e.what();
    }
    const bool wrote_on_throw = !logger.sink().out.empty();

    bool recovered = false;
    try
    {
        if constexpr (Path == CallPath::Macro)
        {
            macro_log<V, LogLevel::info>(
                logger, SourceLocData {kMacroLocText}, "recovered {}", 7);
        }
        else
        {
            static constexpr std::source_location kLoc = std::source_location::current();
            nomacro_log<V, LogLevel::info>(logger, SourceLocData {kLoc}, "recovered {}", 7);
        }
        recovered = logger.sink().out == "INFO: recovered 7\n";
    }
    catch (...) {}

    std::printf("EXCEPTION variant=%s path=%s thrown=%d writes_on_throw=%d recovered=%d what=%s\n",
                variant_name(V),
                path_name(Path),
                thrown ? 1 : 0,
                wrote_on_throw ? 1 : 0,
                recovered ? 1 : 0,
                what.c_str());
}

template <FormatVariant V>
void run_exception_for_variant()
{
    run_exception_one<V, CallPath::Macro>();
    run_exception_one<V, CallPath::NoMacro>();
}

void run_exception_d()
{
    FILE* tmp = std::tmpfile();
    if (tmp == nullptr)
    {
        std::perror("tmpfile");
        return;
    }
    ThrowingValue tv;
    bool thrown = false;
    std::string what;
    try
    {
        std::println(tmp, "boom {}", tv);
    }
    catch (const std::runtime_error& e)
    {
        thrown = true;
        what = e.what();
    }
    const bool wrote_on_throw = std::ftell(tmp) > 0;
    bool recovered = false;
    try
    {
        std::println(tmp, "recovered {}", 7);
        std::fflush(tmp);
        std::rewind(tmp);
        char buf[64] {};
        const std::size_t n = std::fread(buf, 1, sizeof(buf) - 1, tmp);
        recovered = std::string_view(buf, n) == "recovered 7\n";
    }
    catch (...) {}
    std::fclose(tmp);
    std::printf("EXCEPTION variant=D path=macro thrown=%d writes_on_throw=%d recovered=%d what=%s\n",
                thrown ? 1 : 0,
                wrote_on_throw ? 1 : 0,
                recovered ? 1 : 0,
                what.c_str());
}

template <FormatVariant V, PayloadId Pl>
void run_equality_payload(const Payloads& payloads)
{
    ProtoFor<PatternId::Minimal, CaptureSink> macro_logger {};
    ProtoFor<PatternId::Minimal, CaptureSink> nomacro_logger {};
    for (int i = 0; i < 8; ++i)
    {
        emit_one<V, CallPath::Macro, PatternId::Minimal, Pl>(macro_logger, payloads, i);
        emit_one<V, CallPath::NoMacro, PatternId::Minimal, Pl>(nomacro_logger, payloads, i);
    }
    const bool eq = macro_logger.sink().out == nomacro_logger.sink().out;
    std::printf("EQUALITY variant=%s pattern=minimal payload=%s equal=%d bytes=%zu "
                "checksum=%016llx\n",
                variant_name(V),
                payload_name(Pl),
                eq ? 1 : 0,
                macro_logger.sink().out.size(),
                static_cast<unsigned long long>(checksum_of(macro_logger.sink().out)));
}

template <FormatVariant V>
void run_equality_for_variant(const Payloads& payloads)
{
    run_equality_payload<V, PayloadId::Int>(payloads);
    run_equality_payload<V, PayloadId::IntDouble>(payloads);
    run_equality_payload<V, PayloadId::ShortLiteral>(payloads);
    run_equality_payload<V, PayloadId::ShortStr>(payloads);
    run_equality_payload<V, PayloadId::Str64>(payloads);
    run_equality_payload<V, PayloadId::Str256>(payloads);
}

template <FormatVariant V>
void run_long_cases(FILE* dump)
{
    // 边界：1000/1023/1024 在 C 的 1024B 固定缓冲内；1025/2048 触发回退
    for (int length : {1000, 1023, 1024, 1025, 2048})
    {
        const std::string long_text(static_cast<std::size_t>(length), 'z');
        ProtoFor<PatternId::Minimal, CaptureSink> baseline_logger {};
        macro_log<FormatVariant::A, LogLevel::info>(
            baseline_logger,
            SourceLocData {kMacroLocText},
            "{}",
            std::string_view(long_text));
        const std::string baseline = baseline_logger.sink().out;
        run_long_for_variant<V>(long_text, length, baseline, dump);
    }
}

void run_behavior(const Payloads& payloads, FILE* dump)
{
    run_long_cases<FormatVariant::A>(dump);
    run_long_cases<FormatVariant::B>(dump);
    run_long_cases<FormatVariant::C>(dump);

    run_exception_for_variant<FormatVariant::A>();
    run_exception_for_variant<FormatVariant::B>();
    run_exception_for_variant<FormatVariant::C>();
    run_exception_d();

    run_equality_for_variant<FormatVariant::A>(payloads);
    run_equality_for_variant<FormatVariant::B>(payloads);
    run_equality_for_variant<FormatVariant::C>(payloads);
}

} // namespace

int main(int argc, char* argv[])
{
    std::string section = "all";
    int messages = 100000;
    int rounds = 7;
    int batch_size = 1000;
    std::string dump_path;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--section" && i + 1 < argc) { section = argv[++i]; }
        else if (arg == "--messages" && i + 1 < argc) { messages = std::atoi(argv[++i]); }
        else if (arg == "--rounds" && i + 1 < argc) { rounds = std::atoi(argv[++i]); }
        else if (arg == "--batch" && i + 1 < argc) { batch_size = std::atoi(argv[++i]); }
        else if (arg == "--dump" && i + 1 < argc) { dump_path = argv[++i]; }
    }
    if (messages <= 0) { messages = 100000; }
    if (rounds <= 0) { rounds = 7; }
    if (batch_size <= 0) { batch_size = 1000; }

    FILE* dump = nullptr;
    if (!dump_path.empty())
    {
        dump = std::fopen(dump_path.c_str(), "wb");
        if (dump == nullptr) { std::perror("fopen dump"); }
    }

    std::printf("CONFIG tool=bench_sync_format section=%s messages=%d rounds=%d batch=%d "
                "fixed_buffer=%zu cxx=%ld compiler=%s\n",
                section.c_str(),
                messages,
                rounds,
                batch_size,
                kFixedBufferSize,
                static_cast<long>(__cplusplus),
                __VERSION__);

    const bool all = section == "all";
    const bool null_sec = all || section == "null";
    const bool file_sec = all || section == "file";
    const bool behavior_sec = all || section == "behavior";
    const bool prod_sec = all || section == "prod";

    Payloads payloads;

    if (null_sec)
    {
        warm_up_cpu();
        dispatch_null_path<CallPath::Macro>(
            payloads, messages, rounds, batch_size, true, dump);
        dispatch_null_path<CallPath::NoMacro>(
            payloads, messages, rounds, batch_size, true, dump);
    }

    if (file_sec)
    {
        // 同一场景相邻运行 A/B/C（宏路径）与 D 单 FILE println 对照
        dispatch_file_pattern<PatternId::Minimal>(
            payloads, messages, rounds, batch_size, true, dump);
        dispatch_file_pattern<PatternId::Default>(
            payloads, messages, rounds, batch_size, true, dump);
        dispatch_file_pattern<PatternId::Full>(
            payloads, messages, rounds, batch_size, true, dump);
    }

    if (prod_sec)
    {
        warm_up_cpu();
        run_prod_matrix(payloads, messages, rounds, batch_size);
    }

    if (behavior_sec) { run_behavior(payloads, dump); }

    if (dump != nullptr) { std::fclose(dump); }
    return 0;
}
