#include "../log.hpp"
#include "test_sinks.hpp"
#include "test_temp_path.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kAllocCountingSupported = false;
#else
constexpr bool kAllocCountingSupported = true;
#endif

std::atomic<long long> g_alloc_count {0};
thread_local bool g_track_allocations = false;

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

struct CountingArg
{
    int value = 0;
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

using CountingPattern = Pattern<CountingField, Literal<": ">, Message>;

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

namespace
{

struct RawCapture
{
    std::string message;
    std::string logger;
    std::string thread_name;
    std::string source_text;
    LogLevel level = LogLevel::trace;
    std::uint64_t thread_id = 0;
    bool had_event_time = false;
    bool valid = true;
    std::chrono::system_clock::time_point event_time {};
    std::size_t writes = 0;
    bool throw_next = false;
};

class CapturingRawSink
{
public:
    explicit CapturingRawSink(RawCapture& capture) : capture_(&capture) {}

    void write_record(const LogRecordView& record, ErrorHandler const&)
    {
        if (capture_->throw_next)
        {
            capture_->throw_next = false;
            throw std::runtime_error {"raw sink boom"};
        }
        ++capture_->writes;
        capture_->valid = record.valid;
        capture_->message.assign(record.message);
        capture_->logger.assign(record.logger_name);
        capture_->thread_name.assign(record.producer_thread_name);
        capture_->thread_id = record.producer_thread_id;
        capture_->level = record.level;
        capture_->source_text.assign(record.source.is_preformatted()
                                         ? record.source.preformatted
                                         : std::string_view {"<source_location>"});
        capture_->had_event_time = record.event_time != nullptr;
        if (record.event_time != nullptr) { capture_->event_time = *record.event_time; }
    }

    // 保留旧 Sink concept（管道追加时仍要求 write(FormattedMsg)）。
    void write(const FormattedMsg&, ErrorHandler const&) {}
    void flush(ErrorHandler const&) {}

private:
    RawCapture* capture_;
};

template <bool AddColor>
class CapturingLineSink
{
public:
    explicit CapturingLineSink(std::string* out) : out_(out) {}

    void write_line(const RenderedLine& line, ErrorHandler const&)
    {
        if (throw_next_)
        {
            throw_next_ = false;
            throw std::runtime_error {"line sink boom"};
        }
        ++writes;
        last_data = line.data;
        last_size = line.size;
        if constexpr (AddColor) { out_->append("\x1b[32m"); }
        out_->append(line.view());
        if constexpr (AddColor) { out_->append("\x1b[0m"); }
    }

    void write(const FormattedMsg& msg, ErrorHandler const&)
    {
        const RenderedLine line = make_rendered_line(msg);
        write_line(line, default_error_handler);
    }

    void flush(ErrorHandler const&) {}

    std::size_t writes = 0;
    const char* last_data = nullptr;
    std::size_t last_size = 0;
    bool throw_next_ = false;

private:
    std::string* out_;
};

struct NoAllocCounters
{
    std::size_t raw_writes = 0;
    std::size_t line_writes = 0;
    std::size_t last_size = 0;
};

class NoAllocRawSink
{
public:
    explicit NoAllocRawSink(NoAllocCounters& counters) : counters_(&counters) {}

    void write_record(const LogRecordView& record, ErrorHandler const&) noexcept
    {
        ++counters_->raw_writes;
        counters_->last_size = record.message.size();
    }
    void write(const FormattedMsg&, ErrorHandler const&) noexcept {}
    void flush(ErrorHandler const&) noexcept {}

private:
    NoAllocCounters* counters_;
};

class NoAllocLineSink
{
public:
    explicit NoAllocLineSink(NoAllocCounters& counters) : counters_(&counters) {}

    void write_line(const RenderedLine& line, ErrorHandler const&) noexcept
    {
        ++counters_->line_writes;
        counters_->last_size = line.size;
    }
    void write(const FormattedMsg&, ErrorHandler const&) noexcept {}
    void flush(ErrorHandler const&) noexcept {}

private:
    NoAllocCounters* counters_;
};

// 运行时虚拟 Sink 边界测试对象。
class ConfigurableRuntimeSink : public RuntimeSink
{
public:
    explicit ConfigurableRuntimeSink(SinkRequirements requirements)
        : requirements_(requirements)
    {}

    [[nodiscard]] SinkRequirements requirements() const noexcept override
    {
        ++requirements_calls;
        return requirements_;
    }

    void write_record(const LogRecordView& record,
                      ErrorHandler const&) noexcept override
    {
        ++record_calls;
        last_record_size = record.message.size();
    }

    void write_line(const RenderedLine& line, ErrorHandler const&) noexcept override
    {
        ++line_calls;
        last_data = line.data;
        last_line_size = line.size;
    }

    void flush(ErrorHandler const&) noexcept override { ++flush_calls; }

    mutable std::size_t requirements_calls = 0;
    std::size_t record_calls = 0;
    std::size_t line_calls = 0;
    std::size_t flush_calls = 0;
    std::size_t last_record_size = 0;
    const char* last_data = nullptr;
    std::size_t last_line_size = 0;

private:
    SinkRequirements requirements_;
};

// 未知旧 Sink：没有 SinkRequirementsTrait 特化。
class UnknownRuntimeLegacySink
{
public:
    explicit UnknownRuntimeLegacySink(std::string& out) : out_(&out) {}
    void write(const FormattedMsg& msg, ErrorHandler const&) { out_->append(msg.view()); }
    void flush(ErrorHandler const&) {}

private:
    std::string* out_;
};

} // namespace

template <>
struct SinkRequirementsTrait<CapturingRawSink>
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
struct SinkRequirementsTrait<CapturingLineSink<false>>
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
struct SinkRequirementsTrait<CapturingLineSink<true>>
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
struct SinkRequirementsTrait<NoAllocRawSink>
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
struct SinkRequirementsTrait<NoAllocLineSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

namespace
{

static_assert(SinkRequirementsTrait<JsonSink>::value.mode == SinkMode::rendered_text);
static_assert(SinkRequirementsTrait<JsonEventSink>::value.mode == SinkMode::raw_record);
static_assert(!SinkRequirementsTrait<JsonSink>::value.needs_producer_event_time);
static_assert(SinkRequirementsTrait<JsonEventSink>::value.needs_producer_event_time);
static_assert(SinkProducerMetadataTrait<JsonSink>::needs_event_time == false);
static_assert(SinkProducerMetadataTrait<JsonEventSink>::needs_event_time);
static_assert(sink_list_uses_raw_record_v<SinkList<JsonEventSink, CapturingLineSink<false>>>);
static_assert(!sink_list_uses_raw_record_v<SinkList<JsonSink, CapturingLineSink<false>>>);
static_assert(std::is_trivially_copyable_v<LogRecordView>);
static_assert(std::is_trivially_destructible_v<LogRecordView>);
static_assert(std::is_trivially_copyable_v<RenderedLine>);

// 单条记录同时有 raw + rendered Sink：参数只格式化一次，raw 视图与 rendered 共享该记录。
TEST_CASE("Step06C2 raw and rendered sinks decode arguments once in production dispatch",
          "[logrecord_dispatch][step06c2]")
{
    ink_log::set_thread_name("step06c2-producer");
    RawCapture capture;
    std::string rendered;
    auto logger = async_logger<"raw_render_view">() | ManualPump{} | MinimalPattern {} |
                  CapturingRawSink {capture} | CapturingLineSink<false> {&rendered};

    constexpr int N = 5;
    g_formatter_calls.store(0, std::memory_order_relaxed);
    for (int i = 0; i < N; ++i) { LOG_INFO(logger, "value {}", CountingArg {i}); }
    logger.flush();

    REQUIRE(g_formatter_calls.load(std::memory_order_relaxed) == N); // 不是 2N
    REQUIRE(capture.writes == static_cast<std::size_t>(N));
    REQUIRE(capture.valid);
    REQUIRE(capture.level == LogLevel::info);
    REQUIRE(capture.logger == "raw_render_view");
    REQUIRE(capture.thread_name == "step06c2-producer");
    REQUIRE(capture.thread_id == thread_numeric_id());
    REQUIRE(capture.had_event_time);
    REQUIRE(capture.message == "value 4");
    REQUIRE(capture.source_text.find("35_logrecord_dispatch_test.cpp") != std::string::npos);
    REQUIRE(rendered == "INFO: value 0\nINFO: value 1\nINFO: value 2\nINFO: value 3\nINFO: value 4\n");
}

// 多个相同文本组 Sink 共享同一个 RenderedLine；颜色只在着色 Sink 写出阶段添加。
TEST_CASE("Step06C2 rendered output group shares one render and isolates color",
          "[logrecord_dispatch][step06c2]")
{
    std::string plain_a;
    std::string plain_b;
    std::string colored;
    auto logger = async_logger<"color_group">() | ManualPump{} | CountingPattern {} |
                  CapturingLineSink<false> {&plain_a} | CapturingLineSink<false> {&plain_b} |
                  CapturingLineSink<true> {&colored};

    constexpr int N = 4;
    g_field_calls.store(0, std::memory_order_relaxed);
    for (int i = 0; i < N; ++i) { LOG_INFO(logger, "color {}", i); }
    logger.flush();

    REQUIRE(g_field_calls.load(std::memory_order_relaxed) == N); // 多 Sink 只渲染一次
    REQUIRE(plain_a == "#: color 0\n#: color 1\n#: color 2\n#: color 3\n");
    REQUIRE(plain_b == plain_a);
    REQUIRE(colored == "\x1b[32m#: color 0\n\x1b[0m\x1b[32m#: color 1\n\x1b[0m"
                       "\x1b[32m#: color 2\n\x1b[0m\x1b[32m#: color 3\n\x1b[0m");
    REQUIRE(plain_a.find('\x1b') == std::string::npos);
    REQUIRE(plain_b.find('\x1b') == std::string::npos);
    // 共享文本本身不含 ANSI；最后一条三个 Sink 收到同一个 RenderedLine 缓冲区。
    REQUIRE(std::string_view {plain_a}.find('\x1b') == std::string::npos);
}

// 虚拟 Sink requirements() 只在配置阶段调用一次；DispatchPlan/OutputGroup 分组正确。
TEST_CASE("Step06C2 virtual sink requirements are queried once at config and grouped",
          "[logrecord_dispatch][step06c2]")
{
    ConfigurableRuntimeSink raw_config {SinkRequirements {
        .fields = field_bit(LogField::message) | field_bit(LogField::time) |
                  field_bit(LogField::thread_name),
        .mode = SinkMode::raw_record,
        .time_source = TimeSource::event_time,
        .needs_producer_event_time = true,
        .needs_producer_thread = true,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    }};
    // 同字段/时间/多行/级别但 adds_color 不同：应进入同一默认文本组。
    ConfigurableRuntimeSink line_plain {SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = true,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    }};
    ConfigurableRuntimeSink line_color {SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = true,
        .adds_color = true,
        .min_level = LogLevel::trace,
        .known = true,
    }};
    // 不同多行策略：单独成组。
    ConfigurableRuntimeSink line_rotating {SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::sink_local_time,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    }};
    // 不同字段需求与级别：再单独成组。
    ConfigurableRuntimeSink line_warn {SinkRequirements {
        .fields = field_bit(LogField::message),
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = true,
        .adds_color = false,
        .min_level = LogLevel::warn,
        .known = true,
    }};

    std::vector<RuntimeSink*> sinks {&raw_config,
                                     &line_plain,
                                     &line_color,
                                     &line_rotating,
                                     &line_warn};
    const DispatchPlan plan = make_dispatch_plan<MinimalPattern>(sinks);

    // 配置阶段每个 Sink 的 requirements() 恰好调用一次。
    REQUIRE(raw_config.requirements_calls == 1);
    REQUIRE(line_plain.requirements_calls == 1);
    REQUIRE(line_color.requirements_calls == 1);
    REQUIRE(line_rotating.requirements_calls == 1);
    REQUIRE(line_warn.requirements_calls == 1);

    REQUIRE(plan.requirements.needs_raw_record);
    REQUIRE(plan.requirements.needs_rendered_text);
    REQUIRE(plan.requirements.needs_event_time);
    REQUIRE(plan.requirements.needs_producer_event_time);
    REQUIRE(plan.requirements.needs_producer_thread);
    REQUIRE(plan.requirements.needs_sink_local_time);
    REQUIRE(plan.requirements.min_level == LogLevel::trace);
    REQUIRE(plan.needs_event_metadata);
    REQUIRE(plan.needs_producer_thread);
    REQUIRE(plan.needs_raw_record);
    REQUIRE(plan.needs_rendered_line);
    REQUIRE(plan.raw_sinks.size() == 1);
    REQUIRE(plan.all_sinks.size() == 5);
    REQUIRE(plan.groups.size() == 3);
    REQUIRE(plan.groups[0].sinks.size() == 2);
    REQUIRE(plan.groups[0].adds_color);
    REQUIRE(plan.groups[1].sinks.size() == 1);
    REQUIRE(!plan.groups[1].needs_multiline_metadata);
    REQUIRE(plan.groups[2].sinks.size() == 1);
    REQUIRE(plan.groups[2].min_level == LogLevel::warn);

    LogRecordView record {};
    record.level = LogLevel::info;
    record.message = "dispatch";
    const char bytes[] = "INFO: dispatch\n";
    RenderedLine line {};
    line.data = bytes;
    line.size = sizeof(bytes) - 1;
    line.header_len = 6;
    line.level = LogLevel::info;

    g_alloc_count.store(0, std::memory_order_relaxed);
    if (kAllocCountingSupported) { g_track_allocations = true; }
    constexpr int N = 10;
    for (int i = 0; i < N; ++i) { dispatch_runtime_plan(plan, record, line, default_error_handler); }
    if (kAllocCountingSupported) { g_track_allocations = false; }
    if (kAllocCountingSupported)
    {
        REQUIRE(g_alloc_count.load(std::memory_order_relaxed) == 0);
    }

    // 热路径不重新调用 requirements()。
    REQUIRE(raw_config.requirements_calls == 1);
    REQUIRE(line_plain.requirements_calls == 1);
    REQUIRE(line_color.requirements_calls == 1);
    REQUIRE(raw_config.record_calls == N);
    REQUIRE(line_plain.line_calls == N);
    REQUIRE(line_color.line_calls == N);
    REQUIRE(line_rotating.line_calls == N);
    REQUIRE(line_warn.line_calls == 0); // info 低于 warn 阈值

    flush_runtime_plan(plan, default_error_handler);
    REQUIRE(raw_config.flush_calls == 1);
    REQUIRE(line_plain.flush_calls == 1);

    // 无效记录（格式化异常）不得进入 raw-record Sink。
    LogRecordView invalid = record;
    invalid.valid = false;
    dispatch_runtime_plan(plan, invalid, line, default_error_handler);
    REQUIRE(raw_config.record_calls == N);
}

// 旧 Sink 通过 RuntimeSinkAdapter 保守适配；legacy JsonEventSink 走 raw-record 新接口。
TEST_CASE("Step06C2 legacy adapters preserve old sinks and adapt JsonEventSink",
          "[logrecord_dispatch][step06c2]")
{
    // 未知旧 Sink：保守字段/逻辑事件时间，但不增加生产者帧元数据需求。
    std::string unknown_out;
    UnknownRuntimeLegacySink unknown_sink {unknown_out};
    RuntimeSinkAdapter<UnknownRuntimeLegacySink> unknown_adapter {unknown_sink};
    const auto unknown_req = unknown_adapter.requirements();
    REQUIRE(!unknown_req.known);
    REQUIRE(unknown_req.fields == all_fields_mask);
    REQUIRE(unknown_req.mode == SinkMode::rendered_text);
    REQUIRE(unknown_req.time_source == TimeSource::event_time);
    REQUIRE(!unknown_req.needs_producer_event_time);
    REQUIRE(!unknown_req.needs_producer_thread);
    REQUIRE(unknown_req.adds_color);

    std::vector<RuntimeSink*> unknown_list {&unknown_adapter};
    const DispatchPlan unknown_plan = make_dispatch_plan<MinimalPattern>(unknown_list);
    REQUIRE(unknown_plan.requirements.has_unknown_sink);
    REQUIRE(!unknown_plan.requirements.all_fields_known);
    REQUIRE(!unknown_plan.needs_event_metadata);
    REQUIRE(unknown_plan.needs_rendered_line);

    FormattedMsg legacy_msg {};
    legacy_msg.level = LogLevel::warn;
    legacy_msg.header_len = 6;
    legacy_msg.total_len = static_cast<int>(std::strlen("WARN: old-unknown\n"));
    std::memcpy(legacy_msg.buf, "WARN: old-unknown\n", static_cast<std::size_t>(legacy_msg.total_len));
    const RenderedLine legacy_line = make_rendered_line(legacy_msg);
    LogRecordView dummy_record {};
    dispatch_runtime_plan(unknown_plan, dummy_record, legacy_line, default_error_handler);
    REQUIRE(unknown_out == "WARN: old-unknown\n");

    // legacy JsonSink 仍是旧 FormattedMsg 适配器；JsonEventSink 适配为 raw-record。
    const std::string legacy_path = temp_path("runtime_json_legacy");
    const std::string event_path = temp_path("runtime_json_event");
    std::remove(legacy_path.c_str());
    std::remove(event_path.c_str());
    {
        JsonSink legacy_sink {legacy_path.c_str(), JsonSink::Mode::Trunc};
        RuntimeSinkAdapter<JsonSink> legacy_adapter {legacy_sink};
        REQUIRE(legacy_adapter.requirements().mode == SinkMode::rendered_text);
        REQUIRE(legacy_adapter.requirements().time_source == TimeSource::sink_local_time);
        REQUIRE(!legacy_adapter.requirements().needs_producer_event_time);

        JsonEventSink event_sink {event_path.c_str(), JsonEventSink::Mode::Trunc};
        RuntimeSinkAdapter<JsonEventSink> event_adapter {event_sink};
        REQUIRE(event_adapter.requirements().mode == SinkMode::raw_record);
        REQUIRE(event_adapter.requirements().needs_producer_event_time);
        REQUIRE(event_adapter.requirements().needs_producer_thread);

        std::vector<RuntimeSink*> json_sinks {&legacy_adapter, &event_adapter};
        const DispatchPlan json_plan = make_dispatch_plan<MinimalPattern>(json_sinks);
        REQUIRE(json_plan.needs_raw_record);
        REQUIRE(json_plan.needs_rendered_line);
        REQUIRE(json_plan.needs_event_metadata);

        LogRecordView event_record {};
        event_record.level = LogLevel::info;
        event_record.message = "runtime \"raw\"";
        const auto event_time = std::chrono::system_clock::time_point {
            std::chrono::milliseconds {1234567}};
        event_record.event_time = &event_time;
        event_record.producer_thread_name = "runtime-producer";
        event_record.valid = true;
        dispatch_runtime_plan(json_plan, event_record, legacy_line, default_error_handler);
    }

    const auto legacy_lines = read_lines(legacy_path);
    const auto event_lines = read_lines(event_path);
    REQUIRE(legacy_lines.size() == 1);
    REQUIRE(event_lines.size() == 1);
    REQUIRE(json_field_raw(legacy_lines[0], "msg") == "old-unknown");
    REQUIRE(json_field_raw(event_lines[0], "msg") == "runtime \\\"raw\\\"");
    REQUIRE(json_field_raw(event_lines[0], "thread") == "runtime-producer");
    REQUIRE(json_field_raw(event_lines[0], "time").size() == 23);
    REQUIRE(event_lines[0].starts_with("{\"time\":\""));
    REQUIRE(event_lines[0].find("\"level\":\"INFO\"") != std::string::npos);
    std::remove(legacy_path.c_str());
    std::remove(event_path.c_str());
}

// JsonEventSink 真实 raw-record 分发与 legacy 文本 Sink 同记录共享一次解码/渲染。
TEST_CASE("Step06C2 JsonEventSink raw dispatch coexists with legacy text sink",
          "[logrecord_dispatch][step06c2]")
{
    ink_log::set_thread_name("json-raw-producer");
    const std::string path = temp_path("json_raw_coexist");
    std::remove(path.c_str());
    std::string rendered;
    auto logger = async_logger<"json_coexist">() | ManualPump{} | MinimalPattern {} |
                  JsonEventSink {path.c_str(), JsonEventSink::Mode::Trunc} |
                  StringSink {rendered};

    constexpr int N = 12;
    g_formatter_calls.store(0, std::memory_order_relaxed);
    for (int i = 0; i < N; ++i) { LOG_INFO(logger, "event {}", CountingArg {i}); }
    logger.flush();

    REQUIRE(g_formatter_calls.load(std::memory_order_relaxed) == N);
    const auto lines = read_lines(path);
    REQUIRE(lines.size() == static_cast<std::size_t>(N));
    for (int i = 0; i < N; ++i)
    {
        REQUIRE(json_field_raw(lines[static_cast<std::size_t>(i)], "msg") ==
                std::format("event {}", i));
        REQUIRE(json_field_raw(lines[static_cast<std::size_t>(i)], "thread") ==
                "json-raw-producer");
        REQUIRE(json_field_raw(lines[static_cast<std::size_t>(i)], "level") == "INFO");
    }
    std::string expected_rendered;
    for (int i = 0; i < N; ++i) { expected_rendered += std::format("INFO: event {}\n", i); }
    REQUIRE(rendered == expected_rendered);
    std::remove(path.c_str());
}

// 单 Sink 抛异常不会阻止同一记录的其他 Sink 和后续记录继续工作。
TEST_CASE("Step06C2 sink exception does not emit half record and recovers",
          "[logrecord_dispatch][step06c2]")
{
    RawCapture capture;
    std::string rendered;
    std::string errors;
    auto logger = async_logger<"exc_dispatch">() | ManualPump{} | MinimalPattern {} |
                  CapturingRawSink {capture} | CapturingLineSink<false> {&rendered};
    logger.set_error_handler([&](std::string_view text) { errors.append(text); });

    capture.throw_next = true;
    LOG_INFO(logger, "boom {}", 1);
    logger.flush();
    REQUIRE(capture.writes == 0);
    REQUIRE(capture.message.empty());
    REQUIRE(rendered == "INFO: boom 1\n");
    REQUIRE(errors.find("raw sink boom") != std::string::npos);

    LOG_INFO(logger, "boom {}", 2);
    logger.flush();
    REQUIRE(capture.writes == 1);
    REQUIRE(capture.message == "boom 2");
    REQUIRE(rendered == "INFO: boom 1\nINFO: boom 2\n");
}

// 生产者线程退出、ManualPump 延迟消费、析构排空后 LogRecordView 捕获内容仍有效。
TEST_CASE("Step06C2 LogRecordView lifecycle survives producer exit and ManualPump",
          "[logrecord_dispatch][step06c2]")
{
    RawCapture capture;
    {
        auto logger = async_logger<"lifecycle_view">() | ManualPump{} | MinimalPattern {} |
                      CapturingRawSink {capture};
        constexpr int N = 20;
        std::thread producer(
            [&]
            {
                ink_log::set_thread_name("gone-producer");
                for (int i = 0; i < N; ++i) { LOG_INFO(logger, "life {}", i); }
            });
        producer.join();
        logger.flush();
        REQUIRE(capture.writes == static_cast<std::size_t>(N));
        REQUIRE(capture.message == "life 19");
        REQUIRE(capture.thread_name == "gone-producer");
        REQUIRE(capture.thread_id != 0);
        REQUIRE(capture.had_event_time);
        REQUIRE(capture.logger == "lifecycle_view");
        REQUIRE(capture.level == LogLevel::info);
        REQUIRE(capture.source_text.find("35_logrecord_dispatch_test.cpp") != std::string::npos);
    }

    // 析构时仍有未消费消息：由 ManualPump 的排空路径交付，视图生命周期仍只在调用内。
    RawCapture pending;
    {
        auto logger = async_logger<"dtor_view">() | ManualPump{} | MinimalPattern {} |
                      CapturingRawSink {pending};
        for (int i = 0; i < 7; ++i) { LOG_INFO(logger, "pending {}", i); }
    }
    REQUIRE(pending.writes == 7);
    REQUIRE(pending.message == "pending 6");
    REQUIRE(pending.had_event_time);
}

// 生产热路径分发（无字符串捕获 Sink）不进行堆分配。
TEST_CASE("Step06C2 production dispatch hot path performs no heap allocation",
          "[logrecord_dispatch][step06c2]")
{
    NoAllocCounters counters;
    auto logger = async_logger<"alloc_dispatch">() | ManualPump{} | MinimalPattern {} |
                  NoAllocRawSink {counters} | NoAllocLineSink {counters};

    LOG_INFO(logger, "warm {}", 1);
    logger.flush();
    REQUIRE(counters.raw_writes == 1);
    REQUIRE(counters.line_writes == 1);

    if (!kAllocCountingSupported) { SKIP("allocation counting is incompatible with ASAN/TSAN"); }

    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocations = true;
    constexpr int N = 50;
    for (int i = 0; i < N; ++i) { LOG_INFO(logger, "alloc {}", i); }
    logger.flush();
    g_track_allocations = false;
    REQUIRE(g_alloc_count.load(std::memory_order_relaxed) == 0);
    REQUIRE(counters.raw_writes == static_cast<std::size_t>(N + 1));
    REQUIRE(counters.line_writes == static_cast<std::size_t>(N + 1));
    static_assert(std::is_trivially_copyable_v<RecordRequirements>);
}

} // namespace
