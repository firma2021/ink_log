#include "../log.hpp"
#include "test_sinks.hpp"
#include "test_temp_path.hpp"

#include <algorithm>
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
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{

std::atomic<int> g_producer_clock_calls {0};

void count_producer_clock() noexcept
{
    g_producer_clock_calls.fetch_add(1, std::memory_order_relaxed);
}

struct ProducerClockHook
{
    ProducerClockHook()
    {
        g_producer_clock_calls.store(0, std::memory_order_relaxed);
        ink_log_test_hook::on_producer_event_time_collect.store(&count_producer_clock,
                                                                std::memory_order_release);
    }

    ~ProducerClockHook()
    {
        ink_log_test_hook::on_producer_event_time_collect.store(nullptr,
                                                                std::memory_order_release);
    }
};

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

void remove_files_with_prefix(const std::string& path)
{
    std::error_code ec;
    const auto dir = std::filesystem::path(path).parent_path();
    const auto stem = std::filesystem::path(path).stem().string();
    if (!std::filesystem::exists(dir, ec)) { return; }
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
    {
        if (entry.path().filename().string().starts_with(stem)) { std::filesystem::remove(entry.path(), ec); }
    }
    std::filesystem::remove(path, ec);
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

std::string normalize_json_fields(std::string line)
{
    for (const char* key : {"\"time\":\"", "\"thread\":\""})
    {
        const std::string needle = key;
        const auto start = line.find(needle);
        if (start == std::string::npos) { continue; }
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
        line.replace(start + needle.size(), pos - (start + needle.size()), "<NORM>");
    }
    return line;
}

std::string escape_json_inner(std::string_view text)
{
    std::string out;
    for (const char c : text)
    {
        switch (c)
        {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20)
                {
                    constexpr char hex[] = "0123456789abcdef";
                    out += "\\u00";
                    out.push_back(hex[(static_cast<unsigned char>(c) >> 4) & 0xF]);
                    out.push_back(hex[static_cast<unsigned char>(c) & 0xF]);
                }
                else { out.push_back(c); }
                break;
        }
    }
    return out;
}

std::string format_time(std::chrono::system_clock::time_point tp)
{
    char buf[24];
    auto* end = TimeFormatter::format_to(buf, tp);
    return std::string {buf, static_cast<std::size_t>(end - buf)};
}

struct MetadataCapture
{
    bool has_event_time = false;
    std::chrono::system_clock::time_point event_time {};
    std::uint64_t producer_thread_id = 0;
    std::string producer_thread_name;
    LogLevel level = LogLevel::trace;
    std::string message;
};

struct MetadataCaptureState
{
    std::mutex mutex;
    std::vector<MetadataCapture> records;

    void add(const RecordMetadataView& meta, const FormattedMsg& msg)
    {
        MetadataCapture rec;
        rec.has_event_time = meta.has_event_time;
        rec.event_time = meta.event_time;
        rec.producer_thread_id = meta.producer_thread_id;
        rec.producer_thread_name.assign(meta.producer_thread_name);
        rec.level = msg.level;
        rec.message.assign(msg.view());
        const std::lock_guard lk {mutex};
        records.push_back(std::move(rec));
    }
};

class MetadataCaptureSink
{
public:
    explicit MetadataCaptureSink(MetadataCaptureState& state) : state_(&state) {}

    void write(const RecordMetadataView& meta, const FormattedMsg& msg, ErrorHandler const&)
    {
        state_->add(meta, msg);
    }

    // 保持现有 Sink concept 兼容（该测试路径只走 metadata 重载）。
    void write(const FormattedMsg&, ErrorHandler const&) {}

    void flush(ErrorHandler const&) {}

private:
    MetadataCaptureState* state_;
};

std::atomic<int> g_throw_calls {0};
std::atomic<bool> g_throw_enabled {false};

struct ThrowOnceValue
{};


} // namespace

template <>
struct SinkRequirementsTrait<MetadataCaptureSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = field_bit(LogField::time) | field_bit(LogField::message) |
                  field_bit(LogField::thread_name) | field_bit(LogField::thread_id),
        .mode = SinkMode::rendered_text,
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
struct std::formatter<ThrowOnceValue, char> : std::formatter<std::string_view, char>
{
    template <typename FormatContext>
    auto format(const ThrowOnceValue&, FormatContext& ctx) const
    {
        g_throw_calls.fetch_add(1, std::memory_order_relaxed);
        if (g_throw_enabled.load(std::memory_order_relaxed))
        {
            throw std::runtime_error {"json metadata boom"};
        }
        return std::formatter<std::string_view, char>::format(
            std::string_view {"throw-recovered"}, ctx);
    }
};

namespace
{

// 编译期：元数据布局/需求映射/模式区分。
static_assert(SinkProducerMetadataTrait<JsonSink>::needs_event_time == false);
static_assert(SinkProducerMetadataTrait<JsonSink>::needs_producer_thread == false);
static_assert(SinkProducerMetadataTrait<JsonEventSink>::needs_event_time);
static_assert(SinkProducerMetadataTrait<JsonEventSink>::needs_producer_thread);
static_assert(!SinkListProducerMetadataTrait<SinkList<ConsoleSink, FileSink, JsonSink>>::needs_any_metadata);
static_assert(SinkListProducerMetadataTrait<SinkList<ConsoleSink, JsonEventSink>>::needs_any_metadata);
static_assert(SinkProducerMetadataTrait<RotatingFileSink>::needs_event_time == false);
static_assert(SinkProducerMetadataTrait<RotatingFileSink>::needs_producer_thread == false);
static_assert(SinkRequirementsTrait<JsonEventSink>::value.time_source == TimeSource::event_time);
static_assert(SinkRequirementsTrait<JsonEventSink>::value.needs_producer_event_time);
static_assert(SinkRequirementsTrait<JsonEventSink>::value.needs_producer_thread);
static_assert(SinkRequirementsTrait<JsonSink>::value.time_source == TimeSource::sink_local_time);
static_assert(!SinkRequirementsTrait<JsonSink>::value.needs_producer_event_time);
static_assert(!SinkRequirementsTrait<JsonSink>::value.needs_producer_thread);
static_assert(JsonSink::metadata_mode == JsonMetadataMode::legacy_consumer_metadata);
static_assert(JsonEventSink::metadata_mode == JsonMetadataMode::event_metadata);
static_assert(RawRecordSink<JsonEventSink>);
static_assert(!RawRecordSink<JsonSink>);
static_assert(!RecordMetadataSink<JsonEventSink>);
static_assert(!RecordMetadataSink<JsonSink>);
static_assert(!RecordMetadataSink<FileSink>);
static_assert(!tuple_has_record_metadata_sink_v<SinkTuple_t<SinkList<JsonSink, FileSink>>>);
static_assert(!tuple_has_record_metadata_sink_v<SinkTuple_t<SinkList<JsonEventSink, FileSink>>>);
static_assert(sink_list_uses_raw_record_v<SinkList<JsonEventSink, FileSink>>);
static_assert(!sink_list_uses_raw_record_v<SinkList<JsonSink, FileSink>>);
static_assert(FrameMetadataLayout<false, false>::size == 0);
static_assert(FrameMetadataLayout<true, false>::size == sizeof(std::chrono::system_clock::time_point));
static_assert(FrameMetadataLayout<false, true>::size == 8 + 32);
static_assert(FrameMetadataLayout<true, true>::size == 48);
static_assert(FrameMetadataLayout<true, true>::producer_thread_id_offset == 8);
static_assert(FrameMetadataLayout<true, true>::producer_thread_name_offset == 16);

template <typename Sinks, typename SinkArg>
std::size_t measure_frame_size(SinkArg&& sink_arg)
{
    using Core = AsyncLoggerCore<Sinks>;
    using Logger = AsyncLogger<MinimalPattern, Sinks, "frame_probe", 256 * 1024, QueueFullPolicy::Block>;
    using Backend = ink_log::SharedBackend<Sinks>;

    typename Core::BackendConfig cfg {.manual_pump = true};
    Backend backend(cfg, std::forward<SinkArg>(sink_arg));
    Logger logger {backend.core()};

    LOG_INFO(logger, "value {}", 1);
    auto* ctx = backend.core()->get_local_context(256 * 1024);
    const auto p1 = ctx->ring_buf.write_position_snapshot();
    LOG_INFO(logger, "value {}", 2);
    const auto p2 = ctx->ring_buf.write_position_snapshot();
    backend.core()->flush_async();
    return p2 - p1;
}


} // namespace

TEST_CASE("Step06C1 producer metadata layout and opt-in are compile-time constrained",
          "[producer_metadata][step06c1]")
{
    // 帧大小运行时验证：无元数据（Null/String）与 legacy JsonSink 一致；
    // 显式 JsonEventSink 多 48B（event_time 8B + thread_id 8B + thread_name 32B）。
    const auto base_null = measure_frame_size<SinkList<NullSink>>(NullSink {});
    const auto base_string = measure_frame_size<SinkList<StringSink>>(StringSink {});
    REQUIRE(base_null == base_string);

    const std::string legacy_path = temp_path("frame_legacy");
    const std::string event_path = temp_path("frame_event");
    remove_files_with_prefix(legacy_path);
    remove_files_with_prefix(event_path);

    {
        using Core = AsyncLoggerCore<SinkList<JsonSink>>;
        using Logger = AsyncLogger<MinimalPattern, SinkList<JsonSink>, "frame_probe", 256 * 1024,
                                   QueueFullPolicy::Block>;
        using Backend = ink_log::SharedBackend<SinkList<JsonSink>>;
        typename Core::BackendConfig cfg {.manual_pump = true};
        Backend backend(cfg, JsonSink {legacy_path.c_str(), JsonSink::Mode::Trunc});
        Logger logger {backend.core()};
        LOG_INFO(logger, "value {}", 1);
        auto* ctx = backend.core()->get_local_context(256 * 1024);
        const auto p1 = ctx->ring_buf.write_position_snapshot();
        LOG_INFO(logger, "value {}", 2);
        const auto p2 = ctx->ring_buf.write_position_snapshot();
        backend.core()->flush_async();
        REQUIRE(p2 - p1 == base_null);
    }
    {
        using Core = AsyncLoggerCore<SinkList<JsonEventSink>>;
        using Logger = AsyncLogger<MinimalPattern, SinkList<JsonEventSink>, "frame_probe",
                                   256 * 1024, QueueFullPolicy::Block>;
        using Backend = ink_log::SharedBackend<SinkList<JsonEventSink>>;
        typename Core::BackendConfig cfg {.manual_pump = true};
        Backend backend(cfg, JsonEventSink {event_path.c_str(), JsonEventSink::Mode::Trunc});
        Logger logger {backend.core()};
        LOG_INFO(logger, "value {}", 1);
        auto* ctx = backend.core()->get_local_context(256 * 1024);
        const auto p1 = ctx->ring_buf.write_position_snapshot();
        LOG_INFO(logger, "value {}", 2);
        const auto p2 = ctx->ring_buf.write_position_snapshot();
        backend.core()->flush_async();
        REQUIRE(p2 - p1 == base_null + 48);
        static_assert(decltype(logger)::kWithEventTime);
        static_assert(decltype(logger)::kWithProducerThread);
    }
    remove_files_with_prefix(legacy_path);
    remove_files_with_prefix(event_path);
}

TEST_CASE("Step06C1 producer clock hook shows metadata only for opted-in sinks",
          "[producer_metadata][step06c1]")
{
    ProducerClockHook hook;
    {
        std::string buf;
        auto logger = async_logger<"meta_no_clock">() | ManualPump{} | MinimalPattern {} |
                      StringSink {buf};
        for (int i = 0; i < 5; ++i) { LOG_INFO(logger, "v {}", i); }
        logger.flush();
        REQUIRE(g_producer_clock_calls.load(std::memory_order_relaxed) == 0);
    }

    // legacy JsonSink：默认保持旧消费者元数据，不启用生产者事件时间采集。
    {
        const std::string path = temp_path("clock_legacy");
        remove_files_with_prefix(path);
        auto logger = async_logger<"meta_legacy_clock">() | ManualPump{} | MinimalPattern {} |
                      JsonSink {path.c_str(), JsonSink::Mode::Trunc};
        for (int i = 0; i < 5; ++i) { LOG_INFO(logger, "v {}", i); }
        logger.flush();
        REQUIRE(g_producer_clock_calls.load(std::memory_order_relaxed) == 0);
        remove_files_with_prefix(path);
    }

    // 显式 JsonEventSink：每条提交消息采集一次事件时间（不是仅后端批次）。
    g_producer_clock_calls.store(0, std::memory_order_relaxed);
    {
        const std::string path = temp_path("clock_event");
        remove_files_with_prefix(path);
        auto logger = async_logger<"meta_event_clock">() | ManualPump{} | MinimalPattern {} |
                      JsonEventSink {path.c_str(), JsonEventSink::Mode::Trunc};
        for (int i = 0; i < 5; ++i) { LOG_INFO(logger, "v {}", i); }
        REQUIRE(g_producer_clock_calls.load(std::memory_order_relaxed) == 5);
        logger.flush();
        REQUIRE(g_producer_clock_calls.load(std::memory_order_relaxed) == 5);
        REQUIRE(read_lines(path).size() == 5);
        remove_files_with_prefix(path);
    }

    // RotatingFileSink 保持 sink_local_time，不启用生产者元数据。
    g_producer_clock_calls.store(0, std::memory_order_relaxed);
    {
        const std::string path = temp_path("clock_rot");
        remove_files_with_prefix(path);
        RotatingFileSink::Config cfg;
        cfg.max_file_size = 1024 * 1024;
        auto logger = async_logger<"meta_rot_clock">() | ManualPump{} | MinimalPattern {} |
                      RotatingFileSink {path.c_str(), cfg};
        for (int i = 0; i < 5; ++i) { LOG_INFO(logger, "v {}", i); }
        logger.flush();
        REQUIRE(g_producer_clock_calls.load(std::memory_order_relaxed) == 0);
        remove_files_with_prefix(path);
    }
}

TEST_CASE("Step06C1 JsonSink legacy and event modes are byte-compatible apart from time/thread",
          "[producer_metadata][step06c1]")
{
    ink_log::set_thread_name("producer-diff");
    const std::string legacy_path = temp_path("json_sync_legacy");
    const std::string event_path = temp_path("json_sync_event");
    remove_files_with_prefix(legacy_path);
    remove_files_with_prefix(event_path);

    std::string payload = "quote \" backslash \\ tab \t ctrl \x01 newline \n second line";
    {
        auto legacy = sync_logger<ThreadSafe::False, "json_legacy_sync">() | MinimalPattern {} |
                      JsonSink {legacy_path.c_str(), JsonSink::Mode::Trunc};
        LOG_INFO(legacy, "{}", std::string_view {payload});
        auto event = sync_logger<ThreadSafe::False, "json_event_sync">() | MinimalPattern {} |
                     JsonEventSink {event_path.c_str(), JsonEventSink::Mode::Trunc};
        LOG_INFO(event, "{}", std::string_view {payload});
    }

    const auto legacy_lines = read_lines(legacy_path);
    const auto event_lines = read_lines(event_path);
    REQUIRE(legacy_lines.size() == 1);
    REQUIRE(event_lines.size() == 1);
    REQUIRE(normalize_json_fields(legacy_lines[0]) == normalize_json_fields(event_lines[0]));

    // 消息字段/转义字节完全一致，且包含引号、反斜杠、制表、控制字符、换行的 JSON 转义。
    REQUIRE(json_field_raw(legacy_lines[0], "msg") == json_field_raw(event_lines[0], "msg"));
    REQUIRE(json_field_raw(legacy_lines[0], "msg").find("\\\"") != std::string::npos);
    REQUIRE(json_field_raw(legacy_lines[0], "msg").find("\\\\") != std::string::npos);
    REQUIRE(json_field_raw(legacy_lines[0], "msg").find("\\t") != std::string::npos);
    REQUIRE(json_field_raw(legacy_lines[0], "msg").find("\\u0001") != std::string::npos);
    REQUIRE(json_field_raw(legacy_lines[0], "msg").find("\\n") != std::string::npos);
    REQUIRE(json_field_raw(legacy_lines[0], "thread") == "producer-diff");
    REQUIRE(json_field_raw(event_lines[0], "thread") == "producer-diff");
    REQUIRE(json_field_raw(legacy_lines[0], "msg") == escape_json_inner(payload));
    const auto legacy_time = json_field_raw(legacy_lines[0], "time");
    const auto event_time = json_field_raw(event_lines[0], "time");
    REQUIRE(legacy_lines[0] == "{\"time\":\"" + legacy_time +
                                    "\",\"level\":\"INFO\",\"thread\":\"producer-diff\",\"msg\":\"" +
                                    escape_json_inner(payload) + "\"}");
    REQUIRE(event_lines[0] == "{\"time\":\"" + event_time +
                                   "\",\"level\":\"INFO\",\"thread\":\"producer-diff\",\"msg\":\"" +
                                   escape_json_inner(payload) + "\"}");

    remove_files_with_prefix(legacy_path);
    remove_files_with_prefix(event_path);
}

TEST_CASE("Step06C1 async JsonSink event mode uses producer thread and submission time",
          "[producer_metadata][step06c1]")
{
    ink_log::set_thread_name("producer-async");
    const std::string legacy_path = temp_path("json_async_legacy");
    const std::string event_path = temp_path("json_async_event");
    remove_files_with_prefix(legacy_path);
    remove_files_with_prefix(event_path);

    constexpr int N = 100;
    std::string submit_before;
    std::string submit_after;
    {
        auto legacy = async_logger<"json_legacy_bg">() | MinimalPattern {} |
                      JsonSink {legacy_path.c_str(), JsonSink::Mode::Trunc};
        auto event = async_logger<"json_event_bg">() | MinimalPattern {} |
                     JsonEventSink {event_path.c_str(), JsonEventSink::Mode::Trunc};
        submit_before = format_time(std::chrono::system_clock::now());
        for (int i = 0; i < N; ++i)
        {
            LOG_INFO(legacy, "msg {}", i);
            LOG_INFO(event, "msg {}", i);
        }
        submit_after = format_time(std::chrono::system_clock::now());
        legacy.flush();
        event.flush();
    }

    const auto legacy_lines = read_lines(legacy_path);
    const auto event_lines = read_lines(event_path);
    REQUIRE(legacy_lines.size() == N);
    REQUIRE(event_lines.size() == N);
    for (int i = 0; i < N; ++i)
    {
        REQUIRE(json_field_raw(legacy_lines[static_cast<std::size_t>(i)], "thread") == "");
        REQUIRE(json_field_raw(event_lines[static_cast<std::size_t>(i)], "thread") ==
                "producer-async");
        REQUIRE(normalize_json_fields(legacy_lines[static_cast<std::size_t>(i)]) ==
                normalize_json_fields(event_lines[static_cast<std::size_t>(i)]));
        // 事件时间必须落在生产者提交窗口内，而不是写出线程消费者时刻。
        // （legacy 与 event 各有独立后端线程，legacy 写出时刻可早于后续 event 提交，
        //  因此不同队列间的 legacy_time/event_time 不能作为全序假设。）
        const auto event_time = json_field_raw(event_lines[static_cast<std::size_t>(i)], "time");
        const auto legacy_time = json_field_raw(legacy_lines[static_cast<std::size_t>(i)], "time");
        REQUIRE(event_time.size() == 23);
        REQUIRE(legacy_time.size() == 23);
        REQUIRE(event_time >= submit_before);
        REQUIRE(event_time <= submit_after);
    }
    remove_files_with_prefix(legacy_path);
    remove_files_with_prefix(event_path);
}

TEST_CASE("Step06C1 ManualPump event time is captured at post not at poll",
          "[producer_metadata][step06c1]")
{
    ink_log::set_thread_name("producer-manual");
    const std::string legacy_path = temp_path("json_manual_legacy");
    const std::string event_path = temp_path("json_manual_event");
    remove_files_with_prefix(legacy_path);
    remove_files_with_prefix(event_path);

    auto legacy = async_logger<"json_manual_legacy">() | ManualPump{} | MinimalPattern {} |
                  JsonSink {legacy_path.c_str(), JsonSink::Mode::Trunc};
    auto event = async_logger<"json_manual_event">() | ManualPump{} | MinimalPattern {} |
                 JsonEventSink {event_path.c_str(), JsonEventSink::Mode::Trunc};

    const auto post_before = format_time(std::chrono::system_clock::now());
    LOG_INFO(legacy, "manual-same");
    LOG_INFO(event, "manual-same");
    const auto post_after = format_time(std::chrono::system_clock::now());
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    const auto poll_before = format_time(std::chrono::system_clock::now());
    legacy.flush();
    event.flush();
    const auto poll_after = format_time(std::chrono::system_clock::now());

    const auto legacy_line = read_lines(legacy_path).at(0);
    const auto event_line = read_lines(event_path).at(0);
    const auto legacy_time = json_field_raw(legacy_line, "time");
    const auto event_time = json_field_raw(event_line, "time");
    REQUIRE(event_time >= post_before);
    REQUIRE(event_time <= post_after);
    REQUIRE(legacy_time >= poll_before);
    REQUIRE(legacy_time <= poll_after);
    REQUIRE(event_time < legacy_time);
    REQUIRE(json_field_raw(event_line, "thread") == "producer-manual");
    REQUIRE(normalize_json_fields(legacy_line) == normalize_json_fields(event_line));

    remove_files_with_prefix(legacy_path);
    remove_files_with_prefix(event_path);
}

TEST_CASE("Step06C1 JsonSink handles no-Message Pattern, long truncation and escaping in both modes",
          "[producer_metadata][step06c1]")
{
    ink_log::set_thread_name("producer-shapes");
    // Pattern 不含 Message。
    {
        using NoMessagePattern = Pattern<LogLevelField>;
        const std::string legacy_path = temp_path("json_nomsg_legacy");
        const std::string event_path = temp_path("json_nomsg_event");
        remove_files_with_prefix(legacy_path);
        remove_files_with_prefix(event_path);
        auto legacy = async_logger<"json_nomsg_legacy">() | ManualPump{} | NoMessagePattern {} |
                      JsonSink {legacy_path.c_str(), JsonSink::Mode::Trunc};
        auto event = async_logger<"json_nomsg_event">() | ManualPump{} | NoMessagePattern {} |
                     JsonEventSink {event_path.c_str(), JsonEventSink::Mode::Trunc};
        LOG_INFO(legacy, "ignored {}", 42);
        LOG_INFO(event, "ignored {}", 42);
        legacy.flush();
        event.flush();
        const auto legacy_line = read_lines(legacy_path).at(0);
        const auto event_line = read_lines(event_path).at(0);
        REQUIRE(json_field_raw(legacy_line, "level") == "INFO");
        REQUIRE(json_field_raw(legacy_line, "msg") == "INFO");
        REQUIRE(json_field_raw(event_line, "msg") == "INFO");
        REQUIRE(normalize_json_fields(legacy_line) == normalize_json_fields(event_line));
        remove_files_with_prefix(legacy_path);
        remove_files_with_prefix(event_path);
    }

    // 长消息截断。
    {
        const std::string legacy_path = temp_path("json_long_legacy");
        const std::string event_path = temp_path("json_long_event");
        remove_files_with_prefix(legacy_path);
        remove_files_with_prefix(event_path);
        const std::string long_msg(2048, 'L');
        auto legacy = async_logger<"json_long_legacy">() | ManualPump{} | MinimalPattern {} |
                      JsonSink {legacy_path.c_str(), JsonSink::Mode::Trunc};
        auto event = async_logger<"json_long_event">() | ManualPump{} | MinimalPattern {} |
                     JsonEventSink {event_path.c_str(), JsonEventSink::Mode::Trunc};
        LOG_INFO(legacy, "{}", std::string_view {long_msg});
        LOG_INFO(event, "{}", std::string_view {long_msg});
        legacy.flush();
        event.flush();
        const auto legacy_line = read_lines(legacy_path).at(0);
        const auto event_line = read_lines(event_path).at(0);
        REQUIRE(legacy_line.find("...<truncated>") != std::string::npos);
        REQUIRE(event_line.find("...<truncated>") != std::string::npos);
        REQUIRE(json_field_raw(legacy_line, "msg") == json_field_raw(event_line, "msg"));
        REQUIRE(normalize_json_fields(legacy_line) == normalize_json_fields(event_line));
        remove_files_with_prefix(legacy_path);
        remove_files_with_prefix(event_path);
    }
}

TEST_CASE("Step06C1 JsonSink formatter exception leaves no partial JSON and recovers",
          "[producer_metadata][step06c1]")
{
    const std::string path = temp_path("json_error_recover");
    remove_files_with_prefix(path);
    ink_log::set_thread_name("producer-recover");
    g_throw_calls.store(0, std::memory_order_relaxed);
    g_throw_enabled.store(true, std::memory_order_relaxed);

    auto logger = async_logger<"json_err">() | ManualPump{} | MinimalPattern {} |
                  JsonEventSink {path.c_str(), JsonEventSink::Mode::Trunc};
    std::string errors;
    logger.set_error_handler([&](std::string_view msg) { errors.append(msg); });

    LOG_INFO(logger, "{}", ThrowOnceValue {});
    logger.flush();
    REQUIRE(g_throw_calls.load(std::memory_order_relaxed) == 1);
    REQUIRE(errors.find("json metadata boom") != std::string::npos);
    REQUIRE(read_lines(path).empty());

    g_throw_enabled.store(false, std::memory_order_relaxed);
    LOG_INFO(logger, "{}", ThrowOnceValue {});
    logger.flush();
    const auto lines = read_lines(path);
    REQUIRE(lines.size() == 1);
    REQUIRE(json_field_raw(lines[0], "msg") == "throw-recovered");
    REQUIRE(json_field_raw(lines[0], "thread") == "producer-recover");
    REQUIRE(json_field_raw(lines[0], "time").size() == 23);
    remove_files_with_prefix(path);

    // 后台异步路径：throw -> 无行 -> 恢复后一行有效 JSON。
    const std::string async_path = temp_path("json_error_async");
    remove_files_with_prefix(async_path);
    g_throw_calls.store(0, std::memory_order_relaxed);
    g_throw_enabled.store(true, std::memory_order_relaxed);
    {
        std::string async_errors;
        auto bg_logger = async_logger<"json_err_bg">() | MinimalPattern {} |
                         JsonEventSink {async_path.c_str(), JsonEventSink::Mode::Trunc};
        bg_logger.set_error_handler([&](std::string_view msg) { async_errors.append(msg); });
        LOG_INFO(bg_logger, "{}", ThrowOnceValue {});
        bg_logger.flush();
        REQUIRE(read_lines(async_path).empty());
        REQUIRE(async_errors.find("json metadata boom") != std::string::npos);
        g_throw_enabled.store(false, std::memory_order_relaxed);
        LOG_INFO(bg_logger, "{}", ThrowOnceValue {});
        bg_logger.flush();
        const auto async_lines = read_lines(async_path);
        REQUIRE(async_lines.size() == 1);
        REQUIRE(json_field_raw(async_lines[0], "msg") == "throw-recovered");
    }
    remove_files_with_prefix(async_path);
}

TEST_CASE("Step06C1 producer thread exit/flush/stop/ManualPump keeps snapshot metadata valid",
          "[producer_metadata][step06c1]")
{
    // ManualPump + capture Sink：生产者线程退出后才 poll，视图/快照仍有效。
    {
        MetadataCaptureState state;
        auto logger = async_logger<"meta_thread_exit">() | ManualPump{} | MinimalPattern {} |
                      MetadataCaptureSink {state};
        constexpr int N = 20;
        std::uint64_t producer_tid = 0;
        std::thread producer(
            [&]
            {
                ink_log::set_thread_name("gone-worker");
                producer_tid = thread_numeric_id();
                for (int i = 0; i < N; ++i) { LOG_INFO(logger, "w {}", i); }
            });
        producer.join();
        logger.flush();
        const std::lock_guard lk {state.mutex};
        REQUIRE(state.records.size() == static_cast<std::size_t>(N));
        for (const auto& rec : state.records)
        {
            REQUIRE(rec.has_event_time);
            REQUIRE(rec.producer_thread_name == "gone-worker");
            REQUIRE(rec.producer_thread_id == producer_tid);
            REQUIRE(rec.level == LogLevel::info);
        }
    }

    // ManualPump 析构时仍有未消费消息：经 flush_all_locked/stop 排空并保留元数据。
    {
        MetadataCaptureState state;
        {
            auto logger = async_logger<"meta_dtor_pending">() | ManualPump{} | MinimalPattern {} |
                          MetadataCaptureSink {state};
            ink_log::set_thread_name("dtor-producer");
            for (int i = 0; i < 10; ++i) { LOG_INFO(logger, "pending {}", i); }
        }
        const std::lock_guard lk {state.mutex};
        REQUIRE(state.records.size() == 10);
        for (const auto& rec : state.records)
        {
            REQUIRE(rec.has_event_time);
            REQUIRE(rec.producer_thread_name == "dtor-producer");
            REQUIRE(rec.producer_thread_id == thread_numeric_id());
        }
    }

    // 后台 flush/stop：生产者线程退出后 flush 与析构 stop 仍能交付快照元数据。
    {
        const std::string path = temp_path("json_exit_stop");
        remove_files_with_prefix(path);
        {
            auto logger = async_logger<"json_exit_stop">() | MinimalPattern {} |
                          JsonEventSink {path.c_str(), JsonEventSink::Mode::Trunc};
            constexpr int N = 50;
            std::thread producer(
                [&]
                {
                    ink_log::set_thread_name("gone-bg");
                    for (int i = 0; i < N; ++i) { LOG_INFO(logger, "bg {}", i); }
                });
            producer.join();
            logger.flush();
            // 析构再执行 stop/flush；所有消息均应有生产者快照。
        }
        const auto lines = read_lines(path);
        // 上一次 scope 的消息 + 本次? 当前文件仅本次 scope 的 50 条（每条消息一次）。
        REQUIRE(lines.size() == 50);
        for (const auto& line : lines)
        {
            REQUIRE(json_field_raw(line, "thread") == "gone-bg");
            REQUIRE(json_field_raw(line, "time").size() == 23);
        }
        remove_files_with_prefix(path);
    }
}

TEST_CASE("Step06C1 metadata frames handle Block, Drop and SPSC wrap",
          "[producer_metadata][step06c1]")
{
    ink_log::set_thread_name("producer-ring");
    // Drop：ManualPump 固定小 ring，确定性溢出丢帧；已交付帧元数据完整。
    {
        MetadataCaptureState state;
        std::string errors;
        auto logger = async_logger<"meta_drop", 4096, QueueFullPolicy::Drop>() | ManualPump{} |
                      MinimalPattern {} | MetadataCaptureSink {state};
        logger.set_error_handler([&](std::string_view msg) { errors.append(msg); });
        const std::string payload(256, 'd');
        constexpr int N = 100;
        for (int i = 0; i < N; ++i) { LOG_INFO(logger, "{}", std::string_view {payload}); }
        logger.flush();
        const std::lock_guard lk {state.mutex};
        REQUIRE(!state.records.empty());
        REQUIRE(state.records.size() < static_cast<std::size_t>(N));
        REQUIRE(errors.find("dropped") != std::string::npos);
        for (const auto& rec : state.records)
        {
            REQUIRE(rec.has_event_time);
            REQUIRE(rec.producer_thread_name == "producer-ring");
            REQUIRE(rec.message.find("dddd") != std::string::npos);
        }
    }

    // Block + 小 ring + 大量消息：回绕多次、阻塞等待空间但完整交付。
    {
        MetadataCaptureState state;
        auto logger = async_logger<"meta_block", 4096, QueueFullPolicy::Block>() |
                      MinimalPattern {} | MetadataCaptureSink {state};
        constexpr int N = 2000;
        for (int i = 0; i < N; ++i) { LOG_INFO(logger, "v {}", i); }
        logger.flush();
        const std::lock_guard lk {state.mutex};
        REQUIRE(state.records.size() == static_cast<std::size_t>(N));
        for (const auto& rec : state.records)
        {
            REQUIRE(rec.has_event_time);
            REQUIRE(rec.producer_thread_name == "producer-ring");
            REQUIRE(rec.producer_thread_id == thread_numeric_id());
        }
    }
}

TEST_CASE("Step06C1 RotatingFileSink keeps its own sink_local_time under event metadata logging",
          "[producer_metadata][step06c1]")
{
    const std::string path = temp_path("rot_local");
    const std::string json_path = temp_path("rot_local_json");
    remove_files_with_prefix(path);
    remove_files_with_prefix(json_path);
    RotatingFileSink::Config cfg;
    cfg.max_file_size = 800;
    cfg.max_backup_files = 100;
    cfg.flush_interval = std::chrono::milliseconds(0);

    // 同一 logger 同时挂 JsonEventSink（启用事件元数据帧）与 RotatingFileSink：
    // Rotating 的轮转/周期 flush 仍用自身 sink_local_time，不受事件时间影响。
    auto logger = async_logger<"rot_local">() | ManualPump{} | MinimalPattern {} |
                  JsonEventSink {json_path.c_str(), JsonEventSink::Mode::Trunc} |
                  RotatingFileSink {path.c_str(), cfg};
    const std::string payload(50, 'r');
    constexpr int N = 100;
    for (int i = 0; i < N; ++i) { LOG_INFO(logger, "{}", std::string_view {payload}); }
    logger.flush();

    // 轮转按 Sink 本地大小维护时间工作；文件轮转产物存在且内容为纯文本行（非 JSON）。
    std::size_t total_lines = 0;
    std::error_code ec;
    const auto dir = std::filesystem::path(path).parent_path();
    const auto stem = std::filesystem::path(path).stem().string();
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
    {
        if (!entry.path().filename().string().starts_with(stem)) { continue; }
        std::ifstream in(entry.path());
        std::string line;
        while (std::getline(in, line))
        {
            ++total_lines;
            REQUIRE(line.starts_with("INFO: "));
            REQUIRE(line.find("\"time\"") == std::string::npos);
        }
    }
    REQUIRE(total_lines == static_cast<std::size_t>(N));
    remove_files_with_prefix(path);
}

namespace
{

FormattedMsg make_rotating_msg(std::string_view text)
{
    FormattedMsg msg {};
    msg.level = LogLevel::info;
    const std::string_view header = "INFO: ";
    msg.header_len = static_cast<int>(header.size());
    std::memcpy(msg.buf, header.data(), header.size());
    std::memcpy(msg.buf + header.size(), text.data(), text.size());
    msg.buf[header.size() + text.size()] = '\n';
    msg.total_len = static_cast<int>(header.size() + text.size() + 1);
    return msg;
}

std::size_t observed_file_size(const std::filesystem::path& path)
{
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    return ec ? 0 : size;
}

std::string read_all_bytes(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::vector<std::pair<std::string, std::string>> snapshot_prefixed_files(
    const std::filesystem::path& dir, std::string_view prefix)
{
    std::vector<std::pair<std::string, std::string>> files;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) { return files; }
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
    {
        if (!entry.is_regular_file(ec)) { continue; }
        const auto name = entry.path().filename().string();
        if (!name.starts_with(std::string {prefix})) { continue; }
        files.emplace_back(name, read_all_bytes(entry.path()));
    }
    std::sort(files.begin(), files.end());
    return files;
}

void require_same_file_snapshot(
    const std::vector<std::pair<std::string, std::string>>& before,
    const std::vector<std::pair<std::string, std::string>>& after)
{
    REQUIRE(before.size() == after.size());
    for (std::size_t i = 0; i < before.size(); ++i)
    {
        INFO("before file=" << before[i].first << " after file=" << after[i].first);
        REQUIRE(before[i].first == after[i].first);
        REQUIRE(before[i].second == after[i].second);
    }
}

std::chrono::system_clock::time_point utc_noon_2024(int month, int day)
{
    const auto ymd = std::chrono::year {2024} / std::chrono::month {static_cast<unsigned>(month)} /
                     std::chrono::day {static_cast<unsigned>(day)};
    return std::chrono::system_clock::time_point {
        std::chrono::sys_days {ymd} + std::chrono::hours {12}};
}

#ifdef INK_LOG_ROTATING_TEST_HOOKS
struct RotatingHookGuard
{
    RotatingHookGuard()
    {
        ink_log_rotating_test_hook::clear();
        ink_log_rotating_test_hook::clear_now_override();
    }
    ~RotatingHookGuard()
    {
        ink_log_rotating_test_hook::clear();
        ink_log_rotating_test_hook::clear_now_override();
    }
};
#endif

std::filesystem::path rotating_path_for(const std::filesystem::path& base, std::size_t index)
{
    auto p = base.parent_path();
    p /= std::format("{}-{}{}", base.stem().string(), index, base.extension().string());
    return p;
}

void wait_rotating_file_visible(const std::filesystem::path& path,
                                std::size_t expected_min_size)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (observed_file_size(path) < expected_min_size &&
           std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

std::size_t count_lines_containing(const std::filesystem::path& dir,
                                   std::string_view prefix,
                                   std::string_view needle)
{
    std::size_t count = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
    {
        if (!entry.is_regular_file(ec)) { continue; }
        if (!entry.path().filename().string().starts_with(prefix)) { continue; }
        std::ifstream in(entry.path());
        std::string line;
        while (std::getline(in, line))
        {
            if (line.find(needle) != std::string::npos) { ++count; }
        }
    }
    return count;
}

} // namespace

TEST_CASE("0.2 RotatingFileSink flush_interval 0 flushes each write; interval>0 flushes by interval",
          "[rotating_sink][flush_interval][step11_0204]")
{
    const std::filesystem::path base = temp_path("rot_flush_zero");
    remove_files_with_prefix(base.string());

    // 0：每次 write 后自动 flush，不调用 flush()/sync() 也应从独立读句柄可见。
    {
        RotatingFileSink::Config cfg;
        cfg.max_file_size = 0;
        cfg.flush_interval = std::chrono::milliseconds(0);
        RotatingFileSink sink {base.string().c_str(), cfg};
        const auto current = sink.current_file_path();
        const auto msg = make_rotating_msg("zero-flush");
        const auto line_size = static_cast<std::size_t>(msg.total_len);

        sink.write(msg, nullptr);
        REQUIRE(observed_file_size(current) == line_size);
        REQUIRE(read_all_bytes(current) == "INFO: zero-flush\n");

        sink.write(msg, nullptr);
        REQUIRE(observed_file_size(current) == 2 * line_size);
        REQUIRE(read_all_bytes(current) == "INFO: zero-flush\nINFO: zero-flush\n");

        // 显式 flush()/sync() 仍可用且不破坏内容。
        sink.flush(nullptr);
        REQUIRE(observed_file_size(current) == 2 * line_size);
        sink.sync(nullptr);
        REQUIRE(observed_file_size(current) == 2 * line_size);
    }
    remove_files_with_prefix(base.string());

    // 1ms：间隔到期后的下一次 write 自动 flush，包含此前写入。
    {
        RotatingFileSink::Config cfg;
        cfg.max_file_size = 0;
        cfg.flush_interval = std::chrono::milliseconds(1);
        RotatingFileSink sink {base.string().c_str(), cfg};
        const auto current = sink.current_file_path();
        const auto msg = make_rotating_msg("one-ms");
        const auto line_size = static_cast<std::size_t>(msg.total_len);

        sink.write(msg, nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        sink.write(msg, nullptr);
        REQUIRE(observed_file_size(current) == 2 * line_size);
        REQUIRE(read_all_bytes(current) == "INFO: one-ms\nINFO: one-ms\n");
        sink.flush(nullptr);
        sink.sync(nullptr);
    }
    remove_files_with_prefix(base.string());

    // 较大的非零间隔（1h）：未到期不自动 flush；显式 flush()/sync() 后可观察。
    {
        RotatingFileSink::Config cfg;
        cfg.max_file_size = 0;
        cfg.flush_interval = std::chrono::hours(1);
        RotatingFileSink sink {base.string().c_str(), cfg};
        const auto current = sink.current_file_path();
        const auto msg1 = make_rotating_msg("large-a");
        const auto msg2 = make_rotating_msg("large-b");
        const auto msg3 = make_rotating_msg("large-c");
        const auto size12 =
            static_cast<std::size_t>(msg1.total_len) + static_cast<std::size_t>(msg2.total_len);

        sink.write(msg1, nullptr);
        sink.write(msg2, nullptr);
        REQUIRE(observed_file_size(current) == 0);

        sink.flush(nullptr);
        REQUIRE(observed_file_size(current) == size12);
        REQUIRE(read_all_bytes(current) == "INFO: large-a\nINFO: large-b\n");

        sink.write(msg3, nullptr);
        REQUIRE(observed_file_size(current) == size12);
        sink.sync(nullptr);
        REQUIRE(observed_file_size(current) ==
                size12 + static_cast<std::size_t>(msg3.total_len));
        REQUIRE(read_all_bytes(current) ==
                "INFO: large-a\nINFO: large-b\nINFO: large-c\n");
    }
    remove_files_with_prefix(base.string());
}

TEST_CASE("0.2 RotatingFileSink flush_interval semantics with sync, ManualPump, async and rotation",
          "[rotating_sink][flush_interval][public_api][step11_0204]")
{
    // 同步写入：interval=0 写入返回即可从独立读句柄看到，无需 logger.flush()/sync()。
    {
        const std::filesystem::path base = temp_path("rot_flush_sync");
        remove_files_with_prefix(base.string());
        RotatingFileSink::Config cfg;
        cfg.max_file_size = 0;
        cfg.flush_interval = std::chrono::milliseconds(0);
        const auto expected_path = rotating_path_for(base, 1);
        {
            auto logger = ink_log::sync(
                "rot_sync_0204",
                {ink_log::rotating_file(base.string().c_str(), cfg)},
                ink_log::SyncOptions {.pattern = ink_log::PatternPreset::minimal_pattern});
            LOG_INFO(logger, "sync visible");
            REQUIRE(observed_file_size(expected_path) > 0);
            REQUIRE(read_all_bytes(expected_path).find("sync visible\n") != std::string::npos);
            logger.flush();
            logger.sync();
            REQUIRE(read_all_bytes(expected_path) == "INFO: sync visible\n");
        }
        remove_files_with_prefix(base.string());
    }

    // ManualPump：poll 写出后 interval=0 立即自动 flush；interval=1h 需显式 flush()/sync()。
    {
        const std::filesystem::path base = temp_path("rot_flush_manual");
        remove_files_with_prefix(base.string());
        const auto expected_path = rotating_path_for(base, 1);
        RotatingFileSink::Config cfg;
        cfg.max_file_size = 0;
        cfg.flush_interval = std::chrono::milliseconds(0);
        ink_log::AsyncOptions opts;
        opts.manual_pump = true;
        opts.pattern = ink_log::PatternPreset::minimal_pattern;
        {
            auto logger =
                ink_log::async("rot_manual_0204",
                               {ink_log::rotating_file(base.string().c_str(), cfg)},
                               opts);
            LOG_INFO(logger, "manual zero");
            REQUIRE(observed_file_size(expected_path) == 0);
            while (logger.poll()) {}
            REQUIRE(observed_file_size(expected_path) > 0);
            REQUIRE(read_all_bytes(expected_path).find("manual zero\n") != std::string::npos);
            logger.flush();
            logger.sync();
            logger.stop();
        }
        remove_files_with_prefix(base.string());

        RotatingFileSink::Config large_cfg;
        large_cfg.max_file_size = 0;
        large_cfg.flush_interval = std::chrono::hours(1);
        const auto large_path = rotating_path_for(base, 1);
        {
            auto logger =
                ink_log::async("rot_manual_large_0204",
                               {ink_log::rotating_file(base.string().c_str(), large_cfg)},
                               opts);
            LOG_INFO(logger, "manual large");
            while (logger.poll()) {}
            REQUIRE(observed_file_size(large_path) == 0);
            logger.flush();
            REQUIRE(read_all_bytes(large_path).find("manual large\n") != std::string::npos);
            LOG_INFO(logger, "manual large second");
            while (logger.poll()) {}
            const auto after_first_flush = observed_file_size(large_path);
            REQUIRE(read_all_bytes(large_path).find("manual large second") == std::string::npos);
            logger.sync();
            REQUIRE(observed_file_size(large_path) > after_first_flush);
            REQUIRE(read_all_bytes(large_path).find("manual large second\n") !=
                    std::string::npos);
            logger.stop();
        }
        remove_files_with_prefix(base.string());
    }

    // 后台异步：interval=0 无需显式 flush 即出现；较大间隔需显式 flush()/sync()。
    {
        const std::filesystem::path base = temp_path("rot_flush_async");
        remove_files_with_prefix(base.string());
        const auto path_zero = rotating_path_for(base, 1);
        RotatingFileSink::Config cfg;
        cfg.max_file_size = 0;
        cfg.flush_interval = std::chrono::milliseconds(0);
        ink_log::AsyncOptions opts;
        opts.pattern = ink_log::PatternPreset::minimal_pattern;
        {
            auto logger =
                ink_log::async("rot_bg_0204",
                               {ink_log::rotating_file(base.string().c_str(), cfg)},
                               opts);
            LOG_INFO(logger, "bg zero");
            wait_rotating_file_visible(path_zero, 1);
            REQUIRE(observed_file_size(path_zero) > 0);
            REQUIRE(read_all_bytes(path_zero).find("bg zero\n") != std::string::npos);
            logger.flush();
            logger.sync();
            logger.stop();
        }
        remove_files_with_prefix(base.string());

        RotatingFileSink::Config large_cfg;
        large_cfg.max_file_size = 0;
        large_cfg.flush_interval = std::chrono::hours(1);
        const auto path_large = rotating_path_for(base, 1);
        {
            auto logger =
                ink_log::async("rot_bg_large_0204",
                               {ink_log::rotating_file(base.string().c_str(), large_cfg)},
                               opts);
            LOG_INFO(logger, "bg large");
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            REQUIRE(observed_file_size(path_large) == 0);
            logger.flush();
            REQUIRE(read_all_bytes(path_large).find("bg large\n") != std::string::npos);
            logger.sync();
            logger.stop();
        }
        remove_files_with_prefix(base.string());
    }

    // 文件轮转：interval=0 写出自动 flush；较大间隔时旧文件关闭刷出、新文件保持缓冲直到显式 flush。
    {
        const std::filesystem::path base = temp_path("rot_flush_rotate");
        remove_files_with_prefix(base.string());
        RotatingFileSink::Config zero_cfg;
        zero_cfg.max_file_size = 30;
        zero_cfg.max_backup_files = 3;
        zero_cfg.flush_interval = std::chrono::milliseconds(0);
        {
            RotatingFileSink sink {base.string().c_str(), zero_cfg};
            const auto first = make_rotating_msg("one");
            const auto second = make_rotating_msg("two");
            const auto third = make_rotating_msg("three");
            const auto size12 =
                static_cast<std::size_t>(first.total_len) + static_cast<std::size_t>(second.total_len);
            sink.write(first, nullptr);
            sink.write(second, nullptr);
            const auto before_rotate_path = sink.current_file_path();
            REQUIRE(observed_file_size(before_rotate_path) == size12);
            sink.write(third, nullptr);
            const auto after_rotate_path = sink.current_file_path();
            REQUIRE(after_rotate_path != before_rotate_path);
            REQUIRE(observed_file_size(after_rotate_path) ==
                    static_cast<std::size_t>(third.total_len));
            REQUIRE(read_all_bytes(after_rotate_path) == "INFO: three\n");
            REQUIRE(count_lines_containing(base.parent_path(),
                                           base.stem().string(),
                                           "one") == 1);
            REQUIRE(count_lines_containing(base.parent_path(),
                                           base.stem().string(),
                                           "two") == 1);
            REQUIRE(count_lines_containing(base.parent_path(),
                                           base.stem().string(),
                                           "three") == 1);
        }
        remove_files_with_prefix(base.string());

        RotatingFileSink::Config large_cfg;
        large_cfg.max_file_size = 30;
        large_cfg.max_backup_files = 3;
        large_cfg.flush_interval = std::chrono::hours(1);
        {
            RotatingFileSink sink {base.string().c_str(), large_cfg};
            const auto first = make_rotating_msg("one");
            const auto second = make_rotating_msg("two");
            const auto third = make_rotating_msg("three");
            sink.write(first, nullptr);
            sink.write(second, nullptr);
            const auto before_rotate_path = sink.current_file_path();
            REQUIRE(observed_file_size(before_rotate_path) == 0);
            sink.write(third, nullptr);
            const auto after_rotate_path = sink.current_file_path();
            REQUIRE(after_rotate_path != before_rotate_path);
            // rotate() 关闭旧 FILE*，旧文件内容被刷出；新文件未到时间且未显式 flush。
            REQUIRE(count_lines_containing(base.parent_path(),
                                           base.stem().string(),
                                           "one") == 1);
            REQUIRE(count_lines_containing(base.parent_path(),
                                           base.stem().string(),
                                           "two") == 1);
            REQUIRE(count_lines_containing(base.parent_path(),
                                           base.stem().string(),
                                           "three") == 0);
            REQUIRE(observed_file_size(after_rotate_path) == 0);
            sink.flush(nullptr);
            REQUIRE(read_all_bytes(after_rotate_path) == "INFO: three\n");
        }
        remove_files_with_prefix(base.string());
    }
}

TEST_CASE("0.2 RotatingFileSink write/rotation failure recovery keeps flush_interval=0 semantics",
          "[rotating_sink][flush_interval][exception][step11_0204]")
{
    std::error_code ec;
    const auto dir = std::filesystem::temp_directory_path() /
                     ("ink_log_rot_recover_" + std::to_string(static_cast<long>(process_id())));
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    const auto base = dir / "app.log";
    const auto original_perms = std::filesystem::status(dir, ec).permissions();

    RotatingFileSink::Config cfg;
    cfg.max_file_size = 20;
    cfg.max_backup_files = 3;
    cfg.flush_interval = std::chrono::milliseconds(0);
    {
        RotatingFileSink sink {base, cfg};
        const auto first = make_rotating_msg("first");
        const auto second = make_rotating_msg("second");
        const auto third = make_rotating_msg("third");
        sink.write(first, nullptr);
        const auto initial_path = sink.current_file_path();
        REQUIRE(observed_file_size(initial_path) == static_cast<std::size_t>(first.total_len));

        // Deterministic open failure on the next rotation path (works on POSIX and
        // Windows where directory permissions do not deny file creation).
#ifdef INK_LOG_ROTATING_TEST_HOOKS
        ink_log_rotating_test_hook::clear();
        ink_log_rotating_test_hook::fail_next_open_once();
#else
        std::filesystem::permissions(dir,
                                     std::filesystem::perms::owner_read |
                                         std::filesystem::perms::owner_exec,
                                     std::filesystem::perm_options::replace,
                                     ec);
        REQUIRE_FALSE(ec);
#endif
        bool threw = false;
        try
        {
            sink.write(second, nullptr);
        }
        catch (const LogError&)
        {
            threw = true;
        }
        REQUIRE(threw);
#ifdef INK_LOG_ROTATING_TEST_HOOKS
        ink_log_rotating_test_hook::clear();
#else
        std::filesystem::permissions(dir,
                                     original_perms,
                                     std::filesystem::perm_options::replace,
                                     ec);
        REQUIRE_FALSE(ec);
#endif

        // Next write succeeds and flush_interval=0 keeps new content observable.
        sink.write(third, nullptr);
        const auto recovered_path = sink.current_file_path();
        REQUIRE(observed_file_size(recovered_path) > 0);
        REQUIRE(read_all_bytes(recovered_path).find("third\n") != std::string::npos);
        REQUIRE(count_lines_containing(dir, "app", "first") == 1);
        REQUIRE(count_lines_containing(dir, "app", "second") == 0);
        REQUIRE(count_lines_containing(dir, "app", "third") == 1);
        sink.flush(nullptr);
        sink.sync(nullptr);
    }
    std::filesystem::permissions(dir, original_perms, std::filesystem::perm_options::replace, ec);
    std::filesystem::remove_all(dir, ec);
}


TEST_CASE("Step16B RotatingFileSink failed size rotation never writes through null FILE and retries",
          "[rotating_sink][failure][step16b]")
{
#ifdef INK_LOG_ROTATING_TEST_HOOKS
    RotatingHookGuard hook_guard;
    std::error_code ec;
    const auto dir = ink_log_test::unique_temp_dir("rot_size_failure");
    const auto base = dir / "app.log";

    RotatingFileSink::Config cfg;
    cfg.max_file_size = 20;
    cfg.max_backup_files = 3;
    cfg.flush_interval = std::chrono::milliseconds(0);
    RotatingFileSink sink {base, cfg};
    const auto first = make_rotating_msg("first");
    const auto second = make_rotating_msg("second");
    const auto short_msg = make_rotating_msg("x");
    REQUIRE(first.total_len == 12);
    REQUIRE(second.total_len == 13);
    REQUIRE(short_msg.total_len == 8);

    sink.write(first, nullptr);
    REQUIRE(read_all_bytes(sink.current_file_path()) == "INFO: first\n");

    // Failure on opening the rotation target: second message must not reach
    // any stream and must throw LogError while current stream is null.
    ink_log_rotating_test_hook::fail_next_open_once();
    REQUIRE_THROWS_AS(sink.write(second, nullptr), LogError);

    REQUIRE(count_lines_containing(dir, "app", "INFO: first") == 1);
    REQUIRE(count_lines_containing(dir, "app", "INFO: second") == 0);
    sink.flush(nullptr);
    sink.sync(nullptr);

    // Sustained failure: retry must report error again without re-running backup
    // rotation, creating/overwriting files, or changing existing contents.
    const auto before_retry = snapshot_prefixed_files(dir, "app");
    ink_log_rotating_test_hook::fail_next_open_once();
    REQUIRE_THROWS_AS(sink.write(second, nullptr), LogError);
    require_same_file_snapshot(before_retry, snapshot_prefixed_files(dir, "app"));
    REQUIRE(count_lines_containing(dir, "app", "INFO: first") == 1);
    REQUIRE(count_lines_containing(dir, "app", "INFO: second") == 0);
    sink.flush(nullptr);
    sink.sync(nullptr);

    // 12 + 8 == 20 does not satisfy the original `written + len > max` branch;
    // the pending reopen must reopen the rotation target before writing once.
    ink_log_rotating_test_hook::clear();
    sink.write(short_msg, nullptr);
    const auto recovered_path = sink.current_file_path();
    REQUIRE(read_all_bytes(recovered_path) == "INFO: x\n");
    REQUIRE(count_lines_containing(dir, "app", "INFO: first") == 1);
    REQUIRE(count_lines_containing(dir, "app", "INFO: second") == 0);
    REQUIRE(count_lines_containing(dir, "app", "INFO: x") == 1);
    sink.flush(nullptr);
    sink.sync(nullptr);

    std::filesystem::remove_all(dir, ec);
#else
    SUCCEED("RotatingFileSink deterministic open-failure hook is disabled");
#endif
}

TEST_CASE("Step16B RotatingFileSink date rotation failure with max_file_size=0 retries safely",
          "[rotating_sink][failure][date][step16b]")
{
#ifdef INK_LOG_ROTATING_TEST_HOOKS
    RotatingHookGuard hook_guard;
    std::error_code ec;
    const auto dir = ink_log_test::unique_temp_dir("rot_date_failure");
    const auto base = dir / "app.log";
    const auto day1 = utc_noon_2024(1, 1);
    const auto day2 = utc_noon_2024(1, 2);

    RotatingFileSink::Config cfg;
    cfg.max_file_size = 0;
    cfg.max_backup_files = 3;
    cfg.flush_interval = std::chrono::milliseconds(0);

    ink_log_rotating_test_hook::set_now_override(day1);
    RotatingFileSink sink {base, cfg};
    const auto first = make_rotating_msg("first");
    const auto second = make_rotating_msg("second");
    const auto short_msg = make_rotating_msg("x");
    sink.write(first, nullptr);
    REQUIRE(read_all_bytes(sink.current_file_path()) == "INFO: first\n");

    // New local day triggers date rotation; open failure must throw and leave
    // no null-stream write. flush/sync stay safe while pending.
    ink_log_rotating_test_hook::set_now_override(day2);
    ink_log_rotating_test_hook::fail_next_open_once();
    REQUIRE_THROWS_AS(sink.write(second, nullptr), LogError);
    REQUIRE(count_lines_containing(dir, "app", "INFO: first") == 1);
    REQUIRE(count_lines_containing(dir, "app", "INFO: second") == 0);
    sink.flush(nullptr);
    sink.sync(nullptr);

    // Repeated failure on the same pending date target must not migrate again.
    const auto before_retry = snapshot_prefixed_files(dir, "app");
    ink_log_rotating_test_hook::fail_next_open_once();
    REQUIRE_THROWS_AS(sink.write(second, nullptr), LogError);
    require_same_file_snapshot(before_retry, snapshot_prefixed_files(dir, "app"));
    REQUIRE(count_lines_containing(dir, "app", "INFO: first") == 1);
    REQUIRE(count_lines_containing(dir, "app", "INFO: second") == 0);
    sink.flush(nullptr);
    sink.sync(nullptr);

    ink_log_rotating_test_hook::clear();
    sink.write(short_msg, nullptr);
    REQUIRE(read_all_bytes(sink.current_file_path()) == "INFO: x\n");
    REQUIRE(count_lines_containing(dir, "app", "INFO: first") == 1);
    REQUIRE(count_lines_containing(dir, "app", "INFO: second") == 0);
    REQUIRE(count_lines_containing(dir, "app", "INFO: x") == 1);
    sink.flush(nullptr);
    sink.sync(nullptr);

    std::filesystem::remove_all(dir, ec);
#else
    SUCCEED("RotatingFileSink deterministic open-failure hook is disabled");
#endif
}
