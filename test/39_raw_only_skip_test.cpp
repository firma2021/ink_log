#include "../log.hpp"
#include "test_temp_path.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#if defined(__unix__) || defined(__APPLE__)
    #include <unistd.h>
#endif

namespace
{

std::atomic<std::uint64_t> g_pattern_format_calls {0};
std::atomic<int> g_formatter_calls {0};
std::atomic<int> g_field_calls {0};
std::atomic<int> g_throw_enabled {0};

void count_pattern_format() noexcept
{ g_pattern_format_calls.fetch_add(1, std::memory_order_relaxed); }

struct PatternHookGuard
{
    PatternHookGuard()
    {
        g_pattern_format_calls.store(0, std::memory_order_relaxed);
        ink_log_test_hook::on_pattern_format_collect.store(&count_pattern_format,
                                                           std::memory_order_release);
    }
    ~PatternHookGuard()
    { ink_log_test_hook::on_pattern_format_collect.store(nullptr, std::memory_order_release); }
};

inline std::uint64_t pattern_calls()
{ return g_pattern_format_calls.load(std::memory_order_relaxed); }

inline void reset_pattern_calls()
{ g_pattern_format_calls.store(0, std::memory_order_relaxed); }

std::string temp_path(const char* tag)
{ return ink_log_test::unique_temp_path(tag, tag); }

std::vector<std::string> read_lines(const std::string& path)
{
    std::ifstream in(path);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) { lines.push_back(std::move(line)); }
    return lines;
}

std::string json_field_raw(const std::string& line, std::string_view field)
{
    const std::string needle = "\"" + std::string(field) + "\":\"";
    const auto start = line.find(needle);
    if (start == std::string::npos) { return {}; }
    std::size_t pos = start + needle.size();
    std::string out;
    bool escaped = false;
    for (; pos < line.size(); ++pos)
    {
        const char c = line[pos];
        if (escaped)
        {
            out.push_back('\\');
            out.push_back(c);
            escaped = false;
            continue;
        }
        if (c == '\\')
        {
            escaped = true;
            continue;
        }
        if (c == '"') { break; }
        out.push_back(c);
    }
    if (escaped) { out.push_back('\\'); }
    return out;
}

std::string normalize_time(std::string line)
{
    const std::string needle = "\"time\":\"";
    const auto start = line.find(needle);
    if (start == std::string::npos) { return line; }
    std::size_t pos = start + needle.size();
    bool escaped = false;
    while (pos < line.size())
    {
        const char c = line[pos];
        if (escaped) { escaped = false; }
        else if (c == '\\') { escaped = true; }
        else if (c == '"') { break; }
        ++pos;
    }
    line.replace(start + needle.size(), pos - (start + needle.size()), "<TIME>");
    return line;
}

std::atomic<int> g_tracked_destructors {0};

struct TrackedArg
{
    ~TrackedArg() { g_tracked_destructors.fetch_add(1, std::memory_order_relaxed); }
};

struct ThrowArg
{};

struct CountingArg
{ int value = 0; };

struct ZeroWidthField
{
    static char* format_to(char* pos, FormatContext&) noexcept { return pos; }
};

struct CountingField
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        g_field_calls.fetch_add(1, std::memory_order_relaxed);
        if (pos < ctx.buf_end) { *pos++ = '#'; }
        return pos;
    }
};

struct MsgReaderField
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        g_field_calls.fetch_add(1, std::memory_order_relaxed);
        if (pos < ctx.buf_end) { *pos++ = static_cast<char>('0' + (ctx.msg.size() % 10)); }
        return pos;
    }
};

struct HeaderLenField
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        g_field_calls.fetch_add(1, std::memory_order_relaxed);
        if (pos < ctx.buf_end) { *pos++ = static_cast<char>('0' + (ctx.header_len % 10)); }
        return pos;
    }
};

struct UnsupportedLifetimeField
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        if (pos < ctx.buf_end) { *pos++ = '!'; }
        return pos;
    }
};

// 与 Minimal/Default 输出相同的回退参考 Pattern：ZeroWidthField 不写字节，仅使
// 分类器拒绝 raw-only skip（模拟优化前完整 Pattern 路径，并保持字节一致）。
using ReferenceMinimalPattern = Pattern<LogLevelField, Literal<": ">, ZeroWidthField, Message>;
using ReferenceDefaultPattern = Pattern<Literal<"[">,
                                        Time,
                                        Literal<"] [">,
                                        LogLevelField,
                                        Literal<"] ">,
                                        ZeroWidthField,
                                        Message>;
using CountingPattern = Pattern<CountingField, Literal<": ">, Message>;
using NoMessagePattern = Pattern<LogLevelField>;
using MultipleMessagePattern = Pattern<Message, Literal<": ">, Message>;
using LiteralAfterPattern = Pattern<Message, Literal<" tail">>;
using MsgReaderPattern = Pattern<MsgReaderField, Literal<": ">, Message>;
using HeaderLenPattern = Pattern<HeaderLenField, LogLevelField, Literal<"> ">, Message>;
using ReferenceZeroWidthPattern = Pattern<ZeroWidthField, Message>;

// 精确 header 预算边界：1017 + Minimal info level "INFO" 4 + ": " 2 = 1023。
#define INK_LOG_TEST_LITERAL_1017                                                                  \
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" \
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" \
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" \
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" \
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" \
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" \
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" \
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" \
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" \
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" \
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" \
    "AAAAA"
#define INK_LOG_TEST_LITERAL_1024                                                                  \
    "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB" \
    "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB" \
    "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB" \
    "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB" \
    "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB" \
    "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB" \
    "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB" \
    "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB" \
    "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB" \
    "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB" \
    "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB" \
    "BBBBBBBBBBBB"
using NearBudgetPattern = Pattern<Literal<INK_LOG_TEST_LITERAL_1017>, Message>;
using NearBudgetReference = Pattern<Literal<INK_LOG_TEST_LITERAL_1017>, ZeroWidthField, Message>;
using OverBudgetPattern = Pattern<Literal<INK_LOG_TEST_LITERAL_1024>, Message>;

using NearBudgetPattern = Pattern<Literal<INK_LOG_TEST_LITERAL_1017>, Message>;
using NearBudgetReference = Pattern<Literal<INK_LOG_TEST_LITERAL_1017>, ZeroWidthField, Message>;
using OverBudgetPattern = Pattern<Literal<INK_LOG_TEST_LITERAL_1024>, Message>;

struct RawCapture
{
    std::vector<std::string> messages;
    std::vector<const char*> message_ptrs;
    std::string source;
    std::string logger;
    std::string thread_name;
    LogLevel level = LogLevel::trace;
    std::uint64_t thread_id = 0;
    bool had_event_time = false;
    bool valid = true;
    std::size_t writes = 0;
    bool throw_next = false;
};

template <bool WithProducerMeta>
class VecRawSink
{
public:
    explicit VecRawSink(RawCapture* capture) : capture_(capture) {}

    void write_record(const LogRecordView& record, const ErrorHandler&)
    {
        if (capture_->throw_next)
        {
            capture_->throw_next = false;
            throw std::runtime_error {"step08b1 raw boom"};
        }
        ++capture_->writes;
        capture_->valid = record.valid;
        capture_->messages.emplace_back(record.message);
        capture_->message_ptrs.push_back(record.message.data());
        capture_->level = record.level;
        capture_->logger.assign(record.logger_name);
        capture_->source.assign(record.source.is_preformatted()
                                    ? record.source.preformatted
                                    : std::string_view {"<source_location>"});
        capture_->thread_name.assign(record.producer_thread_name);
        capture_->thread_id = record.producer_thread_id;
        capture_->had_event_time = record.event_time != nullptr;
    }

    void write(const FormattedMsg&, const ErrorHandler&) {}
    void flush(const ErrorHandler&) {}

private:
    RawCapture* capture_;
};

class VecRenderedSink
{
public:
    explicit VecRenderedSink(std::string* out) : out_(out) {}

    void write_line(const RenderedLine& line, const ErrorHandler&)
    {
        ++writes;
        out_->append(line.view());
    }

    void write(const FormattedMsg& msg, const ErrorHandler&)
    { write_line(make_rendered_line(msg), default_error_handler); }

    void flush(const ErrorHandler&) {}

    std::size_t writes = 0;

private:
    std::string* out_;
};

struct RuntimeCaptureState
{
    std::mutex mutex;
    std::string raw_message;
    std::string line_text;
    std::string source;
    std::string logger;
    std::string thread_name;
    LogLevel level = LogLevel::trace;
    std::uint64_t thread_id = 0;
    bool had_event_time = false;
    bool valid = false;
    std::atomic<std::size_t> requirements_calls {0};
    std::atomic<std::size_t> record_calls {0};
    std::atomic<std::size_t> line_calls {0};
    std::atomic<std::size_t> flush_calls {0};
    std::atomic<std::size_t> sync_calls {0};
    const char* last_raw_data = nullptr;
};

class TestRuntimeSink final : public ink_log::RuntimeSink
{
public:
    TestRuntimeSink(std::shared_ptr<RuntimeCaptureState> state, SinkRequirements req)
        : state_(std::move(state)), req_(req)
    {}

    [[nodiscard]] SinkRequirements requirements() const noexcept override
    {
        state_->requirements_calls.fetch_add(1, std::memory_order_relaxed);
        return req_;
    }

    void write_record(const LogRecordView& record, const ErrorHandler&) override
    {
        state_->record_calls.fetch_add(1, std::memory_order_relaxed);
        state_->last_raw_data = record.message.data();
        const std::lock_guard lk {state_->mutex};
        state_->valid = record.valid;
        state_->raw_message.assign(record.message);
        state_->source.assign(record.source.is_preformatted()
                                  ? record.source.preformatted
                                  : std::string_view {"<source_location>"});
        state_->logger.assign(record.logger_name);
        state_->thread_name.assign(record.producer_thread_name);
        state_->thread_id = record.producer_thread_id;
        state_->had_event_time = record.event_time != nullptr;
        state_->level = record.level;
    }

    void write_line(const RenderedLine& line, const ErrorHandler&) override
    {
        state_->line_calls.fetch_add(1, std::memory_order_relaxed);
        const std::lock_guard lk {state_->mutex};
        state_->line_text.assign(line.view());
    }

    void flush(const ErrorHandler&) override
    { state_->flush_calls.fetch_add(1, std::memory_order_relaxed); }

    void sync(const ErrorHandler&) override
    { state_->sync_calls.fetch_add(1, std::memory_order_relaxed); }

private:
    std::shared_ptr<RuntimeCaptureState> state_;
    SinkRequirements req_;
};

SinkRequirements rendered_req()
{
    return SinkRequirements {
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
}

SinkRequirements raw_req(bool with_meta = false)
{
    return SinkRequirements {
        .fields = with_meta
                      ? (field_bit(LogField::time) | field_bit(LogField::message) |
                         field_bit(LogField::thread_name) | field_bit(LogField::thread_id) |
                         field_bit(LogField::source_location) | field_bit(LogField::logger_name))
                      : field_bit(LogField::message),
        .mode = SinkMode::raw_record,
        .time_source = with_meta ? TimeSource::event_time : TimeSource::none,
        .needs_producer_event_time = with_meta,
        .needs_producer_thread = with_meta,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
}

template <typename PatternType>
std::vector<std::string> run_async_raw(const std::vector<std::string>& payloads,
                                       bool* valid_all = nullptr)
{
    RawCapture capture;
    {
        auto log = async_logger<"step08b1_async">() | ManualPump {} | PatternType {} |
                   VecRawSink<false> {&capture};
        for (const auto& payload : payloads) { LOG_INFO(log, "{}", std::string_view {payload}); }
        log.flush();
    }
    if (valid_all != nullptr)
    {
        bool all_valid = capture.writes == payloads.size();
        for (const auto& message : capture.messages) { all_valid = all_valid && !message.empty(); }
        *valid_all = capture.valid && capture.writes == payloads.size();
    }
    return capture.messages;
}

template <typename PatternType>
std::vector<std::string> run_sync_raw(const std::vector<std::string>& payloads)
{
    RawCapture capture;
    {
        auto log = sync_logger<ThreadSafe::False, "step08b1_sync">() | PatternType {} |
                   VecRawSink<false> {&capture};
        for (const auto& payload : payloads) { LOG_INFO(log, "{}", std::string_view {payload}); }
        log.flush();
    }
    return capture.messages;
}

} // namespace

template <>
struct std::formatter<CountingArg, char> : std::formatter<int, char>
{
    template <typename FormatContext>
    auto format(const CountingArg& arg, FormatContext& ctx) const
    {
        g_formatter_calls.fetch_add(1, std::memory_order_relaxed);
        return std::formatter<int, char>::format(arg.value, ctx);
    }
};

template <>
struct std::formatter<TrackedArg, char> : std::formatter<std::string_view, char>
{
    template <typename FormatContext>
    auto format(const TrackedArg&, FormatContext& ctx) const
    { return std::formatter<std::string_view, char>::format(std::string_view {"tracked"}, ctx); }
};

template <>
struct std::formatter<ThrowArg, char> : std::formatter<std::string_view, char>
{
    template <typename FormatContext>
    auto format(const ThrowArg&, FormatContext& ctx) const
    {
        if (g_throw_enabled.load(std::memory_order_relaxed) != 0)
        {
            throw std::runtime_error {"step08b1 formatter boom"};
        }
        return std::formatter<std::string_view, char>::format(std::string_view {"recovered"}, ctx);
    }
};

template <>
struct SinkRequirementsTrait<VecRawSink<false>>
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
struct SinkRequirementsTrait<VecRawSink<true>>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = field_bit(LogField::time) | field_bit(LogField::message) |
                  field_bit(LogField::thread_name) | field_bit(LogField::thread_id) |
                  field_bit(LogField::source_location) | field_bit(LogField::logger_name),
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
struct SinkRequirementsTrait<VecRenderedSink>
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

namespace
{

// ==========================================
// 1. 统一安全分类与编译期检查（生产 trait）
// ==========================================
static_assert(ink_log_detail::RawPatternSafety<MinimalPattern>::legacy_skip_safe);
static_assert(ink_log_detail::RawPatternSafety<Pattern<Message>>::legacy_skip_safe);
static_assert(ink_log_detail::RawPatternSafety<Pattern<Message>>::header_len(LogLevel::info) == 0);
static_assert(ink_log_detail::RawPatternSafety<Pattern<Message>>::message_space(LogLevel::info) ==
              1023);
static_assert(ink_log_detail::RawPatternSafety<DefaultPattern>::legacy_skip_safe);
static_assert(ink_log_detail::RawPatternSafety<NearBudgetPattern>::legacy_skip_safe);
static_assert(!ink_log_detail::RawPatternSafety<NoMessagePattern>::legacy_skip_safe);
static_assert(!ink_log_detail::RawPatternSafety<MultipleMessagePattern>::legacy_skip_safe);
static_assert(!ink_log_detail::RawPatternSafety<LiteralAfterPattern>::legacy_skip_safe);
static_assert(!ink_log_detail::RawPatternSafety<CountingPattern>::legacy_skip_safe);
static_assert(!ink_log_detail::RawPatternSafety<MsgReaderPattern>::legacy_skip_safe);
static_assert(!ink_log_detail::RawPatternSafety<HeaderLenPattern>::legacy_skip_safe);
static_assert(!ink_log_detail::RawPatternSafety<ReferenceMinimalPattern>::legacy_skip_safe);
static_assert(!ink_log_detail::RawPatternSafety<
              Pattern<UnsupportedLifetimeField, Message>>::legacy_skip_safe);
static_assert(!ink_log_detail::RawPatternSafety<Pattern<TimeFmt<"{}">, Message>>::legacy_skip_safe);
static_assert(!ink_log_detail::RawPatternSafety<
              Pattern<ThreadName, Literal<" ">, Message>>::legacy_skip_safe);
static_assert(!ink_log_detail::RawPatternSafety<
              Pattern<SourceLocation, Literal<" ">, Message>>::legacy_skip_safe);

static_assert(ink_log_detail::RawPatternSafety<MinimalPattern>::header_len(LogLevel::info) == 6);
static_assert(ink_log_detail::RawPatternSafety<DefaultPattern>::header_len(LogLevel::info) == 33);
static_assert(ink_log_detail::RawPatternSafety<MinimalPattern>::message_space(LogLevel::info) ==
              1017);
static_assert(ink_log_detail::RawPatternSafety<DefaultPattern>::message_space(LogLevel::info) ==
              990);
static_assert(ink_log_detail::RawPatternSafety<MinimalPattern>::header_fits(LogLevel::info));
static_assert(!ink_log_detail::RawPatternSafety<OverBudgetPattern>::header_fits(LogLevel::info));
static_assert(ink_log_detail::RawPatternSafety<OverBudgetPattern>::legacy_skip_safe);
static_assert(
    ink_log_detail::RawPatternSafety<OverBudgetPattern>::needs_full_pattern<LogLevel::info>());
static_assert(ink_log_detail::RawPatternSafety<MinimalPattern>::pattern_uses_shared_time == false);
static_assert(ink_log_detail::RawPatternSafety<DefaultPattern>::pattern_uses_shared_time);

#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
static_assert(ink_log_detail::raw_pattern_legacy_skip_available_v<MinimalPattern, LogLevel::info>);
static_assert(ink_log_detail::raw_pattern_legacy_skip_available_v<DefaultPattern, LogLevel::info>);
static_assert(
    ink_log_detail::raw_pattern_legacy_skip_available_v<NearBudgetPattern, LogLevel::info>);
#else
static_assert(!ink_log_detail::raw_pattern_legacy_skip_available_v<MinimalPattern, LogLevel::info>);
static_assert(!ink_log_detail::raw_pattern_legacy_skip_available_v<DefaultPattern, LogLevel::info>);
#endif
static_assert(
    !ink_log_detail::raw_pattern_legacy_skip_available_v<NoMessagePattern, LogLevel::info>);
static_assert(
    !ink_log_detail::raw_pattern_legacy_skip_available_v<CountingPattern, LogLevel::info>);
static_assert(
    !ink_log_detail::raw_pattern_legacy_skip_available_v<OverBudgetPattern, LogLevel::info>);

// Public Runtime 三种 Sink 组合的编译期计划/引擎 variant 检查。
// Universal Public Bridge 默认将 24 组合收敛为 8；回滚宏恢复 24 组合。
#if INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE
static_assert(std::variant_size_v<ink_log::detail::EngineVariant> == 8);
#else
static_assert(std::variant_size_v<ink_log::detail::EngineVariant> == 24);
#endif
static_assert(!sink_list_uses_raw_record_v<ink_log::detail::RenderedPlainRuntimeSinks>);
static_assert(sink_list_uses_raw_record_v<ink_log::detail::RawPlainRuntimeSinks>);
static_assert(sink_list_uses_raw_record_v<ink_log::detail::MixedPlainRuntimeSinks>);
static_assert(!sink_list_uses_rendered_line_v<ink_log::detail::RawPlainRuntimeSinks>);
static_assert(sink_list_uses_rendered_line_v<ink_log::detail::RenderedPlainRuntimeSinks>);
static_assert(sink_list_uses_rendered_line_v<ink_log::detail::MixedPlainRuntimeSinks>);
static_assert(
    !SinkListRequirementsTrait<ink_log::detail::RawPlainRuntimeSinks>::value.needs_rendered_text);

TEST_CASE("Step08B1 production classification and rollback macro", "[raw_only_skip][step08b1]")
{
    PatternHookGuard hook;
    REQUIRE(ink_log_detail::RawPatternSafety<MinimalPattern>::legacy_skip_safe);
    REQUIRE(ink_log_detail::RawPatternSafety<MinimalPattern>::message_space(LogLevel::info) ==
            1017);
    REQUIRE(ink_log_detail::raw_pattern_header_len<MinimalPattern>(LogLevel::info) == 6);
    REQUIRE(ink_log_detail::RawPatternSafety<DefaultPattern>::message_space(LogLevel::info) == 990);
    REQUIRE(ink_log_detail::RawPatternSafety<OverBudgetPattern>::legacy_skip_safe);
    REQUIRE(!ink_log_detail::RawPatternSafety<OverBudgetPattern>::header_fits(LogLevel::info));
    REQUIRE(
        ink_log_detail::RawPatternSafety<OverBudgetPattern>::needs_full_pattern<LogLevel::info>());
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
    REQUIRE(ink_log_detail::kRawSkipOptimizationEnabled);
#else
    REQUIRE(!ink_log_detail::kRawSkipOptimizationEnabled);
#endif
}

// ==========================================
// 2. Minimal / Default async raw-only 逐字节 parity（对比同输出 fallback Pattern）
// ==========================================
TEST_CASE("Step08B1 async raw-only Minimal and Default byte parity with old full Pattern",
          "[raw_only_skip][step08b1]")
{
    PatternHookGuard hook;
    const std::vector<std::string> payloads {
        "hello",
        "line1\nline2",
        "ctrl\x01\t\r end",
        "trailing newline\n",
        std::string(2048, 'L'),
    };
    const int N = static_cast<int>(payloads.size());

    // MinimalPattern safe vs ReferenceMinimalPattern（后者包含 ZeroWidthField，强制完整 Pattern）
    reset_pattern_calls();
    const auto optimized_minimal = run_async_raw<MinimalPattern>(payloads);
    const auto optimized_minimal_calls = pattern_calls();
    reset_pattern_calls();
    const auto reference_minimal = run_async_raw<ReferenceMinimalPattern>(payloads);
    const auto reference_minimal_calls = pattern_calls();
    REQUIRE(optimized_minimal == reference_minimal);
    REQUIRE(reference_minimal_calls == N);
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
    REQUIRE(optimized_minimal_calls == 0);
#else
    REQUIRE(optimized_minimal_calls == N);
#endif
    REQUIRE(optimized_minimal.front() == "hello");
    REQUIRE(optimized_minimal[1] == "line1\nline2");
    REQUIRE(optimized_minimal[3] == "trailing newline\n");
    REQUIRE(optimized_minimal.back().size() == 1016);
    REQUIRE(optimized_minimal.back().ends_with("...<truncated>"));

    // DefaultPattern safe vs ReferenceDefaultPattern
    reset_pattern_calls();
    const auto optimized_default = run_async_raw<DefaultPattern>(payloads);
    const auto optimized_default_calls = pattern_calls();
    reset_pattern_calls();
    const auto reference_default = run_async_raw<ReferenceDefaultPattern>(payloads);
    const auto reference_default_calls = pattern_calls();
    REQUIRE(optimized_default == reference_default);
    REQUIRE(reference_default_calls == N);
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
    REQUIRE(optimized_default_calls == 0);
#else
    REQUIRE(optimized_default_calls == N);
#endif
    REQUIRE(optimized_default.back().size() == 1016 - 27);
    REQUIRE(optimized_default.back().ends_with("...<truncated>"));
}

// ==========================================
// 3. header 预算边界、超预算回退、unsafe Pattern 回退
// ==========================================
TEST_CASE("Step08B1 header budget edge and unsafe Pattern fallback", "[raw_only_skip][step08b1]")
{
    PatternHookGuard hook;
    constexpr int N = 3;

    // 精确预算边界：header_len=1017，Message 空间=6；
    // 6B 且以换行结尾触发旧 total_len==1023 无追加换行/去尾换行路径；
    // 7B 超出空间触发 space-1=5 字节 marker 前缀（...<t）。
    const std::vector<std::string> edge_payloads {"abcdefg", "abcde\n", "abcdef"};
    reset_pattern_calls();
    const auto optimized_edge = run_async_raw<NearBudgetPattern>(edge_payloads);
    const auto optimized_edge_calls = pattern_calls();
    reset_pattern_calls();
    const auto reference_edge = run_async_raw<NearBudgetReference>(edge_payloads);
    const auto reference_edge_calls = pattern_calls();
    REQUIRE(optimized_edge == reference_edge);
    REQUIRE(reference_edge_calls == N);
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
    REQUIRE(optimized_edge_calls == 0);
#else
    REQUIRE(optimized_edge_calls == N);
#endif
    REQUIRE(optimized_edge[0] == "...<t");
    REQUIRE(optimized_edge[1] == "abcde"); // 旧规则：已占满 1023B 时去掉尾换行
    REQUIRE(optimized_edge[2] == "abcdef");

    // header_len=0 边界（Pattern<Message>）：1023B 且尾换行触发旧规则去尾换行；
    // 1023B 非换行保持 1023B；1024B 截断为 1008B 前缀 + 14B marker = 1022B。
    const std::vector<std::string> zero_header_payloads {
        std::string(1022, 'a') + '\n',
        std::string(1023, 'b'),
        std::string(1024, 'c'),
    };
    reset_pattern_calls();
    const auto optimized_zero = run_async_raw<Pattern<Message>>(zero_header_payloads);
    const auto optimized_zero_calls = pattern_calls();
    reset_pattern_calls();
    const auto reference_zero = run_async_raw<ReferenceZeroWidthPattern>(zero_header_payloads);
    const auto reference_zero_calls = pattern_calls();
    REQUIRE(optimized_zero == reference_zero);
    REQUIRE(reference_zero_calls == zero_header_payloads.size());
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
    REQUIRE(optimized_zero_calls == 0);
#else
    REQUIRE(optimized_zero_calls == zero_header_payloads.size());
#endif
    REQUIRE(optimized_zero[0] == std::string(1022, 'a'));
    REQUIRE(optimized_zero[1] == std::string(1023, 'b'));
    REQUIRE(optimized_zero[2].size() == 1022);
    REQUIRE(optimized_zero[2].starts_with(std::string(1008, 'c')));
    REQUIRE(optimized_zero[2].ends_with("...<truncated>"));

    // Header 超预算：结构上 safe 字段但 header_len=1024，必须回退完整 Pattern；
    // 完整 Pattern 的 Literal 截到 1023B，Message 空间 0，body 为空但 valid=true。
    {
        RawCapture capture;
        auto log = async_logger<"step08b1_over">() | ManualPump {} | OverBudgetPattern {} |
                   VecRawSink<false> {&capture};
        reset_pattern_calls();
        LOG_INFO(log, "{}", std::string_view {"payload"});
        log.flush();
        REQUIRE(pattern_calls() == 1);
        REQUIRE(capture.writes == 1);
        REQUIRE(capture.valid);
        REQUIRE(capture.messages.size() == 1);
        REQUIRE(capture.messages[0].empty());
    }

    // Unsafe Pattern：无 Message / 多 Message / Message 后 Literal /
    // 自定义 Field 读取 ctx.msg / 依赖 header_len，全部回退完整 Pattern。
    const std::vector<std::string> unsafe_payloads {"msg", "msg2", "msg3"};
    {
        reset_pattern_calls();
        const auto messages = run_async_raw<NoMessagePattern>(unsafe_payloads);
        REQUIRE(pattern_calls() == unsafe_payloads.size());
        REQUIRE(messages == std::vector<std::string> {"INFO", "INFO", "INFO"});
    }
    {
        reset_pattern_calls();
        const auto messages = run_async_raw<MultipleMessagePattern>(unsafe_payloads);
        REQUIRE(pattern_calls() == unsafe_payloads.size());
        REQUIRE(messages == unsafe_payloads);
    }
    {
        reset_pattern_calls();
        const auto messages = run_async_raw<LiteralAfterPattern>(unsafe_payloads);
        REQUIRE(pattern_calls() == unsafe_payloads.size());
        REQUIRE(messages == std::vector<std::string> {"msg tail", "msg2 tail", "msg3 tail"});
    }
    {
        g_field_calls.store(0, std::memory_order_relaxed);
        reset_pattern_calls();
        const auto messages = run_async_raw<MsgReaderPattern>(unsafe_payloads);
        REQUIRE(pattern_calls() == unsafe_payloads.size());
        REQUIRE(g_field_calls.load(std::memory_order_relaxed) ==
                static_cast<int>(unsafe_payloads.size()));
        REQUIRE(messages == unsafe_payloads);
    }
    {
        g_field_calls.store(0, std::memory_order_relaxed);
        reset_pattern_calls();
        const auto messages = run_async_raw<HeaderLenPattern>(unsafe_payloads);
        REQUIRE(pattern_calls() == unsafe_payloads.size());
        REQUIRE(g_field_calls.load(std::memory_order_relaxed) ==
                static_cast<int>(unsafe_payloads.size()));
        REQUIRE(messages == unsafe_payloads);
    }
}

// ==========================================
// 4. 混合 raw+rendered 与多 raw Sink
// ==========================================
TEST_CASE("Step08B1 mixed raw/rendered still executes Pattern once and shares message",
          "[raw_only_skip][step08b1]")
{
    PatternHookGuard hook;
    RawCapture raw_a;
    RawCapture raw_b;
    std::string rendered;
    auto log = async_logger<"step08b1_mixed">() | ManualPump {} | MinimalPattern {} |
               VecRawSink<false> {&raw_a} | VecRawSink<false> {&raw_b} |
               VecRenderedSink {&rendered};
    reset_pattern_calls();
    constexpr int N = 5;
    for (int i = 0; i < N; ++i) { LOG_INFO(log, "mixed {}", i); }
    log.flush();
    REQUIRE(pattern_calls() == N); // 混合路径不能走 raw-only skip，Pattern 恰好一次/条
    REQUIRE(raw_a.writes == N);
    REQUIRE(raw_b.writes == N);
    REQUIRE(raw_a.messages == raw_b.messages);
    REQUIRE(raw_a.message_ptrs == raw_b.message_ptrs); // 同一 LogRecordView/message 缓冲
    REQUIRE(rendered ==
            "INFO: mixed 0\nINFO: mixed 1\nINFO: mixed 2\nINFO: mixed 3\nINFO: mixed 4\n");
}

// ==========================================
// 5. 同步路径：安全 skip / 长消息 / 回退
// ==========================================
TEST_CASE("Step08B1 sync raw-only parity and unsafe fallback", "[raw_only_skip][step08b1]")
{
    PatternHookGuard hook;
    const std::vector<std::string> payloads {
        "hello",
        "line1\nline2",
        std::string(2048, 'S'),
    };
    const int N = static_cast<int>(payloads.size());

    reset_pattern_calls();
    const auto optimized_sync = run_sync_raw<MinimalPattern>(payloads);
    const auto optimized_sync_calls = pattern_calls();
    reset_pattern_calls();
    const auto reference_sync = run_sync_raw<ReferenceMinimalPattern>(payloads);
    const auto reference_sync_calls = pattern_calls();
    REQUIRE(optimized_sync == reference_sync);
    REQUIRE(reference_sync_calls == N);
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
    REQUIRE(optimized_sync_calls == 0);
#else
    REQUIRE(optimized_sync_calls == N);
#endif
    REQUIRE(optimized_sync[0] == "hello");
    REQUIRE(optimized_sync[1] == "line1\nline2");
    REQUIRE(optimized_sync[2].size() == 1016);
    REQUIRE(optimized_sync[2].ends_with("...<truncated>"));

    // 同步 unsafe Pattern 回退。
    reset_pattern_calls();
    const auto unsafe_sync = run_sync_raw<NoMessagePattern>(payloads);
    REQUIRE(pattern_calls() == N);
    REQUIRE(unsafe_sync == std::vector<std::string> {"INFO", "INFO", "INFO"});

    // 精确预算边界在同步路径也一致。
    const std::vector<std::string> edge {"abcdefg", "abcde\n", "abcdef"};
    reset_pattern_calls();
    const auto optimized_edge = run_sync_raw<NearBudgetPattern>(edge);
    const auto optimized_edge_calls = pattern_calls();
    reset_pattern_calls();
    const auto reference_edge = run_sync_raw<NearBudgetReference>(edge);
    REQUIRE(optimized_edge == reference_edge);
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
    REQUIRE(optimized_edge_calls == 0);
#else
    REQUIRE(optimized_edge_calls == static_cast<std::uint64_t>(edge.size()));
#endif
    REQUIRE(optimized_edge[0] == "...<t");
    REQUIRE(optimized_edge[1] == "abcde");
    REQUIRE(optimized_edge[2] == "abcdef");
}

// ==========================================
// 6. JsonEventSink 输出逐字节兼容
// ==========================================
TEST_CASE("Step08B1 JsonEventSink output byte-compatible with Pattern skip",
          "[raw_only_skip][step08b1]")
{
    PatternHookGuard hook;
    ink_log::set_thread_name("step08b1-json");
    const std::string safe_path = temp_path("json_safe");
    const std::string ref_path = temp_path("json_ref");
    std::remove(safe_path.c_str());
    std::remove(ref_path.c_str());
    const std::string payload = "quote \" slash \\ tab \t ctrl \x01 newline \n tail";
    {
        auto safe = async_logger<"step08b1_json_safe", 64 * 1024, QueueFullPolicy::Block>() |
                    ManualPump {} | MinimalPattern {} |
                    JsonEventSink {safe_path.c_str(), JsonEventSink::Mode::Trunc};
        auto ref = async_logger<"step08b1_json_ref", 64 * 1024, QueueFullPolicy::Block>() |
                   ManualPump {} | ReferenceMinimalPattern {} |
                   JsonEventSink {ref_path.c_str(), JsonEventSink::Mode::Trunc};
        reset_pattern_calls();
        LOG_INFO(safe, "submission {}", std::string_view {payload});
        safe.flush();
        const auto safe_calls = pattern_calls();
        reset_pattern_calls();
        LOG_INFO(ref, "submission {}", std::string_view {payload});
        ref.flush();
        const auto ref_calls = pattern_calls();
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
        REQUIRE(safe_calls == 0);
#else
        REQUIRE(safe_calls == 1);
#endif
        REQUIRE(ref_calls == 1);
    }
    const auto safe_lines = read_lines(safe_path);
    const auto ref_lines = read_lines(ref_path);
    REQUIRE(safe_lines.size() == 1);
    REQUIRE(ref_lines.size() == 1);
    REQUIRE(normalize_time(safe_lines[0]) == normalize_time(ref_lines[0]));
    REQUIRE(json_field_raw(safe_lines[0], "thread") == "step08b1-json");
    REQUIRE(json_field_raw(safe_lines[0], "level") == "INFO");
    REQUIRE(json_field_raw(safe_lines[0], "msg").find("\\\"") != std::string::npos);
    REQUIRE(json_field_raw(safe_lines[0], "msg").find("\\\\") != std::string::npos);
    REQUIRE(json_field_raw(safe_lines[0], "msg").find("\\u0001") != std::string::npos);
    REQUIRE(json_field_raw(safe_lines[0], "msg").find("\\n") != std::string::npos);
    std::remove(safe_path.c_str());
    std::remove(ref_path.c_str());
}

// ==========================================
// 7. 公开 Runtime：raw-only / rendered-only / mixed，sync/async，meta 开关
// ==========================================
TEST_CASE("Step08B1 public Runtime three Sink combinations and metadata switch",
          "[raw_only_skip][step08b1]")
{
    PatternHookGuard hook;
    constexpr int N = 4;

    const auto make_options = [](ink_log::PatternPreset pattern, bool manual)
    {
        ink_log::AsyncOptions opts;
        opts.queue_capacity = 64 * 1024;
        opts.overflow = ink_log::Overflow::block;
        opts.pattern = pattern;
        opts.manual_pump = manual;
        return opts;
    };

    // async raw-only (Minimal, 无 producer meta)
    {
        auto state = std::make_shared<RuntimeCaptureState>();
        auto sink = std::make_shared<TestRuntimeSink>(state, raw_req(false));
        reset_pattern_calls();
        {
            auto log = ink_log::async("pub_raw_only",
                                      {ink_log::runtime_sink(sink)},
                                      make_options(ink_log::PatternPreset::minimal_pattern, true));
            for (int i = 0; i < N; ++i) { LOG_INFO(log, "pub raw {}", i); }
            log.flush();
        }
        REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(state->record_calls.load(std::memory_order_relaxed) == N);
        REQUIRE(state->line_calls.load(std::memory_order_relaxed) == 0);
        REQUIRE(state->raw_message == "pub raw 3");
        REQUIRE(state->valid);
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
        REQUIRE(pattern_calls() == 0);
#else
        REQUIRE(pattern_calls() == N);
#endif
    }

    // async rendered-only
    {
        auto state = std::make_shared<RuntimeCaptureState>();
        auto sink = std::make_shared<TestRuntimeSink>(state, rendered_req());
        reset_pattern_calls();
        {
            auto log = ink_log::async("pub_rendered_only",
                                      {ink_log::runtime_sink(sink)},
                                      make_options(ink_log::PatternPreset::minimal_pattern, true));
            for (int i = 0; i < N; ++i) { LOG_INFO(log, "pub line {}", i); }
            log.flush();
        }
        REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(state->record_calls.load(std::memory_order_relaxed) == 0);
        REQUIRE(state->line_calls.load(std::memory_order_relaxed) == N);
        REQUIRE(state->line_text == "INFO: pub line 3\n");
        REQUIRE(pattern_calls() == N);
    }

    // async mixed raw + rendered
    {
        auto raw_state = std::make_shared<RuntimeCaptureState>();
        auto line_state = std::make_shared<RuntimeCaptureState>();
        auto raw_sink = std::make_shared<TestRuntimeSink>(raw_state, raw_req(false));
        auto line_sink = std::make_shared<TestRuntimeSink>(line_state, rendered_req());
        reset_pattern_calls();
        {
            auto log =
                ink_log::async("pub_mixed",
                               {ink_log::runtime_sink(raw_sink), ink_log::runtime_sink(line_sink)},
                               make_options(ink_log::PatternPreset::minimal_pattern, true));
            for (int i = 0; i < N; ++i) { LOG_INFO(log, "pub mix {}", i); }
            log.flush();
        }
        REQUIRE(raw_state->requirements_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(line_state->requirements_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(raw_state->record_calls.load(std::memory_order_relaxed) == N);
        REQUIRE(line_state->line_calls.load(std::memory_order_relaxed) == N);
        REQUIRE(raw_state->raw_message == "pub mix 3");
        REQUIRE(line_state->line_text == "INFO: pub mix 3\n");
        REQUIRE(pattern_calls() == N);
    }

    // async raw-only DefaultPattern + producer metadata + 生产者线程退出/ManualPump
    {
        auto state = std::make_shared<RuntimeCaptureState>();
        auto sink = std::make_shared<TestRuntimeSink>(state, raw_req(true));
        reset_pattern_calls();
        std::uint64_t producer_tid = 0;
        {
            auto log = ink_log::async("pub_meta_raw",
                                      {ink_log::runtime_sink(sink)},
                                      make_options(ink_log::PatternPreset::default_pattern, true));
            std::thread producer(
                [&]
                {
                    ink_log::set_thread_name("step08b1-producer");
                    producer_tid = thread_numeric_id();
                    LOG_INFO(log, "meta payload {}", 7);
                });
            producer.join();
            log.flush();
        }
        REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(state->record_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(state->raw_message == "meta payload 7");
        REQUIRE(state->had_event_time);
        REQUIRE(state->thread_name == "step08b1-producer");
        REQUIRE(state->thread_id == producer_tid);
        REQUIRE(state->logger == "runtime");
        REQUIRE(state->level == LogLevel::info);
        REQUIRE(state->source.find("39_raw_only_skip_test.cpp") != std::string::npos);
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
        REQUIRE(pattern_calls() == 0);
#else
        REQUIRE(pattern_calls() == 1);
#endif
    }

    // public sync raw-only / rendered-only / mixed 三种组合
    const auto sync_opts = []()
    {
        ink_log::SyncOptions opt;
        opt.pattern = ink_log::PatternPreset::minimal_pattern;
        return opt;
    };
    {
        auto state = std::make_shared<RuntimeCaptureState>();
        auto sink = std::make_shared<TestRuntimeSink>(state, raw_req(false));
        reset_pattern_calls();
        {
            auto log = ink_log::sync("pub_sync_raw", {ink_log::runtime_sink(sink)}, sync_opts());
            for (int i = 0; i < N; ++i) { LOG_INFO(log, "sync raw {}", i); }
            log.flush();
        }
        REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(state->record_calls.load(std::memory_order_relaxed) == N);
        REQUIRE(state->raw_message == "sync raw 3");
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
        REQUIRE(pattern_calls() == 0);
#else
        REQUIRE(pattern_calls() == N);
#endif
    }
    {
        auto raw_state = std::make_shared<RuntimeCaptureState>();
        auto line_state = std::make_shared<RuntimeCaptureState>();
        auto raw_sink = std::make_shared<TestRuntimeSink>(raw_state, raw_req(false));
        auto line_sink = std::make_shared<TestRuntimeSink>(line_state, rendered_req());
        reset_pattern_calls();
        {
            auto log =
                ink_log::sync("pub_sync_mixed",
                              {ink_log::runtime_sink(raw_sink), ink_log::runtime_sink(line_sink)},
                              sync_opts());
            for (int i = 0; i < N; ++i) { LOG_INFO(log, "sync mix {}", i); }
            log.flush();
        }
        REQUIRE(raw_state->requirements_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(line_state->requirements_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(raw_state->record_calls.load(std::memory_order_relaxed) == N);
        REQUIRE(line_state->line_calls.load(std::memory_order_relaxed) == N);
        REQUIRE(raw_state->raw_message == "sync mix 3");
        REQUIRE(line_state->line_text == "INFO: sync mix 3\n");
        REQUIRE(pattern_calls() == N);
    }
}

// ==========================================
// 8. 格式化异常恢复、非拥有视图与闭包析构
// ==========================================
TEST_CASE("Step08B1 formatter exception recovery and closure destruction",
          "[raw_only_skip][step08b1]")
{
    PatternHookGuard hook;
    RawCapture capture;
    std::string errors;
    auto log = async_logger<"step08b1_exc">() | ManualPump {} | MinimalPattern {} |
               VecRawSink<false> {&capture};
    log.set_error_handler([&](std::string_view text) { errors.append(text); });

    reset_pattern_calls();
    g_throw_enabled.store(1, std::memory_order_relaxed);
    g_tracked_destructors.store(0, std::memory_order_relaxed);
    LOG_INFO(log, "{}", ThrowArg {});
    LOG_INFO(log, "{}", TrackedArg {});
    log.flush();
    g_throw_enabled.store(0, std::memory_order_relaxed);

    REQUIRE(errors.find("step08b1 formatter boom") != std::string::npos);
    REQUIRE(capture.writes == 1); // 异常记录不写半条；只有第二条写出
    REQUIRE(capture.messages.size() == 1);
    REQUIRE(capture.messages[0] == "tracked");
    REQUIRE(g_tracked_destructors.load(std::memory_order_relaxed) >= 1);
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
    REQUIRE(pattern_calls() == 0);
#else
    REQUIRE(pattern_calls() == 1); // 第一条格式化抛异常未进 Pattern；第二条完整 Pattern
#endif

    LOG_INFO(log, "recovered {}", 2);
    log.flush();
    REQUIRE(capture.writes == 2);
    REQUIRE(capture.messages.back() == "recovered 2");
    REQUIRE(capture.valid);
    REQUIRE(!capture.had_event_time);
}

} // namespace
