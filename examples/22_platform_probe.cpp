// Step 14 / 0.3-3 cross-platform runtime probe.
// 通过公开安装头路径 <ink_log/log.hpp> 覆盖：旧模板 sync/async、新 Runtime/Logger、
// File/Rotating/Json/JsonEvent/Console Sink、ManualPump、raw/rendered/mixed、
// flush/sync/stop、Block/Drop、线程名/ID、process_id/time 时区、SPSC 映射和异常恢复。
#include <ink_log/log.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace
{
int g_failures = 0;
#define PROBE_CHECK(cond, msg) do { if (!(cond)) { std::printf("PROBE_FAIL: %s\n", msg); ++g_failures; } } while (false)

std::string read_file(const std::filesystem::path& p)
{
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::filesystem::path rotating_path(const std::filesystem::path& base, std::size_t index)
{
    auto p = base.parent_path();
    p /= base.stem().string() + "-" + std::to_string(index) + base.extension().string();
    return p;
}

FormattedMsg make_msg(std::string_view text)
{
    FormattedMsg m {};
    m.level = LogLevel::info;
    const std::string_view h = "INFO: ";
    m.header_len = static_cast<int>(h.size());
    std::memcpy(m.buf, h.data(), h.size());
    std::memcpy(m.buf + h.size(), text.data(), text.size());
    m.buf[h.size() + text.size()] = '\n';
    m.total_len = static_cast<int>(h.size() + text.size() + 1);
    return m;
}

struct CaptureState
{
    std::string raw;
    std::string rendered;
    std::atomic<std::size_t> raw_calls {0};
    std::atomic<std::size_t> line_calls {0};
};

class RawCaptureSink final : public ink_log::RuntimeSink
{
public:
    explicit RawCaptureSink(std::shared_ptr<CaptureState> s) : state_(std::move(s)) {}
    SinkRequirements requirements() const noexcept override
    {
        return SinkRequirements {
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
    }
    void write_record(const LogRecordView& record, const ErrorHandler&) override
    {
        state_->raw_calls.fetch_add(1, std::memory_order_relaxed);
        state_->raw.append(record.message);
        state_->raw.push_back('\n');
    }
    void write_line(const RenderedLine&, const ErrorHandler&) override {}
    void flush(const ErrorHandler&) override {}
    void sync(const ErrorHandler& h) override { flush(h); }
private:
    std::shared_ptr<CaptureState> state_;
};

class RenderedCaptureSink final : public ink_log::RuntimeSink
{
public:
    explicit RenderedCaptureSink(std::shared_ptr<CaptureState> s) : state_(std::move(s)) {}
    SinkRequirements requirements() const noexcept override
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
    void write_record(const LogRecordView&, const ErrorHandler&) override {}
    void write_line(const RenderedLine& line, const ErrorHandler&) override
    {
        state_->line_calls.fetch_add(1, std::memory_order_relaxed);
        state_->rendered.append(line.view());
    }
    void flush(const ErrorHandler&) override {}
    void sync(const ErrorHandler& h) override { flush(h); }
private:
    std::shared_ptr<CaptureState> state_;
};

struct ThrowArg {};

} // namespace

template <>
struct std::formatter<ThrowArg, char>
{
    template <typename Ctx>
    constexpr auto parse(Ctx& ctx) const noexcept
    { return ctx.begin(); }

    template <typename Ctx>
    auto format(const ThrowArg&, Ctx& ctx) const -> typename Ctx::iterator
    {
        (void)ctx;
        throw std::runtime_error {"platform probe formatter boom"};
    }
};

int main()
{
    ink_log::set_thread_name("ink-probe");
    const auto root = std::filesystem::temp_directory_path() /
                      ("ink_log_platform_probe_" +
                       std::to_string(static_cast<long long>(
                           std::chrono::steady_clock::now().time_since_epoch().count())));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    ink_log::AsyncOptions opts;
    opts.queue_capacity = 64 * 1024;
    opts.overflow = ink_log::Overflow::block;
    opts.pattern = ink_log::PatternPreset::minimal_pattern;
    opts.manual_pump = true;

    // 1) old SyncLogger + FileSink
    {
        const auto path = (root / "legacy_sync.log").string();
        {
            SyncLogger<MinimalPattern, SinkList<FileSink>, ThreadSafe::False, "probe_sync">
                log {FileSink {path.c_str(), FileSink::Mode::Trunc}};
            LOG_INFO(log, "legacy sync {}", 1);
            log.flush();
            log.sync();
            log.stop();
        }
        PROBE_CHECK(read_file(path) == "INFO: legacy sync 1\n", "legacy sync FileSink output");
    }

    // 2) old AsyncLogger + ManualPump + FileSink
    {
        const auto path = (root / "legacy_async.log").string();
        using OldAsync = AsyncLogger<MinimalPattern, SinkList<FileSink>, "probe_old_async">;
        {
            OldAsync log {OldAsync::ManualPumpTag {},
                          FileSink {path.c_str(), FileSink::Mode::Trunc}};
            LOG_INFO(log, "legacy async {}", 2);
            while (log.poll()) {}
            log.flush();
            log.sync();
            log.stop();
        }
        PROBE_CHECK(read_file(path) == "INFO: legacy async 2\n", "legacy async ManualPump output");
    }

    // 3) new Runtime/Logger ManualPump + FileSink + method-style API + flush/sync/stop
    {
        const auto path = (root / "public_runtime.log").string();
        {
            ink_log::Runtime runtime(opts, {ink_log::file(path.c_str(), FileSink::Mode::Trunc)});
            auto log = runtime.async_logger("probe_runtime");
            PROBE_CHECK(log.valid() && log.name() == "probe_runtime", "public logger handle");
            LOG_INFO(log, "public runtime {}", 3);
            log.info("method {}", 4);
            while (log.poll()) {}
            log.flush();
            log.sync();
            runtime.stop();
        }
        PROBE_CHECK(read_file(path) == "INFO: public runtime 3\nINFO: method 4\n",
                    "public runtime FileSink output");
    }

    // 4) RotatingFileSink + flush_interval=0 public async ManualPump
    {
        const auto base = root / "rotating.log";
        RotatingFileSink::Config cfg;
        cfg.max_file_size = 0;
        cfg.max_backup_files = 0;
        cfg.flush_interval = std::chrono::milliseconds(0);
        {
            auto log = ink_log::async("probe_rotating",
                                      {ink_log::rotating_file(base.string().c_str(), cfg)},
                                      opts);
            LOG_INFO(log, "rotating {}", 5);
            while (log.poll()) {}
            log.flush();
            log.sync();
            log.stop();
        }
        const auto actual = rotating_path(base, 1);
        PROBE_CHECK(read_file(actual) == "INFO: rotating 5\n", "RotatingFileSink output");
    }

    // 5) legacy JsonSink + JsonEventSink
    {
        const auto legacy = (root / "json_legacy.jsonl").string();
        const auto event = (root / "json_event.jsonl").string();
        {
            auto legacy_log =
                ink_log::sync("probe_json_legacy",
                              {ink_log::json(legacy.c_str(), JsonSink::Mode::Trunc)},
                              ink_log::SyncOptions {.pattern =
                                                        ink_log::PatternPreset::minimal_pattern});
            LOG_INFO(legacy_log, "json legacy {}", 6);
            legacy_log.flush();
            legacy_log.sync();
            legacy_log.stop();
        }
        {
            auto event_log =
                ink_log::async("probe_json_event",
                               {ink_log::json_event(event.c_str(), JsonEventSink::Mode::Trunc)},
                               opts);
            LOG_INFO(event_log, "json event \"q\"\n{}", 7);
            while (event_log.poll()) {}
            event_log.flush();
            event_log.sync();
            event_log.stop();
        }
        const auto legacy_text = read_file(legacy);
        const auto event_text = read_file(event);
        PROBE_CHECK(legacy_text.find("\"level\":\"INFO\"") != std::string::npos &&
                        legacy_text.find("\"msg\":\"json legacy 6\"") != std::string::npos,
                    "legacy JsonSink output");
        PROBE_CHECK(event_text.find("\"level\":\"INFO\"") != std::string::npos &&
                        event_text.find("\"thread\":\"ink-probe\"") != std::string::npos &&
                        event_text.find("\\\"q\\\"\\n7") != std::string::npos,
                    "JsonEventSink output");
    }

    // 6) DefaultPattern (Time/time backend) + process id/thread id/thread name
    {
        using ProbePattern =
            Pattern<Time, Literal<" ">, ProcessId, Literal<" ">, ThreadId, Literal<" ">,
                    ThreadName, Literal<" ">, Message>;
        const auto path = (root / "default_pattern.log").string();
        {
            auto log = sync_logger<ThreadSafe::False, "probe_pattern">() | ProbePattern {} |
                       FileSink {path.c_str(), FileSink::Mode::Trunc};
            LOG_INFO(log, "pattern {}", 8);
            log.flush();
        }
        const auto text = read_file(path);
        PROBE_CHECK(text.find("ink-probe pattern 8\n") != std::string::npos &&
                        text.find(" 0 ") == std::string::npos,
                    "Time/ProcessId/ThreadId/ThreadName output");
    }

    // 7) raw-only / rendered-only / mixed public Runtime Sink combinations
    {
        auto raw_state = std::make_shared<CaptureState>();
        {
            ink_log::Runtime rt(
                opts, {ink_log::runtime_sink(std::make_shared<RawCaptureSink>(raw_state))});
            auto log = rt.async_logger("raw_only");
            LOG_INFO(log, "raw only {}", 9);
            while (log.poll()) {}
            log.flush();
            rt.stop();
        }
        PROBE_CHECK(raw_state->raw == "raw only 9\n" && raw_state->rendered.empty(),
                    "raw-only Sink dispatch");

        auto rendered_state = std::make_shared<CaptureState>();
        {
            ink_log::Runtime rt(
                opts,
                {ink_log::runtime_sink(std::make_shared<RenderedCaptureSink>(rendered_state))});
            auto log = rt.async_logger("rendered_only");
            LOG_INFO(log, "rendered only {}", 10);
            while (log.poll()) {}
            log.flush();
            rt.stop();
        }
        PROBE_CHECK(rendered_state->raw.empty() &&
                        rendered_state->rendered == "INFO: rendered only 10\n",
                    "rendered-only Sink dispatch");

        auto mixed_raw = std::make_shared<CaptureState>();
        auto mixed_line = std::make_shared<CaptureState>();
        {
            ink_log::Runtime rt(
                opts,
                {ink_log::runtime_sink(std::make_shared<RawCaptureSink>(mixed_raw)),
                 ink_log::runtime_sink(std::make_shared<RenderedCaptureSink>(mixed_line))});
            auto log = rt.async_logger("mixed");
            LOG_INFO(log, "mixed {}", 11);
            while (log.poll()) {}
            log.flush();
            rt.stop();
        }
        PROBE_CHECK(mixed_raw->raw == "mixed 11\n" &&
                        mixed_line->rendered == "INFO: mixed 11\n",
                    "mixed Sink dispatch");
    }

    // 8) Drop / Block option paths (small queue, sequential ManualPump drain)
    for (const bool block : {false, true})
    {
        auto state = std::make_shared<CaptureState>();
        ink_log::AsyncOptions small;
        small.queue_capacity = 8 * 1024;
        small.overflow = block ? ink_log::Overflow::block : ink_log::Overflow::drop;
        small.pattern = ink_log::PatternPreset::minimal_pattern;
        small.manual_pump = true;
        {
            ink_log::Runtime rt(
                small,
                {ink_log::runtime_sink(std::make_shared<RenderedCaptureSink>(state))});
            auto log = rt.async_logger("overflow_probe");
            LOG_INFO(log, "overflow");
            LOG_INFO(log, "overflow2");
            while (log.poll()) {}
            log.flush();
            rt.stop();
        }
        PROBE_CHECK(state->rendered.find("overflow") != std::string::npos,
                    "Block/Drop ManualPump path");
    }

    // 9) exception recovery (formatter throws; next record writes, no partial line)
    {
        auto state = std::make_shared<CaptureState>();
        std::string errors;
        {
            ink_log::Runtime rt(
                opts,
                {ink_log::runtime_sink(std::make_shared<RenderedCaptureSink>(state))});
            auto log = rt.async_logger("exception_probe");
            log.set_error_handler([&](std::string_view text) { errors.append(text); });
            LOG_INFO(log, "{}", ThrowArg {});
            LOG_INFO(log, "recovered {}", 12);
            while (log.poll()) {}
            log.flush();
            rt.stop();
        }
        PROBE_CHECK(errors.find("platform probe formatter boom") != std::string::npos &&
                        state->rendered == "INFO: recovered 12\n",
                    "exception recovery");
    }

    // 10) ConsoleSink color detection smoke (Auto + Never); no output assertions on terminal.
    {
        ConsoleSink auto_sink {ConsoleSink::ColorMode::Auto};
        ConsoleSink never_sink {ConsoleSink::ColorMode::Never};
        (void)auto_sink;
        (void)never_sink;
        auto log = ink_log::sync("probe_console",
                                 {ink_log::console(ConsoleSink::ColorMode::Never)},
                                 ink_log::SyncOptions {.pattern =
                                                           ink_log::PatternPreset::minimal_pattern});
        LOG_INFO(log, "console probe");
        log.flush();
        log.sync();
        log.stop();
    }

    // 11) SPSC mapping smoke: every successful queue must be a real dual-view mirror.
    {
        SpscRingBuffer ring {4096};
        const bool mirrored = ring.is_mirrored();
        PROBE_CHECK(mirrored, "SPSC mirrored mapping required");
        if (mirrored)
        {
            const auto view_length = ring.view_length();
            PROBE_CHECK(view_length >= ring.capacity(), "SPSC view length >= logical capacity");
            PROBE_CHECK((view_length & (view_length - 1)) == 0, "SPSC view length power of two");
            auto* base = ring.buffer_end() - view_length;
            base[0] = std::byte {0x5A};
            base[view_length - 1] = std::byte {0xA5};
            PROBE_CHECK(base[view_length] == std::byte {0x5A} &&
                            base[2 * view_length - 1] == std::byte {0xA5},
                        "SPSC first-view writes visible via mirror view");
            base[view_length + 7] = std::byte {0x3C};
            PROBE_CHECK(base[7] == std::byte {0x3C},
                        "SPSC mirror-view writes visible via first view");
        }
        auto span = ring.write_span(128);
        PROBE_CHECK(span.size() >= 128, "SPSC write span");
        if (span.size() >= 128)
        {
            std::memset(span.data(), 'x', 128);
            ring.commit(128);
            auto read = ring.read_span();
            PROBE_CHECK(read.size() >= 128 && read.data()[0] == std::byte {'x'},
                        "SPSC read span");
            ring.consume(128);
            ring.commit_read();
        }
        std::printf("PROBE_INFO mapping_mirrored=%d mapping_view_length=%zu\n",
                    mirrored ? 1 : 0,
                    ring.view_length());
        std::printf("PROBE_INFO time_backend=%s\n", ink_log_time_detail::backend_name());
    }

    // 12) legacy JsonSink byte fields already checked; FileSink direct write:
    {
        const auto path = (root / "file_direct.log").string();
        {
            FileSink sink {path.c_str(), FileSink::Mode::Trunc};
            const auto msg = make_msg("direct");
            sink.write(msg, nullptr);
            sink.flush(nullptr);
            sink.sync(nullptr);
        }
        PROBE_CHECK(read_file(path) == "INFO: direct\n", "FileSink direct output");
    }

    std::filesystem::remove_all(root, ec);
    if (g_failures == 0) { std::printf("PLATFORM_PROBE_OK\n"); }
    return g_failures == 0 ? 0 : 1;
}
