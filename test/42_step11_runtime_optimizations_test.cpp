#include "../log.hpp"
#include "test_temp_path.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>
#if defined(__unix__) || defined(__APPLE__)
    #include <unistd.h>
#endif

namespace
{

std::atomic<std::uint64_t> g_pattern_calls {0};

void count_pattern_format() noexcept
{ g_pattern_calls.fetch_add(1, std::memory_order_relaxed); }

struct PatternHookGuard
{
    PatternHookGuard()
    {
        g_pattern_calls.store(0, std::memory_order_relaxed);
        ink_log_test_hook::on_pattern_format_collect.store(&count_pattern_format,
                                                           std::memory_order_release);
    }
    ~PatternHookGuard()
    { ink_log_test_hook::on_pattern_format_collect.store(nullptr, std::memory_order_release); }
};

std::uint64_t pattern_calls()
{ return g_pattern_calls.load(std::memory_order_relaxed); }

void reset_pattern_calls()
{ g_pattern_calls.store(0, std::memory_order_relaxed); }

struct StaticDummySink
{
    void write(const FormattedMsg&, const ErrorHandler&) {}
    void flush(const ErrorHandler&) {}
};

static_assert(!sink_list_runtime_plan_aware_v<SinkList<StaticDummySink>>);
static_assert(!sink_list_runtime_plan_aware_v<SinkList<ink_log::detail::PublicRawBridge<false>>>);
static_assert(!sink_list_runtime_plan_aware_v<SinkList<FileSink>>);
#if INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE
static_assert(std::variant_size_v<ink_log::detail::EngineVariant> == 8);
static_assert(sink_list_runtime_plan_aware_v<ink_log::detail::MixedPlainRuntimeSinks>);
static_assert(sink_list_runtime_plan_aware_v<ink_log::detail::MixedMetaRuntimeSinks>);
static_assert(std::is_same_v<
              std::variant_alternative_t<0, ink_log::detail::EngineVariant>::element_type,
              ink_log::detail::AsyncPublicEngine<DefaultPattern,
                                                 false,
                                                 ink_log::detail::PublicSinkCombo::mixed>>);
static_assert(std::is_same_v<
              std::variant_alternative_t<1, ink_log::detail::EngineVariant>::element_type,
              ink_log::detail::AsyncPublicEngine<MinimalPattern,
                                                 false,
                                                 ink_log::detail::PublicSinkCombo::mixed>>);
static_assert(std::is_same_v<
              std::variant_alternative_t<2, ink_log::detail::EngineVariant>::element_type,
              ink_log::detail::AsyncPublicEngine<DefaultPattern,
                                                 true,
                                                 ink_log::detail::PublicSinkCombo::mixed>>);
static_assert(std::is_same_v<
              std::variant_alternative_t<3, ink_log::detail::EngineVariant>::element_type,
              ink_log::detail::AsyncPublicEngine<MinimalPattern,
                                                 true,
                                                 ink_log::detail::PublicSinkCombo::mixed>>);
static_assert(std::is_same_v<
              std::variant_alternative_t<4, ink_log::detail::EngineVariant>::element_type,
              ink_log::detail::SyncPublicEngine<DefaultPattern,
                                                false,
                                                ink_log::detail::PublicSinkCombo::mixed>>);
static_assert(std::is_same_v<
              std::variant_alternative_t<5, ink_log::detail::EngineVariant>::element_type,
              ink_log::detail::SyncPublicEngine<MinimalPattern,
                                                false,
                                                ink_log::detail::PublicSinkCombo::mixed>>);
static_assert(std::is_same_v<
              std::variant_alternative_t<6, ink_log::detail::EngineVariant>::element_type,
              ink_log::detail::SyncPublicEngine<DefaultPattern,
                                                true,
                                                ink_log::detail::PublicSinkCombo::mixed>>);
static_assert(std::is_same_v<
              std::variant_alternative_t<7, ink_log::detail::EngineVariant>::element_type,
              ink_log::detail::SyncPublicEngine<MinimalPattern,
                                                true,
                                                ink_log::detail::PublicSinkCombo::mixed>>);
#else
static_assert(std::variant_size_v<ink_log::detail::EngineVariant> == 24);
static_assert(!sink_list_runtime_plan_aware_v<ink_log::detail::MixedPlainRuntimeSinks>);
static_assert(!sink_list_runtime_plan_aware_v<ink_log::detail::MixedMetaRuntimeSinks>);
#endif

std::string temp_path(const char* tag)
{ return ink_log_test::unique_temp_path(tag, tag); }

struct ProbeState
{
    std::mutex mutex;
    std::string raw_output;
    std::string line_output;
    std::vector<std::string> raw_messages;
    std::string last_source;
    std::string last_logger;
    std::string last_thread_name;
    std::uint64_t last_thread_id = 0;
    LogLevel last_level = LogLevel::trace;
    bool last_had_event_time = false;
    bool last_valid = false;

    std::atomic<std::size_t> requirements_calls {0};
    std::atomic<std::size_t> raw_calls {0};
    std::atomic<std::size_t> line_calls {0};
    std::atomic<std::size_t> flush_calls {0};
    std::atomic<std::size_t> sync_calls {0};
    std::atomic<std::size_t> destructor_calls {0};
    std::atomic<bool> throw_line_once {false};
};

class ProbeRuntimeSink final : public ink_log::RuntimeSink
{
public:
    ProbeRuntimeSink(std::shared_ptr<ProbeState> state, SinkRequirements req)
        : state_(std::move(state)), req_(req)
    {}

    ~ProbeRuntimeSink() override
    { state_->destructor_calls.fetch_add(1, std::memory_order_relaxed); }

    [[nodiscard]] SinkRequirements requirements() const noexcept override
    {
        state_->requirements_calls.fetch_add(1, std::memory_order_relaxed);
        return req_;
    }

    void write_record(const LogRecordView& record, const ErrorHandler&) override
    {
        state_->raw_calls.fetch_add(1, std::memory_order_relaxed);
        const std::lock_guard lk {state_->mutex};
        state_->raw_output.append(record.message);
        state_->raw_output.push_back('\n');
        state_->raw_messages.emplace_back(record.message);
        state_->last_valid = record.valid;
        state_->last_level = record.level;
        state_->last_source.assign(record.source.is_preformatted()
                                       ? record.source.preformatted
                                       : std::string_view {"<source_location>"});
        state_->last_logger.assign(record.logger_name);
        state_->last_thread_name.assign(record.producer_thread_name);
        state_->last_thread_id = record.producer_thread_id;
        state_->last_had_event_time = record.event_time != nullptr;
    }

    void write_line(const RenderedLine& line, const ErrorHandler&) override
    {
        if (state_->throw_line_once.exchange(false, std::memory_order_acq_rel))
        {
            throw std::runtime_error {"step11 sink line boom"};
        }
        state_->line_calls.fetch_add(1, std::memory_order_relaxed);
        const std::lock_guard lk {state_->mutex};
        state_->line_output.append(line.view());
    }

    void flush(const ErrorHandler&) override
    { state_->flush_calls.fetch_add(1, std::memory_order_relaxed); }

    void sync(const ErrorHandler&) override
    { state_->sync_calls.fetch_add(1, std::memory_order_relaxed); }

private:
    std::shared_ptr<ProbeState> state_;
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

SinkRequirements raw_req(bool with_meta)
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

ink_log::AsyncOptions async_opts(ink_log::PatternPreset pattern)
{
    ink_log::AsyncOptions opts;
    opts.queue_capacity = 64 * 1024;
    opts.overflow = ink_log::Overflow::block;
    opts.pattern = pattern;
    opts.manual_pump = true;
    return opts;
}

ink_log::SyncOptions sync_opts(ink_log::PatternPreset pattern)
{
    ink_log::SyncOptions opts;
    opts.pattern = pattern;
    return opts;
}

std::string read_file(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

} // namespace

TEST_CASE("Step11 public Runtime three Sink combinations preserve bytes and counters",
          "[step11][runtime][universal_bridge]")
{
    PatternHookGuard hook;
    constexpr int N = 5;

    // async raw-only (Minimal, no producer metadata)
    {
        auto state = std::make_shared<ProbeState>();
        auto sink = std::make_shared<ProbeRuntimeSink>(state, raw_req(false));
        reset_pattern_calls();
        {
            auto log = ink_log::async("step11_raw_async",
                                      {ink_log::runtime_sink(sink)},
                                      async_opts(ink_log::PatternPreset::minimal_pattern));
            for (int i = 0; i < N; ++i) { LOG_INFO(log, "raw {}", i); }
            while (log.poll()) {}
            log.flush();
        }
        REQUIRE(state->requirements_calls.load() == 1);
        REQUIRE(state->raw_calls.load() == N);
        REQUIRE(state->line_calls.load() == 0);
        REQUIRE(state->raw_messages ==
                std::vector<std::string> {"raw 0", "raw 1", "raw 2", "raw 3", "raw 4"});
        REQUIRE(state->raw_output == "raw 0\nraw 1\nraw 2\nraw 3\nraw 4\n");
        REQUIRE(state->last_valid);
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
        REQUIRE(pattern_calls() == 0);
#else
        REQUIRE(pattern_calls() == N);
#endif
    }

    // async rendered-only (Minimal)
    {
        auto state = std::make_shared<ProbeState>();
        auto sink = std::make_shared<ProbeRuntimeSink>(state, rendered_req());
        reset_pattern_calls();
        {
            auto log = ink_log::async("step11_line_async",
                                      {ink_log::runtime_sink(sink)},
                                      async_opts(ink_log::PatternPreset::minimal_pattern));
            for (int i = 0; i < N; ++i) { LOG_INFO(log, "line {}", i); }
            while (log.poll()) {}
            log.flush();
        }
        REQUIRE(state->requirements_calls.load() == 1);
        REQUIRE(state->raw_calls.load() == 0);
        REQUIRE(state->line_calls.load() == N);
        REQUIRE(state->line_output ==
                "INFO: line 0\nINFO: line 1\nINFO: line 2\nINFO: line 3\nINFO: line 4\n");
        REQUIRE(state->raw_output.empty());
        REQUIRE(pattern_calls() == N);
    }

    // async mixed raw + rendered
    {
        auto raw_state = std::make_shared<ProbeState>();
        auto line_state = std::make_shared<ProbeState>();
        auto raw_sink = std::make_shared<ProbeRuntimeSink>(raw_state, raw_req(false));
        auto line_sink = std::make_shared<ProbeRuntimeSink>(line_state, rendered_req());
        reset_pattern_calls();
        {
            auto log = ink_log::async(
                "step11_mixed_async",
                {ink_log::runtime_sink(raw_sink), ink_log::runtime_sink(line_sink)},
                async_opts(ink_log::PatternPreset::minimal_pattern));
            for (int i = 0; i < N; ++i) { LOG_INFO(log, "mix {}", i); }
            while (log.poll()) {}
            log.flush();
        }
        REQUIRE(raw_state->requirements_calls.load() == 1);
        REQUIRE(line_state->requirements_calls.load() == 1);
        REQUIRE(raw_state->raw_calls.load() == N);
        REQUIRE(line_state->line_calls.load() == N);
        REQUIRE(raw_state->raw_output == "mix 0\nmix 1\nmix 2\nmix 3\nmix 4\n");
        REQUIRE(line_state->line_output ==
                "INFO: mix 0\nINFO: mix 1\nINFO: mix 2\nINFO: mix 3\nINFO: mix 4\n");
        REQUIRE(pattern_calls() == N);
    }

    // sync raw-only / rendered-only / mixed
    {
        auto state = std::make_shared<ProbeState>();
        auto sink = std::make_shared<ProbeRuntimeSink>(state, raw_req(false));
        reset_pattern_calls();
        {
            auto log = ink_log::sync("step11_raw_sync",
                                     {ink_log::runtime_sink(sink)},
                                     sync_opts(ink_log::PatternPreset::minimal_pattern));
            for (int i = 0; i < N; ++i) { LOG_INFO(log, "sraw {}", i); }
            log.flush();
        }
        REQUIRE(state->requirements_calls.load() == 1);
        REQUIRE(state->raw_calls.load() == N);
        REQUIRE(state->raw_output == "sraw 0\nsraw 1\nsraw 2\nsraw 3\nsraw 4\n");
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
        REQUIRE(pattern_calls() == 0);
#else
        REQUIRE(pattern_calls() == N);
#endif
    }
    {
        auto state = std::make_shared<ProbeState>();
        auto sink = std::make_shared<ProbeRuntimeSink>(state, rendered_req());
        reset_pattern_calls();
        {
            auto log = ink_log::sync("step11_line_sync",
                                     {ink_log::runtime_sink(sink)},
                                     sync_opts(ink_log::PatternPreset::minimal_pattern));
            for (int i = 0; i < N; ++i) { LOG_INFO(log, "sline {}", i); }
            log.flush();
        }
        REQUIRE(state->requirements_calls.load() == 1);
        REQUIRE(state->line_calls.load() == N);
        REQUIRE(state->raw_calls.load() == 0);
        REQUIRE(state->line_output ==
                "INFO: sline 0\nINFO: sline 1\nINFO: sline 2\nINFO: sline 3\nINFO: sline 4\n");
        REQUIRE(pattern_calls() == N);
    }
    {
        auto raw_state = std::make_shared<ProbeState>();
        auto line_state = std::make_shared<ProbeState>();
        auto raw_sink = std::make_shared<ProbeRuntimeSink>(raw_state, raw_req(false));
        auto line_sink = std::make_shared<ProbeRuntimeSink>(line_state, rendered_req());
        reset_pattern_calls();
        {
            auto log =
                ink_log::sync("step11_mixed_sync",
                              {ink_log::runtime_sink(raw_sink), ink_log::runtime_sink(line_sink)},
                              sync_opts(ink_log::PatternPreset::minimal_pattern));
            for (int i = 0; i < N; ++i) { LOG_INFO(log, "smix {}", i); }
            log.flush();
        }
        REQUIRE(raw_state->requirements_calls.load() == 1);
        REQUIRE(line_state->requirements_calls.load() == 1);
        REQUIRE(raw_state->raw_output == "smix 0\nsmix 1\nsmix 2\nsmix 3\nsmix 4\n");
        REQUIRE(line_state->line_output ==
                "INFO: smix 0\nINFO: smix 1\nINFO: smix 2\nINFO: smix 3\nINFO: smix 4\n");
        REQUIRE(pattern_calls() == N);
    }
}

TEST_CASE("Step11 default Pattern raw-only skip and producer metadata unchanged",
          "[step11][runtime][metadata]")
{
    PatternHookGuard hook;
    auto state = std::make_shared<ProbeState>();
    auto sink = std::make_shared<ProbeRuntimeSink>(state, raw_req(true));
    std::uint64_t producer_tid = 0;
    reset_pattern_calls();
    {
        auto log = ink_log::async("step11_meta",
                                  {ink_log::runtime_sink(sink)},
                                  async_opts(ink_log::PatternPreset::default_pattern));
        std::thread producer(
            [&]
            {
                ink_log::set_thread_name("step11-producer");
                producer_tid = thread_numeric_id();
                LOG_INFO(log, "meta {}", 42);
            });
        producer.join();
        while (log.poll()) {}
        log.flush();
    }
    REQUIRE(state->requirements_calls.load() == 1);
    REQUIRE(state->raw_calls.load() == 1);
    REQUIRE(state->raw_messages == std::vector<std::string> {"meta 42"});
    REQUIRE(state->last_had_event_time);
    REQUIRE(state->last_thread_name == "step11-producer");
    REQUIRE(state->last_thread_id == producer_tid);
    REQUIRE(state->last_logger == "runtime");
    REQUIRE(state->last_level == LogLevel::info);
    REQUIRE(state->last_source.find("42_step11_runtime_optimizations_test.cpp") !=
            std::string::npos);
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
    REQUIRE(pattern_calls() == 0);
#else
    REQUIRE(pattern_calls() == 1);
#endif
}

TEST_CASE("Step11 JsonEventSink output content and fields stay byte-compatible",
          "[step11][runtime][json]")
{
    PatternHookGuard hook;
    ink_log::set_thread_name("step11-json");
    const std::string path = temp_path("json_event");
    std::remove(path.c_str());
    const std::string payload = "quote \" slash \\ tab \t ctrl \x01 newline \n tail";
    reset_pattern_calls();
    {
        auto log = ink_log::async("step11_json",
                                  {ink_log::json_event(path.c_str(), JsonEventSink::Mode::Trunc)},
                                  async_opts(ink_log::PatternPreset::minimal_pattern));
        LOG_INFO(log, "event {}", std::string_view {payload});
        while (log.poll()) {}
        log.flush();
    }
#if INK_LOG_ENABLE_LEGACY_RAW_SKIP
    REQUIRE(pattern_calls() == 0);
#else
    REQUIRE(pattern_calls() == 1);
#endif
    const auto content = read_file(path);
    REQUIRE(!content.empty());
    REQUIRE(content.find("\"level\":\"INFO\"") != std::string::npos);
    REQUIRE(content.find("\"thread\":\"step11-json\"") != std::string::npos);
    REQUIRE(content.find("\"time\":\"") != std::string::npos);
    REQUIRE(content.find("quote \\\" slash \\\\ tab \\t ctrl \\u0001 newline \\n tail") !=
            std::string::npos);
    std::remove(path.c_str());
}

TEST_CASE("Step11 sink lifecycle, exception recovery, flush/sync and requirements called once",
          "[step11][runtime][lifecycle]")
{
    PatternHookGuard hook;
    auto state = std::make_shared<ProbeState>();
    auto sink = std::make_shared<ProbeRuntimeSink>(state, rendered_req());
    std::weak_ptr<ProbeRuntimeSink> weak = sink;
    std::string errors;
    state->throw_line_once.store(true, std::memory_order_release);
    {
        auto log = ink_log::async(
            "step11_lifecycle",
            {ink_log::runtime_sink(sink)},
            async_opts(ink_log::PatternPreset::minimal_pattern));
        sink.reset();
        log.set_error_handler([&](std::string_view text) { errors.append(text); });
        LOG_INFO(log, "first {}", 1);
        LOG_INFO(log, "second {}", 2);
        while (log.poll()) {}
        log.flush();
        log.sync();
        log.stop();
        // stop 后提交为 no-op；重复 flush/sync/stop 安全。
        LOG_INFO(log, "after stop");
        while (log.poll()) {}
        log.flush();
        log.sync();
        log.stop();
        REQUIRE(state->requirements_calls.load() == 1);
        REQUIRE(errors.find("step11 sink line boom") != std::string::npos);
        REQUIRE(state->line_calls.load() == 1); // first 抛异常未计，第二条写出，stop 后 no-op
        REQUIRE(state->line_output == "INFO: second 2\n");
        REQUIRE(state->flush_calls.load() >= 1);
        REQUIRE(state->sync_calls.load() >= 1);
        auto copy = log;
        REQUIRE(copy.valid());
        REQUIRE(!weak.expired());
    }
    REQUIRE(weak.expired());
    REQUIRE(state->destructor_calls.load() == 1);
}
