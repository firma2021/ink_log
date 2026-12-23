#include "../log.hpp"
#include "test_sinks.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace
{

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kAllocCountingSupported = false;
#else
constexpr bool kAllocCountingSupported = true;
#endif

std::atomic<long long> g_alloc_count {0};
thread_local bool g_track_allocations = false;

} // namespace

#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
void* operator new(std::size_t size)
{
    if (g_track_allocations) { g_alloc_count.fetch_add(1, std::memory_order_relaxed); }
    if (void* p = std::malloc(size)) { return p; }
    throw std::bad_alloc {};
}
void* operator new[](std::size_t size)
{
    if (g_track_allocations) { g_alloc_count.fetch_add(1, std::memory_order_relaxed); }
    if (void* p = std::malloc(size)) { return p; }
    throw std::bad_alloc {};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
#endif

// 测试用 raw-record / rendered-line Sink 与未知 Sink。
namespace
{

struct RawCapture
{
    std::string message;
    std::string logger;
    std::string thread_name;
    std::string source_text;
    LogLevel level = LogLevel::trace;
    const char* message_ptr = nullptr;
    std::chrono::system_clock::time_point const* event_time_ptr = nullptr;
    std::uint64_t thread_id = 0;
    std::size_t writes = 0;
    bool throw_next = false;
};

class TestRawRecordSink
{
public:
    explicit TestRawRecordSink(RawCapture& capture) : capture_(&capture) {}

    void write(const LogRecordView& record, ErrorHandler const&)
    {
        if (capture_->throw_next)
        {
            capture_->throw_next = false;
            throw std::runtime_error {"raw sink boom"};
        }
        ++capture_->writes;
        capture_->message.assign(record.message);
        capture_->message_ptr = record.message.data();
        capture_->logger.assign(record.logger_name);
        capture_->thread_name.assign(record.producer_thread_name);
        capture_->thread_id = record.producer_thread_id;
        capture_->level = record.level;
        capture_->event_time_ptr = record.event_time;
        capture_->source_text = record.source.is_preformatted()
                                    ? record.source.preformatted
                                    : std::string_view {"<source_location>"};
    }

    void flush(ErrorHandler const&) {}

private:
    RawCapture* capture_;
};

template <bool AddColor>
class TestRenderedSink
{
public:
    explicit TestRenderedSink(std::string& out) : out_(&out) {}

    void write(const FormattedMsg& msg, ErrorHandler const&)
    {
        if (throw_next_)
        {
            throw_next_ = false;
            throw std::runtime_error {"rendered sink boom"};
        }
        if constexpr (AddColor) { out_->append("\x1b[32m"); }
        out_->append(msg.view());
        if constexpr (AddColor) { out_->append("\x1b[0m"); }
    }

    void flush(ErrorHandler const&) {}

    bool throw_next_ = false;

private:
    std::string* out_;
};

// 没有 SinkRequirementsTrait 特化的未知 Sink：继续走旧 FormattedMsg rendered_text 路径。
class UnknownLegacySink
{
public:
    explicit UnknownLegacySink(std::string& out) : out_(&out) {}

    void write(const FormattedMsg& msg, ErrorHandler const&) { out_->append(msg.view()); }
    void flush(ErrorHandler const&) {}

private:
    std::string* out_;
};

class MinLevelWarnSink
{
public:
    void write(const FormattedMsg&, ErrorHandler const&) {}
    void flush(ErrorHandler const&) {}
};

class MinLevelInfoSink
{
public:
    void write(const FormattedMsg&, ErrorHandler const&) {}
    void flush(ErrorHandler const&) {}
};

class NoAllocRawSink
{
public:
    void write(const LogRecordView&, ErrorHandler const&) noexcept { ++writes; }
    void flush(ErrorHandler const&) noexcept {}

    std::size_t writes = 0;
};

class NoAllocRenderedSink
{
public:
    void write(const FormattedMsg&, ErrorHandler const&) noexcept { ++writes; }
    void flush(ErrorHandler const&) noexcept {}

    std::size_t writes = 0;
};

std::atomic<int> g_custom_field_calls {0};

struct CountingUnknownField
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        g_custom_field_calls.fetch_add(1, std::memory_order_relaxed);
        const char* text = "#";
        if (pos < ctx.buf_end) { *pos++ = *text; }
        return pos;
    }
};

using CountingUnknownPattern = Pattern<CountingUnknownField, Literal<": ">, Message>;

} // namespace

template <>
struct SinkRequirementsTrait<TestRawRecordSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = field_bit(LogField::time) | field_bit(LogField::message) |
                  field_bit(LogField::thread_name) | field_bit(LogField::thread_id) |
                  field_bit(LogField::source_location) | field_bit(LogField::logger_name),
        .mode = SinkMode::raw_record,
        .time_source = TimeSource::event_time,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
    };
};

template <>
struct SinkRequirementsTrait<TestRenderedSink<false>>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_multiline_metadata = true,
        .adds_color = false,
        .min_level = LogLevel::trace,
    };
};

template <>
struct SinkRequirementsTrait<TestRenderedSink<true>>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_multiline_metadata = true,
        .adds_color = true,
        .min_level = LogLevel::trace,
    };
};

template <>
struct SinkRequirementsTrait<MinLevelWarnSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::warn,
    };
};

template <>
struct SinkRequirementsTrait<MinLevelInfoSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::info,
    };
};

template <>
struct SinkRequirementsTrait<NoAllocRawSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = field_bit(LogField::message),
        .mode = SinkMode::raw_record,
        .time_source = TimeSource::none,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
    };
};

template <>
struct SinkRequirementsTrait<NoAllocRenderedSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
    };
};

namespace
{

// 编译期需求断言：内置 Sink 映射、合并规则、保守路径、时间源区分。
static_assert(SinkRequirementsTrait<ConsoleSink>::known);
static_assert(SinkRequirementsTrait<ConsoleSink>::value.mode == SinkMode::rendered_text);
static_assert(SinkRequirementsTrait<ConsoleSink>::value.adds_color);
static_assert(SinkRequirementsTrait<ConsoleSink>::value.needs_multiline_metadata);
static_assert(SinkRequirementsTrait<FileSink>::known);
static_assert(!SinkRequirementsTrait<FileSink>::value.adds_color);
static_assert(SinkRequirementsTrait<FileSink>::value.needs_multiline_metadata);
static_assert(SinkRequirementsTrait<RotatingFileSink>::value.time_source ==
              TimeSource::sink_local_time);
static_assert(!SinkRequirementsTrait<RotatingFileSink>::value.needs_multiline_metadata);
static_assert(SinkRequirementsTrait<JsonSink>::known);
static_assert(SinkRequirementsTrait<JsonSink>::value.mode == SinkMode::rendered_text);
static_assert(SinkRequirementsTrait<JsonSink>::value.time_source == TimeSource::sink_local_time);
static_assert(!SinkRequirementsTrait<JsonSink>::value.needs_producer_event_time);
static_assert(!SinkRequirementsTrait<JsonSink>::value.needs_producer_thread);
static_assert(field_required(SinkRequirementsTrait<JsonSink>::value.fields, LogField::message));
static_assert(field_required(SinkRequirementsTrait<JsonSink>::value.fields, LogField::time));
static_assert(SinkRequirementsTrait<JsonEventSink>::known);
static_assert(SinkRequirementsTrait<JsonEventSink>::value.mode == SinkMode::raw_record);
static_assert(SinkRequirementsTrait<JsonEventSink>::value.time_source == TimeSource::event_time);
static_assert(SinkRequirementsTrait<JsonEventSink>::value.needs_producer_event_time);
static_assert(SinkRequirementsTrait<JsonEventSink>::value.needs_producer_thread);

static_assert(!SinkRequirementsTrait<UnknownLegacySink>::known);
static_assert(SinkRequirementsTrait<UnknownLegacySink>::value.fields == all_fields_mask);
static_assert(SinkRequirementsTrait<UnknownLegacySink>::value.time_source ==
              TimeSource::event_time);
static_assert(SinkRequirementsTrait<UnknownLegacySink>::value.adds_color);

constexpr RecordRequirements kMinimalConsoleFile =
    collect_sink_requirements<MinimalPattern, ConsoleSink, FileSink>();
static_assert(kMinimalConsoleFile.fields == field_bit(LogField::message));
static_assert(!kMinimalConsoleFile.needs_event_time);
static_assert(!kMinimalConsoleFile.needs_sink_local_time);
static_assert(kMinimalConsoleFile.needs_rendered_text);
static_assert(!kMinimalConsoleFile.needs_raw_record);
static_assert(kMinimalConsoleFile.needs_multiline_metadata);
static_assert(kMinimalConsoleFile.adds_color);
static_assert(kMinimalConsoleFile.all_fields_known);
static_assert(!kMinimalConsoleFile.has_unknown_sink);
static_assert(kMinimalConsoleFile.min_level == LogLevel::trace);

constexpr RecordRequirements kDefaultFile =
    collect_sink_requirements<DefaultPattern, FileSink>();
static_assert(kDefaultFile.fields ==
              (field_bit(LogField::time) | field_bit(LogField::message)));
static_assert(kDefaultFile.needs_event_time);
static_assert(kDefaultFile.needs_rendered_text);
static_assert(!kDefaultFile.needs_sink_local_time);

// MinimalPattern + legacy JsonSink：保持旧 FormattedMsg/写出时时间与线程语义。
constexpr RecordRequirements kMinimalJson =
    collect_sink_requirements<MinimalPattern, JsonSink>();
static_assert(!kMinimalJson.needs_event_time);
static_assert(kMinimalJson.needs_sink_local_time);
static_assert(!kMinimalJson.needs_raw_record);
static_assert(!kMinimalJson.needs_producer_event_time);
static_assert(kMinimalJson.needs_rendered_text);
static_assert(field_required(kMinimalJson.fields, LogField::time));
static_assert(field_required(kMinimalJson.fields, LogField::message));
static_assert(field_required(kMinimalJson.fields, LogField::thread_name));
static_assert(kMinimalJson.all_fields_known);

// MinimalPattern + JsonEventSink：事件/生产者线程需求不能被 MinimalPattern 省略。
constexpr RecordRequirements kMinimalJsonEvent =
    collect_sink_requirements<MinimalPattern, JsonEventSink>();
static_assert(kMinimalJsonEvent.needs_event_time);
static_assert(!kMinimalJsonEvent.needs_sink_local_time);
static_assert(kMinimalJsonEvent.needs_raw_record);
static_assert(!kMinimalJsonEvent.needs_rendered_text);
static_assert(kMinimalJsonEvent.needs_producer_event_time);
static_assert(kMinimalJsonEvent.needs_producer_thread);
static_assert(field_required(kMinimalJsonEvent.fields, LogField::time));
static_assert(field_required(kMinimalJsonEvent.fields, LogField::message));
static_assert(field_required(kMinimalJsonEvent.fields, LogField::thread_name));
static_assert(field_required(kMinimalJsonEvent.fields, LogField::thread_id));
static_assert(kMinimalJsonEvent.all_fields_known);

// MinimalPattern + RotatingFileSink：轮转/周期 flush 的本地时间不强迫事件时间。
constexpr RecordRequirements kMinimalRotating =
    collect_sink_requirements<MinimalPattern, RotatingFileSink>();
static_assert(!kMinimalRotating.needs_event_time);
static_assert(kMinimalRotating.needs_sink_local_time);
static_assert(kMinimalRotating.fields == field_bit(LogField::message));
static_assert(kMinimalRotating.needs_rendered_text);
static_assert(!kMinimalRotating.needs_raw_record);

// JsonEventSink + RotatingFileSink 同时存在：事件时间与本地时间分别保留，模式也可同时存在。
constexpr RecordRequirements kJsonRotating =
    collect_sink_requirements<MinimalPattern, JsonEventSink, RotatingFileSink>();
static_assert(kJsonRotating.needs_event_time);
static_assert(kJsonRotating.needs_sink_local_time);
static_assert(kJsonRotating.needs_producer_event_time);
static_assert(kJsonRotating.needs_producer_thread);
static_assert(kJsonRotating.needs_raw_record);
static_assert(kJsonRotating.needs_rendered_text);

// 未知 Sink 与未知 Field 走保守需求，不丢字段/时间。
constexpr RecordRequirements kUnknownSink =
    collect_sink_requirements<MinimalPattern, UnknownLegacySink>();
static_assert(kUnknownSink.fields == all_fields_mask);
static_assert(kUnknownSink.needs_event_time);
static_assert(kUnknownSink.needs_rendered_text);
static_assert(!kUnknownSink.needs_raw_record);
static_assert(kUnknownSink.has_unknown_sink);
static_assert(!kUnknownSink.all_fields_known);
static_assert(kUnknownSink.adds_color);

constexpr RecordRequirements kUnknownField =
    collect_sink_requirements<CountingUnknownPattern, FileSink>();
static_assert(kUnknownField.fields == all_fields_mask);
static_assert(kUnknownField.needs_event_time);
static_assert(!kUnknownField.all_fields_known);
static_assert(!kUnknownField.has_unknown_sink);

static_assert(collect_sink_requirements<MinimalPattern>().fields ==
              field_bit(LogField::message));
static_assert(collect_sink_requirements<MinimalPattern>().min_level == LogLevel::trace);
static_assert(!collect_sink_requirements<MinimalPattern>().needs_rendered_text);

static_assert(collect_sink_requirements<MinimalPattern, MinLevelWarnSink>().min_level ==
              LogLevel::warn);
static_assert(
    collect_sink_requirements<MinimalPattern, MinLevelWarnSink, MinLevelInfoSink>().min_level ==
    LogLevel::info);

static_assert(SinkRequirementsForList<MinimalPattern, SinkList<ConsoleSink, FileSink>>::value
                  .fields == field_bit(LogField::message));
static_assert(SinkRequirementsForList<MinimalPattern, SinkList<ConsoleSink, FileSink>>::value
                  .adds_color);

static_assert(std::is_trivially_copyable_v<RecordRequirements>);
static_assert(std::is_trivially_copyable_v<LogRecordView>);

struct ErrorCounter
{
    int count = 0;
    void operator()(std::string_view) noexcept { ++count; }
};

// 测试原型分发器（不进入生产 SinkList 路径）：
// - 需求计划在类型/配置阶段用 collect_sink_requirements 一次算好；
// - 每条记录只构造一次 LogRecordView，且仅在需要 rendered_text 时渲染一次 Pattern；
// - raw_record 与 rendered_text Sink 可以在同一次 dispatch 中同时接收同一记录。
template <typename PatternType, typename... Sinks>
class ProtoRecordDispatcher
{
public:
    static constexpr RecordRequirements plan =
        collect_sink_requirements<PatternType, Sinks...>();

    explicit ProtoRecordDispatcher(ErrorHandler handler, Sinks... sinks)
        : sinks_(std::move(sinks)...), handler_(std::move(handler))
    {}

    std::size_t dispatch(LogLevel level,
                         std::string_view message,
                         SourceLocData source,
                         std::string_view logger_name,
                         std::chrono::system_clock::time_point const* event_time,
                         std::string_view producer_thread_name,
                         std::uint64_t producer_thread_id)
    {
        LogRecordView view {};
        view.level = level;
        view.message = message;
        view.source = source;
        view.logger_name = logger_name;
        view.event_time = plan.needs_event_time ? event_time : nullptr;
        view.producer_thread_name = producer_thread_name;
        view.producer_thread_id = producer_thread_id;

        FormattedMsg rendered {};
        if constexpr (plan.needs_rendered_text)
        {
            rendered.level = level;
            rendered.header_len = 0;
            FormatContext ctx {rendered.buf,
                               rendered.buf + FormattedMsg::BUFFER_SIZE - 1,
                               level,
                               level_name(level),
                               message,
                               source,
                               logger_name,
                               rendered.header_len,
                               view.event_time};
            char* end = format_pattern(rendered.buf, ctx, PatternType {});
            rendered.total_len = static_cast<int>(end - rendered.buf);
            if (rendered.total_len < static_cast<int>(FormattedMsg::BUFFER_SIZE) - 1)
            {
                rendered.buf[rendered.total_len] = '\n';
                ++rendered.total_len;
            }
        }

        auto call_one = [&](auto& sink)
        {
            using SinkT = std::decay_t<decltype(sink)>;
            constexpr SinkMode mode = SinkRequirementsTrait<SinkT>::value.mode;
            try
            {
                if constexpr (mode == SinkMode::raw_record)
                {
                    sink.write(view, handler_);
                }
                else
                {
                    sink.write(rendered, handler_);
                }
            }
            catch (const std::exception& e)
            {
                report(std::string_view {e.what()});
            }
            catch (...)
            {
                report(std::string_view {"unknown sink exception"});
            }
        };

        std::apply([&](auto&... sink) { (call_one(sink), ...); }, sinks_);
        return sizeof(LogRecordView);
    }

    std::tuple<Sinks...> sinks_;
    ErrorHandler handler_;

private:
    void report(std::string_view text) noexcept
    {
        if (handler_) { handler_(text); }
        else { default_error_handler(text); }
    }
};

} // namespace

TEST_CASE("Step06B requirement mappings and merge are compile-time testable",
          "[sink_requirements][step06b]")
{
    // 运行时再次核对关键合并结果，编译期断言见文件上部。
    constexpr auto plan = collect_sink_requirements<MinimalPattern, ConsoleSink, FileSink>();
    REQUIRE(plan.fields == field_bit(LogField::message));
    REQUIRE(!plan.needs_event_time);
    REQUIRE(plan.needs_rendered_text);
    REQUIRE(!plan.needs_raw_record);
    REQUIRE(plan.needs_multiline_metadata);
    REQUIRE(plan.adds_color);

    constexpr auto json_plan = collect_sink_requirements<MinimalPattern, JsonSink>();
    REQUIRE(!json_plan.needs_event_time);
    REQUIRE(json_plan.needs_sink_local_time);
    REQUIRE(!json_plan.needs_raw_record);
    REQUIRE(!json_plan.needs_producer_event_time);
    REQUIRE(field_required(json_plan.fields, LogField::time));
    constexpr auto json_event_plan =
        collect_sink_requirements<MinimalPattern, JsonEventSink>();
    REQUIRE(json_event_plan.needs_event_time);
    REQUIRE(json_event_plan.needs_raw_record);
    REQUIRE(json_event_plan.needs_producer_event_time);
    REQUIRE(json_event_plan.needs_producer_thread);

    constexpr auto rotating_plan =
        collect_sink_requirements<MinimalPattern, RotatingFileSink>();
    REQUIRE(!rotating_plan.needs_event_time);
    REQUIRE(rotating_plan.needs_sink_local_time);

    constexpr auto unknown_plan =
        collect_sink_requirements<MinimalPattern, UnknownLegacySink>();
    REQUIRE(unknown_plan.fields == all_fields_mask);
    REQUIRE(unknown_plan.has_unknown_sink);
    REQUIRE(!unknown_plan.all_fields_known);
}

TEST_CASE("Step06B raw-record and rendered-line sinks share one decoded record",
          "[sink_requirements][step06b]")
{
    RawCapture capture;
    capture.message.reserve(64);
    capture.logger.reserve(16);
    capture.thread_name.reserve(16);
    capture.source_text.reserve(32);
    std::string rendered;
    rendered.reserve(128);
    ErrorCounter errors;

    ProtoRecordDispatcher<MinimalPattern, TestRawRecordSink, TestRenderedSink<false>> dispatcher(
        [&](std::string_view) noexcept { errors.count++; },
        TestRawRecordSink {capture},
        TestRenderedSink<false> {rendered});

    const std::string message = "hello raw+rendered";
    const std::string logger_name = "app";
    const std::string thread_name = "worker-7";
    const auto event_time = std::chrono::system_clock::time_point {
        std::chrono::milliseconds {1234567}};
    SourceLocData loc {"file.cpp:10 in test"};

    const auto bytes = dispatcher.dispatch(LogLevel::info,
                                           message,
                                           loc,
                                           logger_name,
                                           &event_time,
                                           thread_name,
                                           77);
    REQUIRE(bytes == sizeof(LogRecordView));
    REQUIRE(capture.writes == 1);
    REQUIRE(capture.message == message);
    REQUIRE(capture.message_ptr == message.data()); // 非拥有视图，不复制正文
    REQUIRE(capture.logger == logger_name);
    REQUIRE(capture.thread_name == thread_name);
    REQUIRE(capture.thread_id == 77);
    REQUIRE(capture.level == LogLevel::info);
    REQUIRE(capture.event_time_ptr == &event_time);
    REQUIRE(capture.source_text == "file.cpp:10 in test");
    REQUIRE(rendered == "INFO: hello raw+rendered\n");
    REQUIRE(errors.count == 0);

    // 计划同时包含 raw_record 和 rendered_text；需求是配置阶段静态得到的。
    static_assert(decltype(dispatcher)::plan.needs_raw_record);
    static_assert(decltype(dispatcher)::plan.needs_rendered_text);
    static_assert(decltype(dispatcher)::plan.needs_event_time);
}

TEST_CASE("Step06B color is isolated to colored rendered sink and shared text stays clean",
          "[sink_requirements][step06b]")
{
    RawCapture capture;
    capture.message.reserve(64);
    capture.logger.reserve(16);
    capture.thread_name.reserve(16);
    capture.source_text.reserve(32);
    std::string colored;
    std::string plain;
    colored.reserve(128);
    plain.reserve(128);

    ProtoRecordDispatcher<MinimalPattern,
                          TestRawRecordSink,
                          TestRenderedSink<true>,
                          TestRenderedSink<false>>
        dispatcher(ErrorHandler {default_error_handler},
                   TestRawRecordSink {capture},
                   TestRenderedSink<true> {colored},
                   TestRenderedSink<false> {plain});

    const std::string message = "color-isolation";
    const auto t = std::chrono::system_clock::now();
    SourceLocData loc {"color.cpp:1"};
    (void)dispatcher.dispatch(LogLevel::info,
                              message,
                              loc,
                              "color",
                              &t,
                              "thread",
                              9);

    REQUIRE(colored == "\x1b[32mINFO: color-isolation\n\x1b[0m");
    REQUIRE(plain == "INFO: color-isolation\n");
    REQUIRE(plain.find('\x1b') == std::string::npos);
    REQUIRE(capture.message == message);
    REQUIRE(capture.message.find('\x1b') == std::string::npos);
    static_assert(decltype(dispatcher)::plan.adds_color);
}

TEST_CASE("Step06B unknown Sink uses conservative legacy rendered path without losing fields",
          "[sink_requirements][step06b]")
{
    std::string legacy_out;
    std::string plain_out;
    legacy_out.reserve(128);
    plain_out.reserve(128);
    ErrorCounter errors;

    ProtoRecordDispatcher<MinimalPattern, UnknownLegacySink, TestRenderedSink<false>> dispatcher(
        [&](std::string_view) noexcept { errors.count++; },
        UnknownLegacySink {legacy_out},
        TestRenderedSink<false> {plain_out});

    const std::string message = "unknown sink still rendered";
    const auto t = std::chrono::system_clock::now();
    SourceLocData loc {"unknown.cpp:2"};
    (void)dispatcher.dispatch(LogLevel::warn, message, loc, "legacy", &t, "th", 3);

    REQUIRE(legacy_out == "WARN: unknown sink still rendered\n");
    REQUIRE(plain_out == legacy_out);
    REQUIRE(errors.count == 0);
    static_assert(decltype(dispatcher)::plan.fields == all_fields_mask);
    static_assert(decltype(dispatcher)::plan.has_unknown_sink);
    static_assert(decltype(dispatcher)::plan.needs_event_time);
}

TEST_CASE("Step06B custom unknown Field stays conservative and renders once",
          "[sink_requirements][step06b]")
{
    RawCapture capture;
    capture.message.reserve(4096);
    capture.logger.reserve(16);
    capture.thread_name.reserve(16);
    capture.source_text.reserve(32);
    std::string rendered;
    rendered.reserve(2048);
    ErrorCounter errors;

    ProtoRecordDispatcher<CountingUnknownPattern, TestRawRecordSink, TestRenderedSink<false>>
        dispatcher([&](std::string_view) noexcept { errors.count++; },
                   TestRawRecordSink {capture},
                   TestRenderedSink<false> {rendered});

    const std::string message(2048, 'm');
    const auto t = std::chrono::system_clock::now();
    SourceLocData loc {"custom.cpp:3"};
    g_custom_field_calls.store(0, std::memory_order_relaxed);
    (void)dispatcher.dispatch(LogLevel::info, message, loc, "custom", &t, "th", 5);

    // 自定义未知 Field 走保守需求：所有字段、事件时间，且渲染一次（不按 Sink 重复格式化）。
    REQUIRE(g_custom_field_calls.load(std::memory_order_relaxed) == 1);
    REQUIRE(capture.writes == 1);
    REQUIRE(capture.message.size() == 2048);
    REQUIRE(capture.message == message);
    REQUIRE(capture.event_time_ptr == &t);
    REQUIRE(rendered.ends_with("...<truncated>\n"));
    REQUIRE(rendered.find("#: " + std::string(900, 'm')) != std::string::npos);
    REQUIRE(errors.count == 0);
    static_assert(decltype(dispatcher)::plan.fields == all_fields_mask);
    static_assert(decltype(dispatcher)::plan.needs_event_time);
    static_assert(!decltype(dispatcher)::plan.all_fields_known);
}

TEST_CASE("Step06B raw-only plan skips rendered formatting and LogRecordView is non-owning",
          "[sink_requirements][step06b]")
{
    RawCapture capture;
    capture.message.reserve(256);
    capture.logger.reserve(32);
    capture.thread_name.reserve(32);
    capture.source_text.reserve(32);
    ErrorCounter errors;

    ProtoRecordDispatcher<CountingUnknownPattern, TestRawRecordSink> dispatcher(
        [&](std::string_view) noexcept { errors.count++; }, TestRawRecordSink {capture});

    std::string message = "mutable-source-buffer";
    std::string logger_name = "logger";
    std::string thread_name = "producer";
    const auto event_time = std::chrono::system_clock::time_point {
        std::chrono::milliseconds {42}};
    SourceLocData loc {"lifetime.cpp:4"};
    g_custom_field_calls.store(0, std::memory_order_relaxed);

    (void)dispatcher.dispatch(LogLevel::info,
                              message,
                              loc,
                              logger_name,
                              &event_time,
                              thread_name,
                              123);
    REQUIRE(capture.writes == 1);
    REQUIRE(capture.message == message);
    REQUIRE(capture.message_ptr == message.data());
    REQUIRE(capture.event_time_ptr == &event_time);
    REQUIRE(capture.thread_id == 123);
    REQUIRE(g_custom_field_calls.load(std::memory_order_relaxed) == 0); // raw-only 不渲染
    static_assert(!decltype(dispatcher)::plan.needs_rendered_text);
    static_assert(decltype(dispatcher)::plan.needs_raw_record);

    // LogRecordView 只是非拥有视图：修改源 buffer 后，保存的 data 指针看到变化。
    const char* data_ptr = capture.message_ptr;
    REQUIRE(data_ptr == message.data());
    message[0] = 'M';
    REQUIRE(data_ptr[0] == 'M');
    // 视图本身是 trivially copyable 的短生命周期值对象，没有拥有型成员。
    static_assert(std::is_trivially_copyable_v<LogRecordView>);
    static_assert(std::is_trivially_destructible_v<LogRecordView>);

    // 生命周期契约：视图只在当前 dispatch 内有效；不放入 SPSC、不由 Sink 保存。
    LogRecordView direct {};
    direct.message = message;
    direct.event_time = &event_time;
    REQUIRE(direct.message.data() == message.data());
    REQUIRE(direct.event_time == &event_time);
}

TEST_CASE("Step06B sink exception does not emit half message and next message recovers",
          "[sink_requirements][step06b]")
{
    RawCapture capture;
    capture.message.reserve(64);
    capture.logger.reserve(16);
    capture.thread_name.reserve(16);
    capture.source_text.reserve(32);
    std::string rendered;
    rendered.reserve(128);
    ErrorCounter errors;

    ProtoRecordDispatcher<MinimalPattern, TestRawRecordSink, TestRenderedSink<false>> dispatcher(
        [&](std::string_view) noexcept { errors.count++; },
        TestRawRecordSink {capture},
        TestRenderedSink<false> {rendered});

    const std::string message = "exception-recovery";
    const auto t = std::chrono::system_clock::now();
    SourceLocData loc {"exception.cpp:5"};
    capture.throw_next = true;
    (void)dispatcher.dispatch(LogLevel::info, message, loc, "exc", &t, "th", 1);

    // raw sink 在写前抛异常：没有半条 raw 记录；rendered sink 在同一记录中仍正常写出。
    REQUIRE(capture.writes == 0);
    REQUIRE(capture.message.empty());
    REQUIRE(rendered == "INFO: exception-recovery\n");
    REQUIRE(errors.count == 1);

    (void)dispatcher.dispatch(LogLevel::info, message, loc, "exc", &t, "th", 1);
    REQUIRE(capture.writes == 1);
    REQUIRE(capture.message == message);
    REQUIRE(rendered == "INFO: exception-recovery\nINFO: exception-recovery\n");
    REQUIRE(errors.count == 1);
}

TEST_CASE("Step06B requirement plan and dispatch hot path perform no heap allocation",
          "[sink_requirements][step06b]")
{
    NoAllocRawSink raw;
    NoAllocRenderedSink rendered;
    ProtoRecordDispatcher<MinimalPattern, NoAllocRawSink, NoAllocRenderedSink> dispatcher(
        ErrorHandler {default_error_handler}, raw, rendered);

    const std::string message = "alloc-check";
    SourceLocData loc {"alloc.cpp:6"};
    const auto t = std::chrono::system_clock::now();

    // 预热（避免首次调用的 Catch2/外部一次性分配进入计数窗口）
    (void)dispatcher.dispatch(LogLevel::info, message, loc, "alloc", &t, "th", 1);

    if (!kAllocCountingSupported) { SKIP("allocation counting is incompatible with ASAN/TSAN"); }

    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocations = true;
    (void)dispatcher.dispatch(LogLevel::info, message, loc, "alloc", &t, "th", 1);
    g_track_allocations = false;
    const auto allocs = g_alloc_count.load(std::memory_order_relaxed);

    REQUIRE(allocs == 0);
    REQUIRE(std::get<0>(dispatcher.sinks_).writes == 2);
    REQUIRE(std::get<1>(dispatcher.sinks_).writes == 2);
    static_assert(std::is_trivially_copyable_v<RecordRequirements>);
}
