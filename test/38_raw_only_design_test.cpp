#include "../log.hpp"
#include "raw_only_prototype.hpp"
#include "test_sinks.hpp"
#include "test_temp_path.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{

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

std::atomic<int> g_formatter_calls {0};
std::atomic<int> g_field_calls {0};
std::atomic<int> g_msg_read_field_calls {0};
std::atomic<int> g_header_len_field_calls {0};

struct CountingArg
{ int value = 0; };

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
        g_msg_read_field_calls.fetch_add(1, std::memory_order_relaxed);
        const auto len = ctx.msg.size();
        if (pos < ctx.buf_end) { *pos++ = static_cast<char>('0' + (len % 10)); }
        return pos;
    }
};

struct HeaderLenField
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        g_header_len_field_calls.fetch_add(1, std::memory_order_relaxed);
        if (pos < ctx.buf_end) { *pos++ = static_cast<char>('0' + (ctx.header_len % 10)); }
        return pos;
    }
};

using CountingPattern = Pattern<CountingField, Literal<": ">, Message>;
using NoMessagePattern = Pattern<LogLevelField>;
using LiteralBeforePattern = Pattern<Literal<"[">, LogLevelField, Literal<"] ">, Message>;
using LiteralAfterPattern = Pattern<Message, Literal<" tail">>;
using MultipleMessagePattern = Pattern<Message, Literal<": ">, Message>;
using MsgReaderPattern = Pattern<MsgReaderField, Literal<": ">, Message>;
using HeaderLenPattern = Pattern<HeaderLenField, LogLevelField, Literal<"> ">, Message>;

struct RawCapture
{
    std::string message;
    std::string logger;
    std::string source;
    std::string thread_name;
    LogLevel level = LogLevel::trace;
    std::uint64_t thread_id = 0;
    bool valid = true;
    bool had_event_time = false;
    std::chrono::system_clock::time_point event_time {};
    const char* message_data = nullptr;
    std::size_t writes = 0;
    bool throw_next = false;
};

// 现有 raw-record Sink（旧 SinkList 路径，模式来自 SinkRequirementsTrait）。
template <bool WithProducerMeta>
class RawCaptureSink
{
public:
    explicit RawCaptureSink(RawCapture* capture) : capture_(capture) {}

    void write_record(const LogRecordView& record, const ErrorHandler&)
    {
        if (capture_->throw_next)
        {
            capture_->throw_next = false;
            throw std::runtime_error {"step08a raw sink boom"};
        }
        ++capture_->writes;
        capture_->valid = record.valid;
        capture_->message_data = record.message.data();
        capture_->message.assign(record.message);
        capture_->level = record.level;
        capture_->logger.assign(record.logger_name);
        capture_->source.assign(record.source.is_preformatted()
                                    ? record.source.preformatted
                                    : std::string_view {"<source_location>"});
        capture_->thread_name.assign(record.producer_thread_name);
        capture_->thread_id = record.producer_thread_id;
        capture_->had_event_time = record.event_time != nullptr;
        if (record.event_time != nullptr) { capture_->event_time = *record.event_time; }
    }

    // 旧 Sink concept 兼容占位（raw 分发优先调 write_record）。
    void write(const FormattedMsg&, const ErrorHandler&) {}
    void flush(const ErrorHandler&) {}

private:
    RawCapture* capture_;
};

class RenderedCaptureSink
{
public:
    explicit RenderedCaptureSink(std::string* out) : out_(out) {}

    void write_line(const RenderedLine& line, const ErrorHandler&)
    {
        ++writes;
        last_data = line.data;
        last_size = line.size;
        out_->append(line.view());
    }

    void write(const FormattedMsg& msg, const ErrorHandler&)
    {
        const RenderedLine line = make_rendered_line(msg);
        write_line(line, default_error_handler);
    }

    void flush(const ErrorHandler&) {}

    std::size_t writes = 0;
    const char* last_data = nullptr;
    std::size_t last_size = 0;

private:
    std::string* out_;
};

struct BigHeaderTag
{};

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
struct SinkRequirementsTrait<RawCaptureSink<false>>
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
struct SinkRequirementsTrait<RawCaptureSink<true>>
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
struct SinkRequirementsTrait<RenderedCaptureSink>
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

static_assert(raw_only_proto::legacy_skip_safe_v<MinimalPattern>);
static_assert(raw_only_proto::legacy_skip_safe_v<DefaultPattern>);
static_assert(raw_only_proto::legacy_skip_safe_v<LiteralBeforePattern>);
static_assert(!raw_only_proto::legacy_skip_safe_v<NoMessagePattern>);
static_assert(!raw_only_proto::legacy_skip_safe_v<MultipleMessagePattern>);
static_assert(!raw_only_proto::legacy_skip_safe_v<LiteralAfterPattern>);
static_assert(!raw_only_proto::legacy_skip_safe_v<CountingPattern>);
static_assert(!raw_only_proto::legacy_skip_safe_v<MsgReaderPattern>);
static_assert(!raw_only_proto::legacy_skip_safe_v<HeaderLenPattern>);
static_assert(!raw_only_proto::legacy_skip_safe_v<Pattern<TimeFmt<"{}">, Message>>);
static_assert(!raw_only_proto::legacy_skip_safe_v<Pattern<ThreadName, Literal<" ">, Message>>);
static_assert(!raw_only_proto::legacy_skip_safe_v<Pattern<SourceLocation, Literal<" ">, Message>>);
static_assert(raw_only_proto::pattern_header_len<MinimalPattern>(LogLevel::info) == 6);
static_assert(raw_only_proto::pattern_header_len<DefaultPattern>(LogLevel::info) == 33);
static_assert(raw_only_proto::pattern_header_len<LiteralBeforePattern>(LogLevel::info) == 7);
static_assert(raw_only_proto::classify_legacy_pattern<MinimalPattern>() ==
              raw_only_proto::PatternDisposition::legacy_skip_compatible);
static_assert(raw_only_proto::classify_legacy_pattern<NoMessagePattern>() ==
              raw_only_proto::PatternDisposition::fallback_full_pattern);
static_assert(raw_only_proto::classify_legacy_pattern<CountingPattern>() ==
              raw_only_proto::PatternDisposition::fallback_full_pattern);
static_assert(raw_only_proto::legacy_header_fits(1023));
static_assert(!raw_only_proto::legacy_header_fits(1024));

// ==========================================
// raw-only 语义差异样例：当前语义 vs legacy-safe 跳过 vs native raw
// ==========================================
TEST_CASE("Step08A current raw semantics and prototype message semantics samples",
          "[raw_only][step08a]")
{
    const std::string long_msg(2048, 'L');

    // MinimalPattern 短消息：当前/legacy-safe/native 三者一致。
    {
        RawCapture capture;
        auto log = async_logger<"raw_min_short">() | ManualPump {} | MinimalPattern {} |
                   RawCaptureSink<false> {&capture};
        LOG_INFO(log, "{}", std::string_view {"hello"});
        log.flush();
        REQUIRE(capture.writes == 1);
        REQUIRE(capture.message == "hello");

        char scratch[FormattedMsg::BUFFER_SIZE];
        const auto legacy = raw_only_proto::format_legacy_message(
            scratch,
            sizeof(scratch),
            "{}",
            raw_only_proto::pattern_header_len<MinimalPattern>(LogLevel::info),
            std::string_view {"hello"});
        REQUIRE(legacy.message == capture.message);
        const auto native = raw_only_proto::format_native_message(scratch,
                                                                  sizeof(scratch),
                                                                  "{}",
                                                                  std::string_view {"hello"});
        REQUIRE(native.message == capture.message);
    }

    // MinimalPattern 多行：当前/legacy-safe/native 保留用户换行。
    {
        RawCapture capture;
        auto log = async_logger<"raw_min_multiline">() | ManualPump {} | MinimalPattern {} |
                   RawCaptureSink<false> {&capture};
        LOG_INFO(log, "{}", std::string_view {"line1\nline2"});
        log.flush();
        REQUIRE(capture.message == "line1\nline2");

        char scratch[FormattedMsg::BUFFER_SIZE];
        const auto legacy = raw_only_proto::format_legacy_message(
            scratch,
            sizeof(scratch),
            "{}",
            raw_only_proto::pattern_header_len<MinimalPattern>(LogLevel::info),
            std::string_view {"line1\nline2"});
        REQUIRE(legacy.message == capture.message);
        const auto native =
            raw_only_proto::format_native_message(scratch,
                                                  sizeof(scratch),
                                                  "{}",
                                                  std::string_view {"line1\nline2"});
        REQUIRE(native.message == capture.message);
    }

    // MinimalPattern 长消息：legacy-safe 与当前逐字节一致；native 独立容量 1023，
    // 与当前 1016B body（受 header_len 影响）不同，说明不能静默切换语义。
    {
        RawCapture capture;
        auto log = async_logger<"raw_min_long">() | ManualPump {} | MinimalPattern {} |
                   RawCaptureSink<false> {&capture};
        LOG_INFO(log, "{}", std::string_view {long_msg});
        log.flush();
        REQUIRE(capture.message.size() == 1016);
        REQUIRE(capture.message.ends_with("...<truncated>"));

        char scratch[FormattedMsg::BUFFER_SIZE];
        const auto legacy = raw_only_proto::format_legacy_message(
            scratch,
            sizeof(scratch),
            "{}",
            raw_only_proto::pattern_header_len<MinimalPattern>(LogLevel::info),
            std::string_view {long_msg});
        REQUIRE(legacy.message.size() == capture.message.size());
        REQUIRE(legacy.message == capture.message);

        // 同步 raw 当前路径与异步 raw 当前路径的 legacy message 字节一致。
        RawCapture sync_capture;
        auto sync_log = sync_logger<ThreadSafe::False, "raw_sync_long">() | MinimalPattern {} |
                        RawCaptureSink<false> {&sync_capture};
        LOG_INFO(sync_log, "{}", std::string_view {long_msg});
        sync_log.flush();
        REQUIRE(sync_capture.writes == 1);
        REQUIRE(sync_capture.message == capture.message);

        const auto native = raw_only_proto::format_native_message(scratch,
                                                                  sizeof(scratch),
                                                                  "{}",
                                                                  std::string_view {long_msg});
        REQUIRE(native.message.size() == raw_only_proto::kNativeRawMessageCapacity);
        REQUIRE(native.message.size() == 1023);
        REQUIRE(native.message.ends_with("...<truncated>"));
        REQUIRE(native.message != capture.message);
    }

    // DefaultPattern 短/长消息：header_len=33，legacy-safe 仍与当前 raw 字节一致。
    {
        RawCapture short_capture;
        auto log = async_logger<"raw_default">() | ManualPump {} | DefaultPattern {} |
                   RawCaptureSink<false> {&short_capture};
        LOG_INFO(log, "{}", std::string_view {"hello"});
        LOG_INFO(log, "{}", std::string_view {long_msg});
        log.flush();
        REQUIRE(short_capture.message.size() == 1016 - 27); // 默认 header 多 27B
        REQUIRE(short_capture.message.ends_with("...<truncated>"));

        char scratch[FormattedMsg::BUFFER_SIZE];
        const auto legacy_short = raw_only_proto::format_legacy_message(
            scratch,
            sizeof(scratch),
            "{}",
            raw_only_proto::pattern_header_len<DefaultPattern>(LogLevel::info),
            std::string_view {"hello"});
        REQUIRE(legacy_short.message == "hello");
        const auto legacy_long = raw_only_proto::format_legacy_message(
            scratch,
            sizeof(scratch),
            "{}",
            raw_only_proto::pattern_header_len<DefaultPattern>(LogLevel::info),
            std::string_view {long_msg});
        REQUIRE(legacy_long.message == short_capture.message);
    }

    // 无 Message Pattern：当前 raw message 是完整 Pattern body（"INFO"）；
    // legacy 分类必须回退完整 Pattern；native raw 则只格式化参数（"ignored 42"）。
    {
        RawCapture capture;
        auto log = async_logger<"raw_no_msg">() | ManualPump {} | NoMessagePattern {} |
                   RawCaptureSink<false> {&capture};
        LOG_INFO(log, "ignored {}", 42);
        log.flush();
        REQUIRE(capture.message == "INFO");

        char scratch[FormattedMsg::BUFFER_SIZE];
        const auto native =
            raw_only_proto::format_native_message(scratch, sizeof(scratch), "ignored {}", 42);
        REQUIRE(native.message == "ignored 42");
        REQUIRE(native.message != capture.message);
    }

    // Message 后带 Literal/多个 Message：当前 body 包含 suffix/最后一次 Message；
    // 两者 legacy-safe 分类均为 fallback_full_pattern。
    {
        RawCapture after_capture;
        auto after_log = async_logger<"raw_lit_after">() | ManualPump {} | LiteralAfterPattern {} |
                         RawCaptureSink<false> {&after_capture};
        LOG_INFO(after_log, "{}", std::string_view {"msg"});
        after_log.flush();
        REQUIRE(after_capture.message == "msg tail");

        RawCapture multi_capture;
        auto multi_log = async_logger<"raw_multi_msg">() | ManualPump {} |
                         MultipleMessagePattern {} | RawCaptureSink<false> {&multi_capture};
        LOG_INFO(multi_log, "{}", std::string_view {"msg"});
        multi_log.flush();
        REQUIRE(multi_capture.message == "msg");
    }

    // 自定义 Pattern Field（读取 ctx.msg / 依赖 header_len）走完整 Pattern 回退；
    // native raw 不执行 Pattern，因此这些 Field 的计数保持 0。
    {
        g_msg_read_field_calls.store(0, std::memory_order_relaxed);
        g_header_len_field_calls.store(0, std::memory_order_relaxed);
        RawCapture msg_capture;
        auto msg_log = async_logger<"raw_msg_field">() | ManualPump {} | MsgReaderPattern {} |
                       RawCaptureSink<false> {&msg_capture};
        LOG_INFO(msg_log, "{}", std::string_view {"abc"});
        msg_log.flush();
        REQUIRE(g_msg_read_field_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(msg_capture.message == "abc");

        RawCapture hdr_capture;
        auto hdr_log = async_logger<"raw_hdr_field">() | ManualPump {} | HeaderLenPattern {} |
                       RawCaptureSink<false> {&hdr_capture};
        LOG_INFO(hdr_log, "{}", std::string_view {"abc"});
        hdr_log.flush();
        REQUIRE(g_header_len_field_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(hdr_capture.message == "abc");

        char scratch[FormattedMsg::BUFFER_SIZE];
        const auto before_msg = g_msg_read_field_calls.load(std::memory_order_relaxed);
        const auto before_hdr = g_header_len_field_calls.load(std::memory_order_relaxed);
        const auto native = raw_only_proto::format_native_message(scratch,
                                                                  sizeof(scratch),
                                                                  "{}",
                                                                  std::string_view {"abc"});
        REQUIRE(native.message == "abc");
        // native raw 语义不需要 Pattern：不会调用自定义 Field。
        REQUIRE(g_msg_read_field_calls.load(std::memory_order_relaxed) == before_msg);
        REQUIRE(g_header_len_field_calls.load(std::memory_order_relaxed) == before_hdr);
    }
}

// ==========================================
// JsonEventSink 当前输出逐字节保持不变
// ==========================================
TEST_CASE("Step08A current JsonEventSink raw output remains byte-compatible", "[raw_only][step08a]")
{
    ink_log::set_thread_name("step08a-json");
    const std::string path = temp_path("json_event");
    std::remove(path.c_str());
    const std::string payload = "quote \" slash \\ tab \t ctrl \x01 newline \n tail";
    {
        auto log = async_logger<"step08a_json", 64 * 1024, QueueFullPolicy::Block>() |
                   ManualPump {} | MinimalPattern {} |
                   JsonEventSink {path.c_str(), JsonEventSink::Mode::Trunc};
        LOG_INFO(log, "{}", std::string_view {payload});
        log.flush();
    }
    const auto lines = read_lines(path);
    REQUIRE(lines.size() == 1);
    const auto time = json_field_raw(lines[0], "time");
    const auto level = json_field_raw(lines[0], "level");
    const auto thread = json_field_raw(lines[0], "thread");
    const auto msg = json_field_raw(lines[0], "msg");
    REQUIRE(time.size() == 23);
    REQUIRE(level == "INFO");
    REQUIRE(thread == "step08a-json");
    std::string expected_escaped;
    for (const char c : payload)
    {
        switch (c)
        {
        case '"':
            expected_escaped += "\\\"";
            break;
        case '\\':
            expected_escaped += "\\\\";
            break;
        case '\n':
            expected_escaped += "\\n";
            break;
        case '\r':
            expected_escaped += "\\r";
            break;
        case '\t':
            expected_escaped += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20)
            {
                constexpr char hex[] = "0123456789abcdef";
                expected_escaped += "\\u00";
                expected_escaped.push_back(hex[(static_cast<unsigned char>(c) >> 4) & 0xF]);
                expected_escaped.push_back(hex[static_cast<unsigned char>(c) & 0xF]);
            }
            else
            {
                expected_escaped.push_back(c);
            }
        }
    }
    REQUIRE(msg == expected_escaped);
    REQUIRE(lines[0] == "{\"time\":\"" + time +
                            "\",\"level\":\"INFO\",\"thread\":\"step08a-json\",\"msg\":\"" +
                            expected_escaped + "\"}");
    std::remove(path.c_str());
}

// ==========================================
// 混合 raw + rendered、多个 raw Sink、一次解码与异常恢复
// ==========================================
TEST_CASE("Step08A mixed raw/rendered and multiple raw sinks decode once", "[raw_only][step08a]")
{
    RawCapture raw_a;
    RawCapture raw_b;
    std::string rendered;
    std::string errors;
    auto log = async_logger<"mixed_raw">() | ManualPump {} | CountingPattern {} |
               RawCaptureSink<false> {&raw_a} | RawCaptureSink<false> {&raw_b} |
               RenderedCaptureSink {&rendered};
    log.set_error_handler([&](std::string_view text) { errors.append(text); });

    constexpr int N = 6;
    g_formatter_calls.store(0, std::memory_order_relaxed);
    g_field_calls.store(0, std::memory_order_relaxed);
    for (int i = 0; i < N; ++i) { LOG_INFO(log, "value {}", CountingArg {i}); }
    log.flush();

    // 参数只格式化一次，Pattern 只执行一次；raw a/b 与 rendered 共享同一次解码/渲染。
    REQUIRE(g_formatter_calls.load(std::memory_order_relaxed) == N);
    REQUIRE(g_field_calls.load(std::memory_order_relaxed) == N);
    REQUIRE(raw_a.writes == static_cast<std::size_t>(N));
    REQUIRE(raw_b.writes == static_cast<std::size_t>(N));
    REQUIRE(raw_a.message_data == raw_b.message_data);
    REQUIRE(raw_a.message == raw_b.message);
    REQUIRE(raw_a.message == "value 5");
    REQUIRE(rendered == "#: value 0\n#: value 1\n#: value 2\n#: value 3\n#: value 4\n#: value 5\n");
    REQUIRE(errors.empty());

    // Sink 异常：本记录 raw_a 抛异常被捕获，raw_b/rendered 仍写出；下一记录恢复。
    raw_a.throw_next = true;
    LOG_INFO(log, "boom {}", CountingArg {7});
    log.flush();
    REQUIRE(raw_a.writes == static_cast<std::size_t>(N)); // 抛异常记录未写入
    REQUIRE(raw_b.writes == static_cast<std::size_t>(N + 1));
    REQUIRE(raw_b.message == "boom 7");
    REQUIRE(rendered.ends_with("#: boom 7\n"));
    REQUIRE(errors.find("step08a raw sink boom") != std::string::npos);

    LOG_INFO(log, "recovered {}", CountingArg {8});
    log.flush();
    REQUIRE(raw_a.writes == static_cast<std::size_t>(N + 1));
    REQUIRE(raw_a.message == "recovered 8");
    REQUIRE(raw_b.message == "recovered 8");
}

// ==========================================
// 事件时间、生产者线程、source、logger 与非拥有视图生命周期
// ==========================================
TEST_CASE("Step08A raw view carries event metadata and non-owning lifetime", "[raw_only][step08a]")
{
    RawCapture capture;
    auto log = async_logger<"raw_meta">() | ManualPump {} | MinimalPattern {} |
               RawCaptureSink<true> {&capture};
    ink_log::set_thread_name("step08a-main");
    std::uint64_t producer_tid = 0;
    std::thread producer(
        [&]
        {
            ink_log::set_thread_name("step08a-producer");
            producer_tid = thread_numeric_id();
            LOG_INFO(log, "meta {}", 1);
        });
    producer.join();
    log.flush();

    REQUIRE(capture.writes == 1);
    REQUIRE(capture.valid);
    REQUIRE(capture.message == "meta 1");
    REQUIRE(capture.level == LogLevel::info);
    REQUIRE(capture.logger == "raw_meta");
    REQUIRE(capture.thread_name == "step08a-producer");
    REQUIRE(capture.thread_id == producer_tid);
    REQUIRE(capture.had_event_time);
    REQUIRE(capture.source.find("38_raw_only_design_test.cpp") != std::string::npos);
    // Sink 在回调内复制内容，不保存非拥有视图；dispatch 返回后复制依然有效。
    REQUIRE(std::string(capture.message) == "meta 1");
    REQUIRE(capture.message_data != nullptr);
}

} // namespace
