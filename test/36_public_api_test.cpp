#include "../log.hpp"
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
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#ifdef _WIN32
    #include <fcntl.h>
    #include <io.h>
#elif defined(__unix__) || defined(__APPLE__)
    #include <unistd.h>
#endif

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

void remove_path(const std::string& path)
{
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
}

std::string read_file(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    std::string out((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return out;
}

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

struct CaptureState
{
    std::mutex mutex;
    std::string output;
    std::atomic<std::size_t> requirements_calls {0};
    std::atomic<std::size_t> record_calls {0};
    std::atomic<std::size_t> line_calls {0};
    std::atomic<std::size_t> flush_calls {0};
    std::atomic<std::size_t> sync_calls {0};
    const char* last_line_data = nullptr;
    const char* last_record_message_data = nullptr;
    std::size_t last_size = 0;
    std::string last_record_message;
    std::string last_record_logger;
    std::string last_record_thread;
    std::string last_record_source;
    std::uint64_t last_record_thread_id = 0;
    LogLevel last_record_level = LogLevel::trace;
    bool last_record_had_event_time = false;

    void reset()
    {
        const std::lock_guard lk {mutex};
        output.clear();
    }

    std::string copy_output()
    {
        const std::lock_guard lk {mutex};
        return output;
    }
};

// 可配置自定义 RuntimeSink：用于 requirements 计数、raw/rendered、颜色与多 Sink 测试。
class CaptureRuntimeSink final : public ink_log::RuntimeSink
{
public:
    CaptureRuntimeSink(std::shared_ptr<CaptureState> state,
                       SinkRequirements requirements,
                       bool add_color = false)
        : state_(std::move(state)), requirements_(requirements), add_color_(add_color)
    {}

    [[nodiscard]] SinkRequirements requirements() const noexcept override
    {
        state_->requirements_calls.fetch_add(1, std::memory_order_relaxed);
        return requirements_;
    }

    void write_record(const LogRecordView& record, const ErrorHandler&) noexcept override
    {
        try
        {
            state_->record_calls.fetch_add(1, std::memory_order_relaxed);
            state_->last_record_message_data = record.message.data();
            if (record.valid)
            {
                const std::lock_guard lk {state_->mutex};
                state_->last_record_message.assign(record.message);
                state_->last_record_logger.assign(record.logger_name);
                state_->last_record_thread.assign(record.producer_thread_name);
                state_->last_record_source.assign(record.source.is_preformatted()
                                                      ? record.source.preformatted
                                                      : std::string_view {"<source_location>"});
                state_->last_record_thread_id = record.producer_thread_id;
                state_->last_record_level = record.level;
                state_->last_record_had_event_time = record.event_time != nullptr;
                state_->output.append(record.message);
                state_->output.push_back('\n');
            }
        }
        catch (...)
        {}
    }

    void write_line(const RenderedLine& line, const ErrorHandler&) noexcept override
    {
        try
        {
            state_->line_calls.fetch_add(1, std::memory_order_relaxed);
            state_->last_line_data = line.data;
            state_->last_size = line.size;
            const std::lock_guard lk {state_->mutex};
            if (add_color_) { state_->output.append("\x1b[32m"); }
            state_->output.append(line.view());
            if (add_color_) { state_->output.append("\x1b[0m"); }
        }
        catch (...)
        {}
    }

    void flush(const ErrorHandler&) noexcept override
    { state_->flush_calls.fetch_add(1, std::memory_order_relaxed); }

    void sync(const ErrorHandler&) noexcept override
    { state_->sync_calls.fetch_add(1, std::memory_order_relaxed); }

private:
    std::shared_ptr<CaptureState> state_;
    SinkRequirements requirements_;
    bool add_color_ = false;
};

SinkRequirements rendered_requirements()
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

SinkRequirements raw_requirements()
{
    return SinkRequirements {
        .fields = field_bit(LogField::time) | field_bit(LogField::message) |
                  field_bit(LogField::thread_name) | field_bit(LogField::thread_id),
        .mode = SinkMode::raw_record,
        .time_source = TimeSource::event_time,
        .needs_producer_event_time = true,
        .needs_producer_thread = true,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
}

class NoAllocRuntimeSink final : public ink_log::RuntimeSink
{
public:
    [[nodiscard]] SinkRequirements requirements() const noexcept override
    { return rendered_requirements(); }
    void write_record(const LogRecordView&, const ErrorHandler&) noexcept override {}
    void write_line(const RenderedLine& line, const ErrorHandler&) noexcept override
    {
        ++writes;
        last_size = line.size;
    }
    void flush(const ErrorHandler&) noexcept override {}
    void sync(const ErrorHandler&) noexcept override {}

    std::size_t writes = 0;
    std::size_t last_size = 0;
};

class CountOnlyRuntimeSink final : public ink_log::RuntimeSink
{
public:
    [[nodiscard]] SinkRequirements requirements() const noexcept override
    { return rendered_requirements(); }
    void write_record(const LogRecordView&, const ErrorHandler&) noexcept override {}
    void write_line(const RenderedLine& line, const ErrorHandler&) noexcept override
    {
        last_size = line.size;
        writes.fetch_add(1, std::memory_order_relaxed);
    }
    void flush(const ErrorHandler&) noexcept override
    { flushes.fetch_add(1, std::memory_order_relaxed); }
    void sync(const ErrorHandler&) noexcept override
    { syncs.fetch_add(1, std::memory_order_relaxed); }

    std::atomic<std::size_t> writes {0};
    std::atomic<std::size_t> flushes {0};
    std::atomic<std::size_t> syncs {0};
    std::size_t last_size = 0;
};

class ThrowLegacySink
{
public:
    ThrowLegacySink(std::string& out, bool& throw_next) : out_(&out), throw_next_(&throw_next) {}

    void write(const FormattedMsg& msg, const ErrorHandler&)
    {
        if (throw_next_ != nullptr && *throw_next_)
        {
            *throw_next_ = false;
            throw std::runtime_error {"public legacy sink boom"};
        }
        out_->append(msg.view());
    }

    void flush(const ErrorHandler&) {}

private:
    std::string* out_;
    bool* throw_next_;
};

std::string capture_stdout(const std::function<void()>& fn)
{
#ifdef _WIN32
    std::fflush(stdout);
    int fds[2] {};
    REQUIRE(::_pipe(fds, 4096, _O_BINARY) == 0);
    const int saved = ::_dup(::_fileno(stdout));
    REQUIRE(saved >= 0);
    REQUIRE(::_dup2(fds[1], ::_fileno(stdout)) == 0);
    ::_close(fds[1]);

    fn();
    std::fflush(stdout);
    REQUIRE(::_dup2(saved, ::_fileno(stdout)) == 0);
    ::_close(saved);

    std::string out;
    char buf[256];
    for (;;)
    {
        const int n = ::_read(fds[0], buf, static_cast<unsigned>(sizeof(buf)));
        if (n <= 0) { break; }
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::_close(fds[0]);
    return out;
#elif defined(__unix__) || defined(__APPLE__)
    int fds[2];
    REQUIRE(::pipe(fds) == 0);
    const int saved = ::dup(STDOUT_FILENO);
    REQUIRE(saved >= 0);
    REQUIRE(::dup2(fds[1], STDOUT_FILENO) >= 0);
    ::close(fds[1]);

    fn();
    std::fflush(stdout);
    REQUIRE(::dup2(saved, STDOUT_FILENO) >= 0);
    ::close(saved);

    std::string out;
    char buf[256];
    for (;;)
    {
        const auto n = ::read(fds[0], buf, sizeof(buf));
        if (n <= 0) { break; }
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fds[0]);
    return out;
#else
    fn();
    return {};
#endif
}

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
void operator delete(void* p) noexcept
{ std::free(p); }
void operator delete[](void* p) noexcept
{ std::free(p); }
void operator delete(void* p, std::size_t) noexcept
{ std::free(p); }
void operator delete[](void* p, std::size_t) noexcept
{ std::free(p); }
#endif

namespace
{

static_assert(ink_log::AsyncOptions {}.queue_capacity == 256 * 1024);
static_assert(ink_log::AsyncOptions {}.overflow == ink_log::Overflow::drop);
static_assert(ink_log::AsyncOptions {}.polling == ink_log::Polling::balanced);
static_assert(ink_log::AsyncOptions {}.level == LogLevel::info);
static_assert(ink_log::AsyncOptions {}.pattern == ink_log::PatternPreset::default_pattern);
static_assert(ink_log::AsyncOptions {}.manual_pump == false);
static_assert(ink_log::SyncOptions {}.level == LogLevel::info);
static_assert(ink_log::SyncOptions {}.pattern == ink_log::PatternPreset::default_pattern);
static_assert(std::is_same_v<ink_log::RuntimeOptions, ink_log::AsyncOptions>);
static_assert(ink_log::Logger::is_async_engine);
static_assert(std::is_copy_constructible_v<ink_log::Logger>);
static_assert(std::is_move_constructible_v<ink_log::Logger>);
static_assert(!std::is_copy_constructible_v<ink_log::Runtime>);
static_assert(!std::is_copy_assignable_v<ink_log::Runtime>);

TEST_CASE("Step07A defaults and invalid construction semantics", "[public_api][step07a]")
{
    REQUIRE(ink_log::AsyncOptions {}.queue_capacity == 256 * 1024);
    REQUIRE(ink_log::AsyncOptions {}.overflow == ink_log::Overflow::drop);
    REQUIRE(ink_log::AsyncOptions {}.polling == ink_log::Polling::balanced);
    REQUIRE(ink_log::AsyncOptions {}.level == LogLevel::info);
    REQUIRE(ink_log::AsyncOptions {}.pattern == ink_log::PatternPreset::default_pattern);
    REQUIRE(ink_log::AsyncOptions {}.manual_pump == false);

    REQUIRE_THROWS_AS((ink_log::Runtime {ink_log::AsyncOptions {.queue_capacity = 0}}), LogError);
    REQUIRE_THROWS_AS((ink_log::Runtime {
                          ink_log::AsyncOptions {.polling = ink_log::Polling::low_latency}}),
                      LogError);
    REQUIRE_THROWS_AS((ink_log::Runtime {
                          ink_log::AsyncOptions {.polling = ink_log::Polling::power_saving}}),
                      LogError);
    const auto missing_parent = ink_log_test::unique_temp_dir("missing_dir_parent");
    const auto missing_file = (missing_parent / "missing_dir" / "file.log").string();
    REQUIRE_THROWS_AS((ink_log::Runtime {
                          ink_log::AsyncOptions {.queue_capacity = 4096},
                          {ink_log::file(missing_file.c_str())}}),
                      LogError);
    ink_log_test::cleanup_temp_path(missing_file);

    // 空自定义 SinkConfig 构造失败
    REQUIRE_THROWS_AS(ink_log::SinkConfig {std::shared_ptr<ink_log::RuntimeSink> {}}, LogError);

    // 配置构造失败后不泄漏，后续正常构造不受影响。
    const std::string path = temp_path("after_bad");
    remove_path(path);
    {
        auto log = ink_log::sync("after_bad",
                                 {ink_log::file(path, FileSink::Mode::Trunc)},
                                 {.pattern = ink_log::PatternPreset::minimal_pattern});
        LOG_INFO(log, "recovered");
    }
    REQUIRE(read_file(path) == "INFO: recovered\n");
    remove_path(path);
}

TEST_CASE("Step07A minimal sync and async examples produce expected output",
          "[public_api][step07a]")
{
    const std::string sync_path = temp_path("sync_min");
    const std::string async_path = temp_path("async_min");
    remove_path(sync_path);
    remove_path(async_path);
    {
        auto sync_log = ink_log::sync("sync_app",
                                      {ink_log::file(sync_path.c_str(), FileSink::Mode::Trunc)},
                                      {.pattern = ink_log::PatternPreset::minimal_pattern});
        REQUIRE(sync_log.valid());
        REQUIRE(sync_log.name() == "sync_app");
        REQUIRE(sync_log.poll() == false);
        sync_log.info("hello {}", 1);
        LOG_WARN(sync_log, "warn {}", 2);
        sync_log.flush();
        sync_log.sync();
    }
    REQUIRE(read_file(sync_path) == "INFO: hello 1\nWARN: warn 2\n");

    {
        auto async_log = ink_log::async("async_app",
                                        {ink_log::file(async_path.c_str(), FileSink::Mode::Trunc)},
                                        {.queue_capacity = 64 * 1024,
                                         .pattern = ink_log::PatternPreset::minimal_pattern});
        REQUIRE(async_log.valid());
        REQUIRE(async_log.name() == "async_app");
        async_log.info("hello {}", 1);
        LOG_WARN(async_log, "warn {}", 2);
        async_log.flush();
        async_log.sync();
    }
    REQUIRE(read_file(async_path) == "INFO: hello 1\nWARN: warn 2\n");
    remove_path(sync_path);
    remove_path(async_path);
}

TEST_CASE("Step07A default sink is console and default pattern is preserved",
          "[public_api][step07a]")
{
    const std::string out = capture_stdout(
        []()
        {
            auto log = ink_log::sync("default_console");
            LOG_INFO(log, "default {}", 7);
            log.flush();
        });
    REQUIRE(out.find("[INFO] default 7\n") != std::string::npos);

    const std::string out_async = capture_stdout(
        []()
        {
            auto log = ink_log::async("default_console_async");
            LOG_INFO(log, "default async\n");
            log.flush();
        });
    REQUIRE(out_async.find("[INFO] default async\n") != std::string::npos);
}

TEST_CASE("Step07A Runtime creates multiple loggers sharing backend and sinks",
          "[public_api][step07a]")
{
    auto state = std::make_shared<CaptureState>();
    auto sink = std::make_shared<CaptureRuntimeSink>(state, rendered_requirements());
    ink_log::Runtime runtime(ink_log::AsyncOptions {.queue_capacity = 32 * 1024,
                                                    .pattern =
                                                        ink_log::PatternPreset::minimal_pattern,
                                                    .manual_pump = true},
                             {ink_log::runtime_sink(sink)});
    REQUIRE(runtime.initialized());
    REQUIRE(runtime.queue_capacity() == 32 * 1024);
    REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);

    auto a = runtime.async_logger("a");
    auto b = runtime.async_logger("b");
    REQUIRE(a.name() == "a");
    REQUIRE(b.name() == "b");
    REQUIRE(a.valid());
    REQUIRE(b.valid());

    a.info("from a {}", 1);
    LOG_INFO(b, "from b {}", 2);
    // 共享同一 RuntimeState/Core：一次 poll/flush 消费两个句柄提交的记录。
    a.flush();
    REQUIRE(state->copy_output() == "INFO: from a 1\nINFO: from b 2\n");

    // 运行中追加 Sink/重新配置被明确拒绝。
    REQUIRE_THROWS_AS(runtime.async_logger("c", {ink_log::console()}), LogError);

    auto c = runtime.async_logger("c");
    LOG_INFO(c, "from c {}", 3);
    runtime.flush();
    REQUIRE(state->copy_output() == "INFO: from a 1\nINFO: from b 2\nINFO: from c 3\n");
    REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);
}

TEST_CASE("Step07A multi-sink sharing, custom RuntimeSink requirements count and color isolation",
          "[public_api][step07a]")
{
    auto plain_state = std::make_shared<CaptureState>();
    auto color_state = std::make_shared<CaptureState>();
    auto raw_state = std::make_shared<CaptureState>();
    auto plain = std::make_shared<CaptureRuntimeSink>(plain_state, rendered_requirements(), false);
    auto color = std::make_shared<CaptureRuntimeSink>(color_state, rendered_requirements(), true);
    auto raw = std::make_shared<CaptureRuntimeSink>(raw_state, raw_requirements(), false);

    const std::string path = temp_path("multi_sink");
    remove_path(path);
    {
        auto log = ink_log::async("multi",
                                  {ink_log::runtime_sink(plain),
                                   ink_log::runtime_sink(color),
                                   ink_log::runtime_sink(raw),
                                   ink_log::file(path.c_str(), FileSink::Mode::Trunc)},
                                  {.queue_capacity = 64 * 1024,
                                   .pattern = ink_log::PatternPreset::minimal_pattern,
                                   .manual_pump = true});

        constexpr int N = 5;
        for (int i = 0; i < N; ++i) { LOG_INFO(log, "multi {}", i); }
        // flush/sync 只应刷新 Sink，不重新查询 requirements()。
        log.flush();
        log.sync();
        log.flush();

        REQUIRE(plain_state->requirements_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(color_state->requirements_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(raw_state->requirements_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(plain_state->line_calls.load(std::memory_order_relaxed) == N);
        REQUIRE(color_state->line_calls.load(std::memory_order_relaxed) == N);
        REQUIRE(raw_state->record_calls.load(std::memory_order_relaxed) == N);
        REQUIRE(plain_state->flush_calls.load(std::memory_order_relaxed) >= 1);
        REQUIRE(plain_state->sync_calls.load(std::memory_order_relaxed) == 1);

        std::string expected_plain;
        std::string expected_color;
        std::string expected_raw;
        for (int i = 0; i < N; ++i)
        {
            expected_plain += std::format("INFO: multi {}\n", i);
            expected_color += std::format("\x1b[32mINFO: multi {}\n\x1b[0m", i);
            expected_raw += std::format("multi {}\n", i);
        }
        REQUIRE(plain_state->copy_output() == expected_plain);
        REQUIRE(color_state->copy_output() == expected_color);
        REQUIRE(raw_state->copy_output() == expected_raw);
        REQUIRE(plain_state->last_line_data != nullptr);
        REQUIRE(raw_state->last_record_message_data != nullptr);
        REQUIRE(read_file(path) == expected_plain);
    }
    remove_path(path);
}

TEST_CASE("Step07A old and new APIs produce byte-identical minimal text output",
          "[public_api][step07a]")
{
    const std::string old_sync_path = temp_path("old_sync");
    const std::string new_sync_path = temp_path("new_sync");
    const std::string old_async_path = temp_path("old_async");
    const std::string new_async_path = temp_path("new_async");
    remove_path(old_sync_path);
    remove_path(new_sync_path);
    remove_path(old_async_path);
    remove_path(new_async_path);

    {
        auto old_sync = sync_logger<ThreadSafe::False, "old_sync">() | MinimalPattern {} |
                        FileSink {old_sync_path.c_str(), FileSink::Mode::Trunc};
        auto new_sync = ink_log::sync("new_sync",
                                      {ink_log::file(new_sync_path.c_str(), FileSink::Mode::Trunc)},
                                      {.pattern = ink_log::PatternPreset::minimal_pattern});
        for (int i = 0; i < 4; ++i)
        {
            LOG_INFO(old_sync, "same {} \"quoted\" tail", i);
            LOG_INFO(new_sync, "same {} \"quoted\" tail", i);
        }
        LOG_WARN(old_sync, "line1\nline2 {}", 9);
        LOG_WARN(new_sync, "line1\nline2 {}", 9);
        old_sync.flush();
        new_sync.flush();
        new_sync.sync();

        auto old_async = async_logger<"old_async", 64 * 1024, QueueFullPolicy::Block>() |
                         ManualPump {} | MinimalPattern {} |
                         FileSink {old_async_path.c_str(), FileSink::Mode::Trunc};
        auto new_async =
            ink_log::async("new_async",
                           {ink_log::file(new_async_path.c_str(), FileSink::Mode::Trunc)},
                           {.queue_capacity = 64 * 1024,
                            .overflow = ink_log::Overflow::block,
                            .pattern = ink_log::PatternPreset::minimal_pattern,
                            .manual_pump = true});
        for (int i = 0; i < 4; ++i)
        {
            LOG_INFO(old_async, "same {} \"quoted\" tail", i);
            LOG_INFO(new_async, "same {} \"quoted\" tail", i);
        }
        LOG_WARN(old_async, "line1\nline2 {}", 9);
        LOG_WARN(new_async, "line1\nline2 {}", 9);
        old_async.flush();
        new_async.flush();
        new_async.sync();
    }

    REQUIRE(read_file(old_sync_path) == read_file(new_sync_path));
    REQUIRE(read_file(old_async_path) == read_file(new_async_path));
    remove_path(old_sync_path);
    remove_path(new_sync_path);
    remove_path(old_async_path);
    remove_path(new_async_path);
}

TEST_CASE("Step07A legacy and event JSON factories keep their distinct semantics",
          "[public_api][step07a]")
{
    ink_log::set_thread_name("step07a-json-producer");
    const std::string legacy_old_path = temp_path("json_legacy_old");
    const std::string legacy_new_path = temp_path("json_legacy_new");
    const std::string event_old_path = temp_path("json_event_old");
    const std::string event_new_path = temp_path("json_event_new");
    for (const auto* p : {&legacy_old_path, &legacy_new_path, &event_old_path, &event_new_path})
    {
        remove_path(*p);
    }
    const std::string payload = "quote \" slash \\ tab \t ctrl \x01 newline \n tail";

    {
        auto old_legacy = async_logger<"json_legacy_old", 64 * 1024, QueueFullPolicy::Block>() |
                          ManualPump {} | MinimalPattern {} |
                          JsonSink {legacy_old_path.c_str(), JsonSink::Mode::Trunc};
        auto new_legacy =
            ink_log::async("json_legacy_new",
                           {ink_log::json(legacy_new_path.c_str(), JsonSink::Mode::Trunc)},
                           {.queue_capacity = 64 * 1024,
                            .overflow = ink_log::Overflow::block,
                            .pattern = ink_log::PatternPreset::minimal_pattern,
                            .manual_pump = true});

        auto old_event = async_logger<"json_event_old", 64 * 1024, QueueFullPolicy::Block>() |
                         ManualPump {} | MinimalPattern {} |
                         JsonEventSink {event_old_path.c_str(), JsonEventSink::Mode::Trunc};
        auto new_event = ink_log::async("json_event_new",
                                        {ink_log::json_event(event_new_path.c_str(),
                                                             JsonEventSink::Mode::Trunc)},
                                        {.queue_capacity = 64 * 1024,
                                         .overflow = ink_log::Overflow::block,
                                         .pattern = ink_log::PatternPreset::minimal_pattern,
                                         .manual_pump = true});

        LOG_INFO(old_legacy, "{}", std::string_view {payload});
        LOG_INFO(new_legacy, "{}", std::string_view {payload});
        LOG_INFO(old_event, "{}", std::string_view {payload});
        LOG_INFO(new_event, "{}", std::string_view {payload});
        old_legacy.flush();
        new_legacy.flush();
        old_event.flush();
        new_event.flush();
    }

    const auto old_legacy_lines = read_lines(legacy_old_path);
    const auto new_legacy_lines = read_lines(legacy_new_path);
    const auto old_event_lines = read_lines(event_old_path);
    const auto new_event_lines = read_lines(event_new_path);
    REQUIRE(old_legacy_lines.size() == 1);
    REQUIRE(new_legacy_lines.size() == 1);
    REQUIRE(old_event_lines.size() == 1);
    REQUIRE(new_event_lines.size() == 1);

    REQUIRE(normalize_json_fields(old_legacy_lines[0]) ==
            normalize_json_fields(new_legacy_lines[0]));
    REQUIRE(json_field_raw(old_legacy_lines[0], "msg") ==
            json_field_raw(new_legacy_lines[0], "msg"));
    REQUIRE(json_field_raw(old_legacy_lines[0], "thread") == "step07a-json-producer");
    REQUIRE(json_field_raw(new_legacy_lines[0], "thread") == "step07a-json-producer");

    REQUIRE(normalize_json_fields(old_event_lines[0]) == normalize_json_fields(new_event_lines[0]));
    REQUIRE(json_field_raw(old_event_lines[0], "msg") == json_field_raw(new_event_lines[0], "msg"));
    REQUIRE(json_field_raw(old_event_lines[0], "thread") == "step07a-json-producer");
    REQUIRE(json_field_raw(new_event_lines[0], "thread") == "step07a-json-producer");

    for (const auto* p : {&legacy_old_path, &legacy_new_path, &event_old_path, &event_new_path})
    {
        remove_path(*p);
    }
}

TEST_CASE("Step07A Logger copy, move, class member and destruction semantics",
          "[public_api][step07a]")
{
    auto state = std::make_shared<CaptureState>();
    auto sink = std::make_shared<CaptureRuntimeSink>(state, rendered_requirements());

    struct Holder
    {
        ink_log::Logger log;
        explicit Holder(ink_log::Logger l) : log(std::move(l)) {}
    };

    {
        auto first = ink_log::async("copy_move",
                                    {ink_log::runtime_sink(sink)},
                                    {.queue_capacity = 32 * 1024,
                                     .pattern = ink_log::PatternPreset::minimal_pattern,
                                     .manual_pump = true});
        auto copy = first;
        REQUIRE(copy.valid());
        REQUIRE(copy.name() == first.name());
        first.info("from first {}", 1);
        copy.info("from copy {}", 2);
        first = ink_log::Logger {};
        REQUIRE(!first.valid());
        copy.flush();
        REQUIRE(state->copy_output() == "INFO: from first 1\nINFO: from copy 2\n");

        // 类成员保存 + 移动构造 + 移动赋值
        Holder holder {std::move(copy)};
        REQUIRE(!copy.valid());
        holder.log.info("from member {}", 3);
        ink_log::Logger moved = std::move(holder.log);
        REQUIRE(moved.valid());
        moved.info("from moved {}", 4);
        ink_log::Logger assigned;
        assigned = std::move(moved);
        assigned.info("from assigned {}", 5);
        REQUIRE(!moved.valid());
        // moved-from 句柄调用均为安全 no-op
        moved.flush();
        moved.info("ignored");
        assigned.flush();
        REQUIRE(state->copy_output() ==
                "INFO: from first 1\nINFO: from copy 2\nINFO: from member 3\n"
                "INFO: from moved 4\nINFO: from assigned 5\n");
        REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);
    }

    // Logger 析构不停止共享 Runtime：Runtime 仍能创建/使用其他句柄并排空旧消息。
    auto shared_state = std::make_shared<CaptureState>();
    auto shared_sink = std::make_shared<CaptureRuntimeSink>(shared_state, rendered_requirements());
    ink_log::Runtime runtime(ink_log::AsyncOptions {.queue_capacity = 32 * 1024,
                                                    .pattern =
                                                        ink_log::PatternPreset::minimal_pattern,
                                                    .manual_pump = true},
                             {ink_log::runtime_sink(shared_sink)});
    {
        auto scoped = runtime.async_logger("scoped");
        scoped.info("pending from scoped {}", 1);
    } // Logger 析构，Runtime 未停止
    REQUIRE(shared_state->copy_output().empty());
    auto later = runtime.async_logger("later");
    later.info("after scoped {}", 2);
    runtime.flush();
    REQUIRE(shared_state->copy_output() == "INFO: pending from scoped 1\nINFO: after scoped 2\n");
    REQUIRE(shared_state->requirements_calls.load(std::memory_order_relaxed) == 1);
}

TEST_CASE("Step07A last handle destruction flushes; Runtime destruction drains and stops",
          "[public_api][step07a]")
{
    const std::string path = temp_path("lifetime");
    remove_path(path);
    {
        auto log = ink_log::async("standalone_lifetime",
                                  {ink_log::file(path.c_str(), FileSink::Mode::Trunc)},
                                  {.queue_capacity = 32 * 1024,
                                   .pattern = ink_log::PatternPreset::minimal_pattern,
                                   .manual_pump = true});
        LOG_INFO(log, "standalone pending {}", 1);
        // 不显式 flush；最后一个 Logger 句柄释放时 RuntimeState 析构 stop/flush。
    }
    REQUIRE(read_file(path) == "INFO: standalone pending 1\n");
    remove_path(path);

    // Runtime 析构先停止生产、排空、刷新，再释放；外部 Logger 句柄之后的新日志为 no-op。
    const std::string path2 = temp_path("runtime_dtor");
    remove_path(path2);
    std::optional<ink_log::Logger> handle;
    {
        ink_log::Runtime runtime(ink_log::AsyncOptions {.queue_capacity = 32 * 1024,
                                                        .pattern =
                                                            ink_log::PatternPreset::minimal_pattern,
                                                        .manual_pump = true},
                                 {ink_log::file(path2.c_str(), FileSink::Mode::Trunc)});
        handle.emplace(runtime.async_logger("survivor"));
        handle->info("before runtime dtor {}", 1);
    } // Runtime 析构：stop + drain + flush
    REQUIRE(read_file(path2) == "INFO: before runtime dtor 1\n");
    REQUIRE(handle->valid());
    handle->info("after runtime dtor {}", 2); // accepting=false -> no-op
    handle->flush();
    handle->sync();
    handle->stop();
    handle->stop();
    REQUIRE(read_file(path2) == "INFO: before runtime dtor 1\n");
    handle.reset();
    REQUIRE(read_file(path2) == "INFO: before runtime dtor 1\n");
    remove_path(path2);

    // 显式幂等 stop + 停止后提交 no-op
    const std::string path3 = temp_path("explicit_stop");
    remove_path(path3);
    {
        auto log = ink_log::async("explicit_stop",
                                  {ink_log::file(path3.c_str(), FileSink::Mode::Trunc)},
                                  {.pattern = ink_log::PatternPreset::minimal_pattern,
                                   .manual_pump = true});
        LOG_INFO(log, "before stop {}", 1);
        log.stop();
        log.stop();
        LOG_INFO(log, "after stop {}", 2);
        log.flush();
        REQUIRE(read_file(path3) == "INFO: before stop 1\n");
        log.sync();
    }
    remove_path(path3);
}

TEST_CASE("Step07A construction exceptions and legacy sink adapter error recovery",
          "[public_api][step07a]")
{
    std::string captured;
    bool throw_next = false;
    auto legacy = std::make_shared<ThrowLegacySink>(captured, throw_next);
    auto config = ink_log::sink(*legacy);
    std::string errors;
    auto log = ink_log::async("legacy_throw",
                              {std::move(config)},
                              {.queue_capacity = 32 * 1024,
                               .pattern = ink_log::PatternPreset::minimal_pattern,
                               .manual_pump = true});
    log.set_error_handler([&](std::string_view text) { errors.append(text); });

    throw_next = true;
    LOG_INFO(log, "boom {}", 1);
    log.flush();
    REQUIRE(captured.empty());
    REQUIRE(errors.find("public legacy sink boom") != std::string::npos);

    LOG_INFO(log, "recovered {}", 2);
    log.flush();
    REQUIRE(captured == "INFO: recovered 2\n");
}

TEST_CASE("Step07A public hot path performs no heap allocation", "[public_api][step07a]")
{
    auto sink = std::make_shared<NoAllocRuntimeSink>();
    auto log = ink_log::async("alloc_public",
                              {ink_log::runtime_sink(sink)},
                              {.queue_capacity = 64 * 1024,
                               .pattern = ink_log::PatternPreset::minimal_pattern,
                               .manual_pump = true});
    LOG_INFO(log, "warm {}", 1);
    log.flush();
    REQUIRE(sink->writes == 1);

    if (!kAllocCountingSupported) { SKIP("allocation counting is incompatible with ASAN/TSAN"); }

    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocations = true;
    constexpr int N = 50;
    for (int i = 0; i < N; ++i) { LOG_INFO(log, "alloc {}", i); }
    log.flush();
    g_track_allocations = false;
    REQUIRE(g_alloc_count.load(std::memory_order_relaxed) == 0);
    REQUIRE(sink->writes == static_cast<std::size_t>(N + 1));
}

TEST_CASE("Step07A concurrent flush sync stop and log submission", "[public_api][step07a]")
{
    auto sink = std::make_shared<CountOnlyRuntimeSink>();
    const std::string path = temp_path("concurrent");
    remove_path(path);
    auto log = ink_log::async("concurrent",
                              {ink_log::runtime_sink(sink),
                               ink_log::file(path.c_str(), FileSink::Mode::Trunc)},
                              {.queue_capacity = 512 * 1024,
                               .overflow = ink_log::Overflow::block,
                               .pattern = ink_log::PatternPreset::minimal_pattern});

    // 先写入一批并 flush，保证并发 stop 场景至少有确定已交付的消息。
    for (int i = 0; i < 10; ++i) { LOG_INFO(log, "producer initial msg {}", i); }
    log.flush();
    sink->writes.store(0, std::memory_order_relaxed);

    constexpr int kProducers = 4;
    constexpr int kPerProducer = 100;
    std::atomic<int> ready {0};
    std::atomic<bool> go {false};
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p)
    {
        producers.emplace_back(
            [&, p]
            {
                ready.fetch_add(1, std::memory_order_release);
                while (!go.load(std::memory_order_acquire)) { std::this_thread::yield(); }
                for (int i = 0; i < kPerProducer; ++i)
                {
                    LOG_INFO(log, "producer {} msg {}", p, i);
                }
            });
    }
    while (ready.load(std::memory_order_acquire) < kProducers) { std::this_thread::yield(); }
    go.store(true, std::memory_order_release);

    std::vector<std::thread> control;
    control.emplace_back(
        [&]
        {
            for (int i = 0; i < 40; ++i) { log.flush(); }
        });
    control.emplace_back(
        [&]
        {
            for (int i = 0; i < 15; ++i) { log.sync(); }
        });
    control.emplace_back(
        [&]
        {
            log.stop();
            log.stop();
        });
    control.emplace_back([&] { log.stop(); });
    for (auto& t : producers) { t.join(); }
    for (auto& t : control) { t.join(); }
    log.flush();
    log.stop();

    const auto lines = read_lines(path);
    std::size_t valid = 0;
    for (const auto& line : lines)
    {
        if (line.starts_with("INFO: ") && line.find(" msg ") != std::string::npos) { ++valid; }
    }
    REQUIRE(valid == lines.size());
    REQUIRE(sink->syncs.load(std::memory_order_relaxed) >= 1);
    REQUIRE(sink->writes.load(std::memory_order_relaxed) <=
            static_cast<std::size_t>(kProducers * kPerProducer));
    // 停止后提交必须为 no-op，且不再增长。
    const auto before = read_lines(path).size();
    LOG_INFO(log, "after stop should be ignored");
    log.flush();
    REQUIRE(read_lines(path).size() == before);
    remove_path(path);
}

TEST_CASE("Step07A queue options map to drop/block behavior", "[public_api][step07a]")
{
    // Drop：小 ring、ManualPump 不消费；确定性丢帧且错误可观察。
    auto drop_state = std::make_shared<CaptureState>();
    auto drop_sink = std::make_shared<CaptureRuntimeSink>(drop_state, rendered_requirements());
    std::string errors;
    {
        auto log = ink_log::async("drop_public",
                                  {ink_log::runtime_sink(drop_sink)},
                                  {.queue_capacity = 4096,
                                   .overflow = ink_log::Overflow::drop,
                                   .pattern = ink_log::PatternPreset::minimal_pattern,
                                   .manual_pump = true});
        log.set_error_handler([&](std::string_view text) { errors.append(text); });
        const std::string payload(256, 'd');
        for (int i = 0; i < 100; ++i) { LOG_INFO(log, "{}", std::string_view {payload}); }
        log.flush();
        REQUIRE(drop_state->line_calls.load(std::memory_order_relaxed) > 0);
        REQUIRE(drop_state->line_calls.load(std::memory_order_relaxed) < 100);
        REQUIRE(errors.find("dropped") != std::string::npos);
    }

    // Block：小 ring + 后台线程；全部消息完整交付。
    auto block_state = std::make_shared<CaptureState>();
    auto block_sink = std::make_shared<CaptureRuntimeSink>(block_state, rendered_requirements());
    {
        auto log = ink_log::async("block_public",
                                  {ink_log::runtime_sink(block_sink)},
                                  {.queue_capacity = 4096,
                                   .overflow = ink_log::Overflow::block,
                                   .pattern = ink_log::PatternPreset::minimal_pattern});
        constexpr int N = 300;
        for (int i = 0; i < N; ++i) { LOG_INFO(log, "block {}", i); }
        log.flush();
        REQUIRE(block_state->line_calls.load(std::memory_order_relaxed) == N);
    }
}

TEST_CASE("Step07A poll, flush and sync semantics are distinct", "[public_api][step07a]")
{
    auto state = std::make_shared<CaptureState>();
    auto sink = std::make_shared<CaptureRuntimeSink>(state, rendered_requirements());
    auto log = ink_log::async("semantics",
                              {ink_log::runtime_sink(sink)},
                              {.queue_capacity = 32 * 1024,
                               .pattern = ink_log::PatternPreset::minimal_pattern,
                               .manual_pump = true});

    LOG_INFO(log, "one {}", 1);
    REQUIRE(state->line_calls.load(std::memory_order_relaxed) == 0);
    // poll 只消费/写出，不刷新用户态缓冲（Sink::flush 尚未调用）。
    REQUIRE(log.poll() == true);
    REQUIRE(state->line_calls.load(std::memory_order_relaxed) == 1);
    REQUIRE(state->copy_output() == "INFO: one 1\n");
    REQUIRE(state->flush_calls.load(std::memory_order_relaxed) == 0);
    REQUIRE(log.poll() == false);

    LOG_INFO(log, "two {}", 2);
    log.flush(); // 消费剩余消息并刷新 Sink
    REQUIRE(state->line_calls.load(std::memory_order_relaxed) == 2);
    REQUIRE(state->flush_calls.load(std::memory_order_relaxed) >= 1);

    const auto flush_before = state->flush_calls.load(std::memory_order_relaxed);
    log.sync(); // sync 在刷新语义之外调用 Sink::sync
    REQUIRE(state->sync_calls.load(std::memory_order_relaxed) == 1);
    REQUIRE(state->flush_calls.load(std::memory_order_relaxed) >= flush_before);
}

TEST_CASE("Step07A rotating_file factory and overload compile/use", "[public_api][step07a]")
{
    const std::string base = temp_path("rot");
    const auto prefix = std::filesystem::path(base).stem().string();
    auto cleanup = [&]()
    {
        std::error_code ec;
        const auto dir = std::filesystem::path(base).parent_path();
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
        {
            if (entry.path().filename().string().starts_with(prefix))
            {
                std::filesystem::remove(entry.path(), ec);
            }
        }
    };
    cleanup();
    RotatingFileSink::Config cfg;
    cfg.max_file_size = 200;
    cfg.max_backup_files = 5;
    cfg.flush_interval = std::chrono::milliseconds(0);
    {
        auto log = ink_log::sync("rot",
                                 {ink_log::rotating_file(base.c_str(), cfg)},
                                 {.pattern = ink_log::PatternPreset::minimal_pattern});
        for (int i = 0; i < 20; ++i) { LOG_INFO(log, "rotating payload {} XXXXX", i); }
        log.flush();
    }
    std::size_t files = 0;
    std::error_code ec;
    const auto dir = std::filesystem::path(base).parent_path();
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
    {
        if (entry.path().filename().string().starts_with(prefix)) { ++files; }
    }
    REQUIRE(files >= 2);
    cleanup();

    const std::string out = capture_stdout(
        []()
        {
            auto log = ink_log::async("opts_only",
                                      ink_log::AsyncOptions {
                                          .queue_capacity = 32 * 1024,
                                          .pattern = ink_log::PatternPreset::minimal_pattern});
            LOG_INFO(log, "opts {}", 1);
            log.flush();
        });
    REQUIRE(out == "INFO: opts 1\n");
}

TEST_CASE("Step07A Runtime owns sink lifetime and raw record view survives producer exit",
          "[public_api][step07a]")
{
    auto state = std::make_shared<CaptureState>();
    auto sink = std::make_shared<CaptureRuntimeSink>(state, raw_requirements());
    std::weak_ptr<ink_log::RuntimeSink> weak_sink = sink;
    std::optional<ink_log::Logger> surviving;
    {
        ink_log::Runtime runtime(ink_log::AsyncOptions {.queue_capacity = 32 * 1024,
                                                        .pattern =
                                                            ink_log::PatternPreset::minimal_pattern,
                                                        .manual_pump = true},
                                 {ink_log::runtime_sink(sink)});
        sink.reset();
        REQUIRE(!weak_sink.expired()); // Runtime 拥有 Sink
        auto log = runtime.async_logger("raw_owner");
        surviving.emplace(log);
        log.set_error_handler([](std::string_view) {});

        ink_log::set_thread_name("step07a-raw-producer");
        std::uint64_t producer_tid = 0;
        std::thread producer(
            [&]
            {
                ink_log::set_thread_name("step07a-gone-thread");
                producer_tid = thread_numeric_id();
                LOG_INFO(log, "raw view {}", 9);
            });
        producer.join();

        // 延迟 ManualPump 消费：视图/帧快照生命周期仍有效，Sink 只在回调内复制内容。
        log.flush();
        REQUIRE(state->record_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(state->copy_output() == "raw view 9\n");
        REQUIRE(state->last_record_message == "raw view 9");
        // Step07A 不改变帧布局：Logger 句柄 name() 是运行时标签，
        // 默认 Pattern/记录 logger_name 沿用内部固定名称 "runtime"。
        REQUIRE(log.name() == "raw_owner");
        REQUIRE(state->last_record_logger == "runtime");
        REQUIRE(state->last_record_thread == "step07a-gone-thread");
        REQUIRE(state->last_record_thread_id == producer_tid);
        REQUIRE(state->last_record_level == LogLevel::info);
        REQUIRE(state->last_record_source.find("36_public_api_test.cpp") != std::string::npos);
        REQUIRE(state->last_record_had_event_time);
        REQUIRE(state->last_record_message_data != nullptr);

        // Logger 句柄在 Runtime 析构后仍持有共享状态/Sink，直到最后一个句柄释放。
    }
    REQUIRE(!weak_sink.expired());
    surviving->info("after runtime");
    surviving->flush();
    surviving->stop();
    surviving.reset();
    REQUIRE(weak_sink.expired());
}

TEST_CASE("Step07A SinkConfig copy/move ownership and null/exception path", "[public_api][step07a]")
{
    auto state = std::make_shared<CaptureState>();
    auto sink = std::make_shared<CaptureRuntimeSink>(state, rendered_requirements());
    auto cfg = ink_log::runtime_sink(sink);
    auto cfg_copy = cfg;
    auto cfg_move = std::move(cfg_copy);
    REQUIRE(cfg_move.sink() == cfg.sink());
    REQUIRE(cfg_move.sink().use_count() >= 2);
    const std::string path = temp_path("owned_sink");
    remove_path(path);
    {
        auto log = ink_log::sync("owned_sink",
                                 {cfg_move, ink_log::file(path.c_str(), FileSink::Mode::Trunc)},
                                 {.pattern = ink_log::PatternPreset::minimal_pattern});
        LOG_INFO(log, "owned {}", 1);
        log.flush();
    }
    REQUIRE(state->copy_output() == "INFO: owned 1\n");
    REQUIRE(read_file(path) == "INFO: owned 1\n");
    REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);
    remove_path(path);
}

} // namespace
