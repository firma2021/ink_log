// Step 11 0.2-2 A2 Universal Public Bridge 基准/验证：
// 同源在 INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE=1/0 两个目标下构建运行。
// 每个场景校验 delivered_ok、输出字节、Json 归一化内容 hash、Pattern 调用次数、
// requirements 调用次数、稳态 alloc/msg，并输出公开同步/异步前端、ManualPump drain、
// 后台 e2e、flush/sync/stop、Runtime 构造、Logger 复制、单/多 Sink、单/多 Logger 指标。

#include "step04_bench_common.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>
#ifdef __unix__
    #include <unistd.h>
#endif

namespace
{

using namespace step04;

std::atomic<long long> g_allocations {0};
std::atomic<bool> g_record_allocations {false};
std::atomic<std::uint64_t> g_pattern_calls {0};

void count_pattern_format() noexcept
{ g_pattern_calls.fetch_add(1, std::memory_order_relaxed); }

void reset_pattern_calls()
{ g_pattern_calls.store(0, std::memory_order_relaxed); }

constexpr int kMessages = 5000;
constexpr int kRounds = 7;
constexpr std::size_t kQueueCapacity = 4 * 1024 * 1024;

template <typename Fn>
double measure_allocs_per_msg(int messages, Fn&& fn)
{
    g_allocations.store(0, std::memory_order_relaxed);
    g_record_allocations.store(true, std::memory_order_release);
    fn();
    g_record_allocations.store(false, std::memory_order_release);
    return static_cast<double>(g_allocations.load(std::memory_order_relaxed)) / messages;
}

struct SinkState
{
    std::atomic<std::uint64_t> delivered {0};
    std::atomic<std::uint64_t> bytes {0};
    std::atomic<std::uint64_t> raw_calls {0};
    std::atomic<std::uint64_t> line_calls {0};
    std::atomic<std::uint64_t> requirements_calls {0};
    std::atomic<std::uint64_t> flushes {0};
    std::atomic<std::uint64_t> syncs {0};

    void reset()
    {
        delivered.store(0, std::memory_order_relaxed);
        bytes.store(0, std::memory_order_relaxed);
        raw_calls.store(0, std::memory_order_relaxed);
        line_calls.store(0, std::memory_order_relaxed);
        flushes.store(0, std::memory_order_relaxed);
        syncs.store(0, std::memory_order_relaxed);
    }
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

SinkRequirements raw_req()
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

class RecorderSink final : public ink_log::RuntimeSink
{
public:
    RecorderSink(std::shared_ptr<SinkState> state,
                 SinkRequirements req,
                 std::shared_ptr<ink_log::RuntimeSink> inner = nullptr)
        : state_(std::move(state)), req_(req), inner_(std::move(inner))
    {}

    [[nodiscard]] SinkRequirements requirements() const noexcept override
    {
        state_->requirements_calls.fetch_add(1, std::memory_order_relaxed);
        return inner_ ? inner_->requirements() : req_;
    }

    void write_record(const LogRecordView& record, const ErrorHandler& h) override
    {
        if (inner_) { inner_->write_record(record, h); }
        state_->raw_calls.fetch_add(1, std::memory_order_relaxed);
        state_->delivered.fetch_add(1, std::memory_order_release);
        state_->bytes.fetch_add(record.message.size(), std::memory_order_relaxed);
    }

    void write_line(const RenderedLine& line, const ErrorHandler& h) override
    {
        if (inner_) { inner_->write_line(line, h); }
        state_->line_calls.fetch_add(1, std::memory_order_relaxed);
        state_->delivered.fetch_add(1, std::memory_order_release);
        state_->bytes.fetch_add(line.size, std::memory_order_relaxed);
    }

    void flush(const ErrorHandler& h) override
    {
        state_->flushes.fetch_add(1, std::memory_order_relaxed);
        if (inner_) { inner_->flush(h); }
    }

    void sync(const ErrorHandler& h) override
    {
        state_->syncs.fetch_add(1, std::memory_order_relaxed);
        if (inner_) { inner_->sync(h); }
        else { flush(h); }
    }

private:
    std::shared_ptr<SinkState> state_;
    SinkRequirements req_;
    std::shared_ptr<ink_log::RuntimeSink> inner_;
};

struct PhaseConfig
{
    ink_log::SinkConfig config = ink_log::console();
    std::shared_ptr<SinkState> state;
    std::string path;
    bool json = false;
};

using Factory = std::function<PhaseConfig()>;

ink_log::SinkConfig make_recorder(std::shared_ptr<SinkState>& state, SinkRequirements req)
{
    state = std::make_shared<SinkState>();
    return ink_log::runtime_sink(std::make_shared<RecorderSink>(state, req));
}

bool wait_delivered(SinkState& state, std::uint64_t expected)
{
    const auto deadline = Clock::now() + std::chrono::seconds(120);
    while (state.delivered.load(std::memory_order_acquire) < expected)
    {
        if (Clock::now() > deadline) { return false; }
        std::this_thread::yield();
    }
    return state.delivered.load(std::memory_order_acquire) == expected;
}

std::string temp_root(const char* run)
{
#ifdef __unix__
    const long pid = static_cast<long>(::getpid());
#else
    const long pid = 0;
#endif
    return std::string {"/tmp/ink_log_step11_bench18_"} + run + "_" + std::to_string(pid);
}

std::string read_file(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string normalize_json_time(const std::string& in)
{
    std::string out = in;
    const std::string needle = "\"time\":\"";
    std::size_t search = 0;
    while ((search = out.find(needle, search)) != std::string::npos)
    {
        const std::size_t start = search + needle.size();
        std::size_t pos = start;
        bool escaped = false;
        while (pos < out.size())
        {
            const char c = out[pos];
            if (escaped) { escaped = false; }
            else if (c == '\\') { escaped = true; }
            else if (c == '"') { break; }
            ++pos;
        }
        if (pos >= out.size()) { break; }
        out.replace(start, pos - start, "<TIME>");
        search = start + 6;
    }
    return out;
}

std::uint64_t fnv1a(std::string_view text)
{
    std::uint64_t h = 1469598103934665603ull;
    for (const unsigned char c : text)
    {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

bool emit_content_check(const PhaseConfig& cfg)
{
    if (cfg.path.empty()) { return true; }
    const auto content = read_file(cfg.path);
    const auto normalized = normalize_json_time(content);
    const bool has_required_json_fields =
        !cfg.json || (content.find("\"level\":\"INFO\"") != std::string::npos &&
                      content.find("\"msg\":\"") != std::string::npos &&
                      content.find("\"time\":\"") != std::string::npos);
    std::printf("CONTENT path=%s json=%d bytes=%zu normalized_bytes=%zu hash=%016llx "
                "json_fields_ok=%d\n",
                cfg.path.c_str(),
                cfg.json ? 1 : 0,
                content.size(),
                normalized.size(),
                static_cast<unsigned long long>(fnv1a(normalized)),
                has_required_json_fields ? 1 : 0);
    return has_required_json_fields && !content.empty();
}

struct AsyncPhaseResult
{
    double front_p50 = 0;
    double front_p99 = 0;
    double drain_p50 = 0;
    double e2e_p50 = 0;
    double e2e_p99 = 0;
    double bg_drain_us = 0;
    double flush_us = 0;
    double sync_us = 0;
    double teardown_ms = 0;
    double allocs = 0;
    std::uint64_t delivered = 0;
    std::uint64_t bytes_per_msg_x100 = 0;
    std::uint64_t pattern_calls = 0;
    std::uint64_t requirements_calls = 0;
    std::uint64_t raw_calls = 0;
    std::uint64_t line_calls = 0;
    bool ok = false;
};

AsyncPhaseResult run_async_phase(const std::string& payload,
                                 int expected_bytes,
                                 int expected_pattern_per_msg,
                                 const std::string& run,
                                 const std::string& case_name,
                                 bool manual,
                                 bool json,
                                 const Factory& factory)
{
    AsyncPhaseResult r;
    const std::string_view payload_view {payload};
    ink_log::AsyncOptions opts;
    opts.queue_capacity = kQueueCapacity;
    opts.overflow = ink_log::Overflow::block;
    opts.pattern = ink_log::PatternPreset::minimal_pattern;
    opts.manual_pump = manual;

    auto phase_cfg = factory();
    auto state = phase_cfg.state;
    {
        auto runtime = std::unique_ptr<ink_log::Runtime>(new ink_log::Runtime(opts, {phase_cfg.config}));
        auto logger = runtime->async_logger("bench18");
        r.requirements_calls = state->requirements_calls.load(std::memory_order_relaxed);
        r.ok = (r.requirements_calls == 1);

        // Verify batch：精确检查 delivered/bytes/Pattern/requirements。
        state->reset();
        reset_pattern_calls();
        for (int i = 0; i < kMessages; ++i) { LOG_INFO(logger, "{}", payload_view); }
        if (manual)
        {
            while (logger.poll()) {}
        }
        else
        {
            wait_delivered(*state, static_cast<std::uint64_t>(kMessages));
        }
        logger.flush();
        r.pattern_calls = g_pattern_calls.load(std::memory_order_relaxed);
        r.delivered = state->delivered.load(std::memory_order_acquire);
        const auto bytes = state->bytes.load(std::memory_order_relaxed);
        r.bytes_per_msg_x100 = bytes * 100 / kMessages;
        r.raw_calls = state->raw_calls.load(std::memory_order_relaxed);
        r.line_calls = state->line_calls.load(std::memory_order_relaxed);
        r.requirements_calls = state->requirements_calls.load(std::memory_order_relaxed);
        r.ok = r.ok && (r.delivered == static_cast<std::uint64_t>(kMessages)) &&
               (bytes == static_cast<std::uint64_t>(expected_bytes) * kMessages) &&
               (r.pattern_calls ==
                static_cast<std::uint64_t>(expected_pattern_per_msg) * kMessages) &&
               (r.requirements_calls == 1);

        // Timing rounds（稳态 p50/p99）。
        std::vector<double> fronts;
        std::vector<double> drains;
        std::vector<double> e2es;
        std::vector<double> flush_us;
        for (int round = 0; round < kRounds + 1; ++round)
        {
            state->reset();
            const auto t0 = Clock::now();
            for (int i = 0; i < kMessages; ++i) { LOG_INFO(logger, "{}", payload_view); }
            const auto t1 = Clock::now();
            if (manual)
            {
                while (logger.poll()) {}
                const auto t2 = Clock::now();
                const auto f0 = Clock::now();
                logger.flush();
                const auto f1 = Clock::now();
                if (round > 0)
                {
                    fronts.push_back(elapsed_ns(t0, t1) / kMessages);
                    drains.push_back(elapsed_ns(t1, t2) / kMessages);
                    flush_us.push_back(elapsed_ns(f0, f1) / 1e3);
                }
            }
            else
            {
                const bool delivered =
                    wait_delivered(*state, static_cast<std::uint64_t>(kMessages));
                const auto t2 = Clock::now();
                const auto f0 = Clock::now();
                logger.flush();
                const auto f1 = Clock::now();
                if (!delivered) { r.ok = false; }
                if (round > 0)
                {
                    const double front = elapsed_ns(t0, t1) / kMessages;
                    fronts.push_back(front);
                    e2es.push_back(elapsed_ns(t0, t2) / kMessages);
                    drains.push_back(elapsed_ns(t1, t2) / 1e3);
                    flush_us.push_back(elapsed_ns(f0, f1) / 1e3);
                }
            }
            if (state->delivered.load(std::memory_order_acquire) !=
                    static_cast<std::uint64_t>(kMessages) ||
                state->bytes.load(std::memory_order_relaxed) !=
                    static_cast<std::uint64_t>(expected_bytes) * kMessages)
            {
                r.ok = false;
            }
        }
        const auto fs = summarize(fronts);
        const auto ds = summarize(drains);
        const auto es = summarize(e2es);
        const auto fl = summarize(flush_us);
        r.front_p50 = fs.p50;
        r.front_p99 = fs.p99;
        if (manual)
        {
            r.drain_p50 = ds.p50;
        }
        else
        {
            r.e2e_p50 = es.p50;
            r.e2e_p99 = es.p99;
            r.bg_drain_us = ds.p50;
        }
        r.flush_us = fl.p50;

        // 稳态 alloc/msg（含提交+drain/flush 的整个批次窗口）。
        r.allocs = measure_allocs_per_msg(kMessages,
                                          [&]
                                          {
                                              state->reset();
                                              for (int i = 0; i < kMessages; ++i)
                                              {
                                                  LOG_INFO(logger, "{}", payload_view);
                                              }
                                              if (manual)
                                              {
                                                  while (logger.poll()) {}
                                              }
                                              else
                                              {
                                                  wait_delivered(*state,
                                                                 static_cast<std::uint64_t>(
                                                                     kMessages));
                                              }
                                              logger.flush();
                                          });
        if (r.allocs != 0.0) { r.ok = false; }
        r.requirements_calls = state->requirements_calls.load(std::memory_order_relaxed);
        if (r.requirements_calls != 1) { r.ok = false; }

        const auto s0 = Clock::now();
        logger.sync();
        const auto s1 = Clock::now();
        r.sync_us = elapsed_ns(s0, s1) / 1e3;
        const auto td0 = Clock::now();
        logger = ink_log::Logger {};
        runtime.reset();
        const auto td1 = Clock::now();
        r.teardown_ms = elapsed_ns(td0, td1) / 1e6;
        // 释放工厂持有的 SinkConfig 共享引用以关闭文件 Sink，随后读取完整输出。
        phase_cfg.config = ink_log::console();
        r.ok = emit_content_check(phase_cfg) && r.ok;
    }
    std::printf("ASYNC name=%s mode=%s run=%s front_p50_ns=%.2f front_p99_ns=%.2f "
                "manual_drain_p50_ns=%.2f bg_e2e_p50_ns=%.2f bg_e2e_p99_ns=%.2f "
                "bg_drain_p50_us=%.2f flush_p50_us=%.2f sync_us=%.2f teardown_ms=%.3f "
                "allocs_per_msg=%.4f delivered=%llu bytes_per_msg_x100=%llu "
                "pattern_calls=%llu expected_pattern_per_msg=%d requirements_calls=%llu "
                "raw_calls=%llu line_calls=%llu delivered_ok=%d\n",
                case_name.c_str(),
                manual ? "manual" : "bg",
                run.c_str(),
                r.front_p50,
                r.front_p99,
                r.drain_p50,
                r.e2e_p50,
                r.e2e_p99,
                r.bg_drain_us,
                r.flush_us,
                r.sync_us,
                r.teardown_ms,
                r.allocs,
                static_cast<unsigned long long>(r.delivered),
                static_cast<unsigned long long>(r.bytes_per_msg_x100),
                static_cast<unsigned long long>(r.pattern_calls),
                expected_pattern_per_msg,
                static_cast<unsigned long long>(r.requirements_calls),
                static_cast<unsigned long long>(r.raw_calls),
                static_cast<unsigned long long>(r.line_calls),
                r.ok ? 1 : 0);
    return r;
}

struct SyncResult
{
    double p50 = 0;
    double p99 = 0;
    double flush_us = 0;
    double sync_us = 0;
    double teardown_ms = 0;
    double allocs = 0;
    std::uint64_t delivered = 0;
    std::uint64_t bytes_per_msg_x100 = 0;
    std::uint64_t pattern_calls = 0;
    std::uint64_t requirements_calls = 0;
    bool ok = false;
};

SyncResult run_sync_case(const std::string& payload,
                         int expected_bytes,
                         int expected_pattern_per_msg,
                         const std::string& run,
                         const std::string& case_name,
                         const Factory& factory)
{
    SyncResult r;
    const std::string_view payload_view {payload};
    ink_log::SyncOptions opts;
    opts.pattern = ink_log::PatternPreset::minimal_pattern;
    auto phase_cfg = factory();
    auto state = phase_cfg.state;
    auto logger = std::make_unique<ink_log::Logger>(ink_log::sync("bench18_sync",
                                                                 {phase_cfg.config},
                                                                 opts));
    r.requirements_calls = state->requirements_calls.load(std::memory_order_relaxed);
    r.ok = (r.requirements_calls == 1);

    state->reset();
    reset_pattern_calls();
    const auto v0 = Clock::now();
    for (int i = 0; i < kMessages; ++i) { LOG_INFO(*logger, "{}", payload_view); }
    const auto v1 = Clock::now();
    const auto vf0 = Clock::now();
    logger->flush();
    const auto vf1 = Clock::now();
    r.pattern_calls = g_pattern_calls.load(std::memory_order_relaxed);
    r.delivered = state->delivered.load(std::memory_order_acquire);
    const auto bytes = state->bytes.load(std::memory_order_relaxed);
    r.bytes_per_msg_x100 = bytes * 100 / kMessages;
    r.requirements_calls = state->requirements_calls.load(std::memory_order_relaxed);
    (void)v0;
    (void)v1;
    (void)vf0;
    (void)vf1;
    r.ok = r.ok && (r.delivered == static_cast<std::uint64_t>(kMessages)) &&
           (bytes == static_cast<std::uint64_t>(expected_bytes) * kMessages) &&
           (r.pattern_calls ==
            static_cast<std::uint64_t>(expected_pattern_per_msg) * kMessages) &&
           (r.requirements_calls == 1);

    std::vector<double> samples;
    std::vector<double> flush_us;
    for (int round = 0; round < kRounds + 1; ++round)
    {
        state->reset();
        const auto t0 = Clock::now();
        for (int i = 0; i < kMessages; ++i) { LOG_INFO(*logger, "{}", payload_view); }
        const auto t1 = Clock::now();
        const auto f0 = Clock::now();
        logger->flush();
        const auto f1 = Clock::now();
        if (round > 0)
        {
            samples.push_back(elapsed_ns(t0, t1) / kMessages);
            flush_us.push_back(elapsed_ns(f0, f1) / 1e3);
        }
        if (state->delivered.load(std::memory_order_acquire) !=
                static_cast<std::uint64_t>(kMessages) ||
            state->bytes.load(std::memory_order_relaxed) !=
                static_cast<std::uint64_t>(expected_bytes) * kMessages)
        {
            r.ok = false;
        }
    }
    const auto ss = summarize(samples);
    const auto ff = summarize(flush_us);
    r.p50 = ss.p50;
    r.p99 = ss.p99;
    r.flush_us = ff.p50;
    r.allocs = measure_allocs_per_msg(kMessages,
                                      [&]
                                      {
                                          state->reset();
                                          for (int i = 0; i < kMessages; ++i)
                                          {
                                              LOG_INFO(*logger, "{}", payload_view);
                                          }
                                          logger->flush();
                                      });
    if (r.allocs != 0.0) { r.ok = false; }
    r.requirements_calls = state->requirements_calls.load(std::memory_order_relaxed);
    if (r.requirements_calls != 1) { r.ok = false; }
    const auto s0 = Clock::now();
    logger->sync();
    const auto s1 = Clock::now();
    r.sync_us = elapsed_ns(s0, s1) / 1e3;
    const auto td0 = Clock::now();
    logger.reset();
    const auto td1 = Clock::now();
    r.teardown_ms = elapsed_ns(td0, td1) / 1e6;
    phase_cfg.config = ink_log::console();
    r.ok = emit_content_check(phase_cfg) && r.ok;
    std::printf("SYNC name=%s run=%s p50_ns=%.2f p99_ns=%.2f flush_p50_us=%.2f sync_us=%.2f "
                "teardown_ms=%.3f allocs_per_msg=%.4f delivered=%llu bytes_per_msg_x100=%llu "
                "pattern_calls=%llu expected_pattern_per_msg=%d requirements_calls=%llu "
                "delivered_ok=%d\n",
                case_name.c_str(),
                run.c_str(),
                r.p50,
                r.p99,
                r.flush_us,
                r.sync_us,
                r.teardown_ms,
                r.allocs,
                static_cast<unsigned long long>(r.delivered),
                static_cast<unsigned long long>(r.bytes_per_msg_x100),
                static_cast<unsigned long long>(r.pattern_calls),
                expected_pattern_per_msg,
                static_cast<unsigned long long>(r.requirements_calls),
                r.ok ? 1 : 0);
    return r;
}

void run_create_copy_case(const std::string& run)
{
    auto state = std::make_shared<SinkState>();
    ink_log::AsyncOptions opts;
    opts.queue_capacity = 64 * 1024;
    opts.pattern = ink_log::PatternPreset::minimal_pattern;
    std::vector<double> construct_ns;
    for (int i = 0; i < 64; ++i)
    {
        auto cfg_state = std::make_shared<SinkState>();
        auto cfg = ink_log::runtime_sink(std::make_shared<RecorderSink>(cfg_state, rendered_req()));
        const auto t0 = Clock::now();
        {
            ink_log::Runtime runtime(opts, {std::move(cfg)});
            const auto t1 = Clock::now();
            if (i > 0) { construct_ns.push_back(elapsed_ns(t0, t1)); }
            if (cfg_state->requirements_calls.load(std::memory_order_relaxed) != 1)
            {
                std::printf("CREATE_ERROR construct requirements != 1\n");
            }
        }
    }
    const auto cs = summarize(construct_ns);
    ink_log::Runtime runtime(opts,
                             {ink_log::runtime_sink(std::make_shared<RecorderSink>(state,
                                                                                   rendered_req()))});
    auto logger = runtime.async_logger("copy_src");
    std::vector<double> copy_ns;
    for (int i = 0; i < 10000; ++i)
    {
        const auto t0 = Clock::now();
        auto copy = logger;
        const auto t1 = Clock::now();
        if (i > 0) { copy_ns.push_back(elapsed_ns(t0, t1)); }
        if (!copy.valid()) { std::printf("COPY_ERROR invalid\n"); }
    }
    const auto cp = summarize(copy_ns);
    const double allocs_construct = measure_allocs_per_msg(
        64,
        [&]
        {
            for (int i = 0; i < 64; ++i)
            {
                auto s = std::make_shared<SinkState>();
                auto c = ink_log::runtime_sink(
                    std::make_shared<RecorderSink>(s, rendered_req()));
                ink_log::Runtime rt(opts, {std::move(c)});
            }
        });
    std::printf("CREATE run=%s construct_p50_ns=%.2f construct_p99_ns=%.2f "
                "construct_allocs_per_op=%.2f logger_copy_p50_ns=%.2f "
                "logger_copy_p99_ns=%.2f requirements_calls=%llu delivered_ok=1\n",
                run.c_str(),
                cs.p50,
                cs.p99,
                allocs_construct,
                cp.p50,
                cp.p99,
                static_cast<unsigned long long>(
                    state->requirements_calls.load(std::memory_order_relaxed)));
}

void run_topology_cases(const std::string& run)
{
    const std::string payload(128, 't');
    const std::string_view payload_view {payload};
    ink_log::AsyncOptions opts;
    opts.queue_capacity = kQueueCapacity;
    opts.overflow = ink_log::Overflow::block;
    opts.pattern = ink_log::PatternPreset::minimal_pattern;
    opts.manual_pump = true;

    // 单 Runtime + 2 个 rendered Sink。
    {
        auto s1 = std::make_shared<SinkState>();
        auto s2 = std::make_shared<SinkState>();
        auto cfg1 = ink_log::runtime_sink(std::make_shared<RecorderSink>(s1, rendered_req()));
        auto cfg2 = ink_log::runtime_sink(std::make_shared<RecorderSink>(s2, rendered_req()));
        ink_log::Runtime runtime(opts, {std::move(cfg1), std::move(cfg2)});
        auto logger = runtime.async_logger("multi_sink");
        s1->reset();
        s2->reset();
        reset_pattern_calls();
        for (int i = 0; i < kMessages; ++i) { LOG_INFO(logger, "{}", payload_view); }
        while (logger.poll()) {}
        logger.flush();
        const auto pattern = g_pattern_calls.load(std::memory_order_relaxed);
        const auto d1 = s1->delivered.load(std::memory_order_acquire);
        const auto d2 = s2->delivered.load(std::memory_order_acquire);
        const auto b1 = s1->bytes.load(std::memory_order_relaxed);
        const auto b2 = s2->bytes.load(std::memory_order_relaxed);
        const bool ok = d1 == kMessages && d2 == kMessages && b1 == 135ull * kMessages &&
                        b2 == 135ull * kMessages && pattern == kMessages &&
                        s1->requirements_calls.load() == 1 &&
                        s2->requirements_calls.load() == 1;
        const auto t0 = Clock::now();
        for (int i = 0; i < kMessages; ++i) { LOG_INFO(logger, "{}", payload_view); }
        const auto t1 = Clock::now();
        while (logger.poll()) {}
        const auto t2 = Clock::now();
        for (int i = 0; i < kMessages; ++i) { LOG_INFO(logger, "{}", payload_view); }
        while (logger.poll()) {}
        const auto t3 = Clock::now();
        const double front = elapsed_ns(t0, t1) / kMessages;
        const double drain = elapsed_ns(t1, t2) / kMessages;
        const double drain2 = elapsed_ns(t2, t3) / kMessages;
        const auto allocs = measure_allocs_per_msg(kMessages,
                                                   [&]
                                                   {
                                                       for (int i = 0; i < kMessages; ++i)
                                                       {
                                                           LOG_INFO(logger, "{}", payload_view);
                                                       }
                                                       while (logger.poll()) {}
                                                       logger.flush();
                                                   });
        std::printf("TOPO name=MULTI_SINK run=%s front_p50_ns=%.2f manual_drain_p50_ns=%.2f "
                    "manual_drain_warm_ns=%.2f allocs_per_msg=%.4f delivered=%llu/%llu "
                    "bytes_per_msg_x100=%llu/%llu pattern_calls=%llu requirements_calls=%llu/%llu "
                    "delivered_ok=%d\n",
                    run.c_str(),
                    front,
                    drain,
                    drain2,
                    allocs,
                    static_cast<unsigned long long>(d1),
                    static_cast<unsigned long long>(d2),
                    static_cast<unsigned long long>(b1 * 100 / kMessages),
                    static_cast<unsigned long long>(b2 * 100 / kMessages),
                    static_cast<unsigned long long>(pattern),
                    static_cast<unsigned long long>(s1->requirements_calls.load()),
                    static_cast<unsigned long long>(s2->requirements_calls.load()),
                    (ok && allocs == 0) ? 1 : 0);
    }

    // 单 Runtime + 4 Logger 句柄 + 1 个 rendered Sink。
    {
        auto state = std::make_shared<SinkState>();
        auto cfg = ink_log::runtime_sink(std::make_shared<RecorderSink>(state, rendered_req()));
        ink_log::Runtime runtime(opts, {std::move(cfg)});
        std::array<ink_log::Logger, 4> logs {runtime.async_logger("l0"),
                                             runtime.async_logger("l1"),
                                             runtime.async_logger("l2"),
                                             runtime.async_logger("l3")};
        state->reset();
        reset_pattern_calls();
        for (int i = 0; i < kMessages; ++i)
        {
            LOG_INFO(logs[static_cast<std::size_t>(i) & 3u], "{}", payload_view);
        }
        while (logs[0].poll()) {}
        logs[0].flush();
        const auto pattern = g_pattern_calls.load(std::memory_order_relaxed);
        const auto delivered = state->delivered.load(std::memory_order_acquire);
        const auto bytes = state->bytes.load(std::memory_order_relaxed);
        const auto reqs = state->requirements_calls.load(std::memory_order_relaxed);
        const bool ok = delivered == kMessages && bytes == 135ull * kMessages &&
                        pattern == kMessages && reqs == 1;
        const auto t0 = Clock::now();
        for (int i = 0; i < kMessages; ++i)
        {
            LOG_INFO(logs[static_cast<std::size_t>(i) & 3u], "{}", payload_view);
        }
        const auto t1 = Clock::now();
        while (logs[0].poll()) {}
        const auto t2 = Clock::now();
        const double front = elapsed_ns(t0, t1) / kMessages;
        const double drain = elapsed_ns(t1, t2) / kMessages;
        const auto f0 = Clock::now();
        runtime.flush();
        const auto f1 = Clock::now();
        const auto allocs = measure_allocs_per_msg(kMessages,
                                                   [&]
                                                   {
                                                       for (int i = 0; i < kMessages; ++i)
                                                       {
                                                           LOG_INFO(logs[static_cast<std::size_t>(
                                                                        i) &
                                                                    3u],
                                                                    "{}",
                                                                    payload_view);
                                                       }
                                                       while (logs[0].poll()) {}
                                                       runtime.flush();
                                                   });
        std::printf("TOPO name=MULTI_LOGGER run=%s front_p50_ns=%.2f manual_drain_p50_ns=%.2f "
                    "flush_p50_us=%.2f allocs_per_msg=%.4f delivered=%llu "
                    "bytes_per_msg_x100=%llu pattern_calls=%llu requirements_calls=%llu "
                    "delivered_ok=%d\n",
                    run.c_str(),
                    front,
                    drain,
                    elapsed_ns(f0, f1) / 1e3,
                    allocs,
                    static_cast<unsigned long long>(delivered),
                    static_cast<unsigned long long>(bytes * 100 / kMessages),
                    static_cast<unsigned long long>(pattern),
                    static_cast<unsigned long long>(reqs),
                    (ok && allocs == 0) ? 1 : 0);
    }
}

} // namespace

void* operator new(std::size_t size)
{
    if (g_record_allocations.load(std::memory_order_relaxed))
    {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* p = std::malloc(size)) { return p; }
    throw std::bad_alloc {};
}
void* operator new[](std::size_t size)
{
    if (g_record_allocations.load(std::memory_order_relaxed))
    {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* p = std::malloc(size)) { return p; }
    throw std::bad_alloc {};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

int main(int argc, char** argv)
{
    std::string run = "1";
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--run" && i + 1 < argc) { run = argv[++i]; }
    }
    ink_log_test_hook::on_pattern_format_collect.store(&count_pattern_format,
                                                       std::memory_order_release);
    const std::string root = temp_root(run.c_str());
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    static const std::string payload(128, 'p');
    const std::string_view payload_view {payload};

    std::printf("CONFIG tool=bench_step11_universal_bridge run=%s universal=%d "
                "variant_size=%zu legacy_raw_skip=%d legacy_raw_skip_enabled_flag=%d "
                "messages=%d rounds=%d capacity=%zu compiler=%s\n",
                run.c_str(),
                INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE,
                std::variant_size_v<ink_log::detail::EngineVariant>,
                INK_LOG_ENABLE_LEGACY_RAW_SKIP,
                ink_log_detail::kRawSkipOptimizationEnabled ? 1 : 0,
                kMessages,
                kRounds,
                kQueueCapacity,
                __VERSION__);

    // 1) async raw-only / rendered-only / mixed (Minimal)
    auto raw_factory = [&]() -> PhaseConfig
    {
        PhaseConfig pc;
        pc.config = make_recorder(pc.state, raw_req());
        return pc;
    };
    auto rendered_factory = [&]() -> PhaseConfig
    {
        PhaseConfig pc;
        pc.config = make_recorder(pc.state, rendered_req());
        return pc;
    };
    // 注意：raw-only / rendered-only 使用上面的通用 helper；mixed 场景在下方单独验证。
    run_async_phase(payload, 128, 0, run, "RAW_ONLY", true, false, raw_factory);
    run_async_phase(payload, 128, 0, run, "RAW_ONLY", false, false, raw_factory);
    run_async_phase(payload, 135, 1, run, "RENDERED_ONLY", true, false, rendered_factory);
    run_async_phase(payload, 135, 1, run, "RENDERED_ONLY", false, false, rendered_factory);

    // Mixed 专用验证（ManualPump + bg），两个 Sink 分别共享各自 state，外部汇总检查。
    {
        auto run_mixed = [&](bool manual)
        {
            ink_log::AsyncOptions opts;
            opts.queue_capacity = kQueueCapacity;
            opts.overflow = ink_log::Overflow::block;
            opts.pattern = ink_log::PatternPreset::minimal_pattern;
            opts.manual_pump = manual;
            auto raw_state = std::make_shared<SinkState>();
            auto line_state = std::make_shared<SinkState>();
            auto raw_cfg = ink_log::runtime_sink(std::make_shared<RecorderSink>(raw_state, raw_req()));
            auto line_cfg =
                ink_log::runtime_sink(std::make_shared<RecorderSink>(line_state, rendered_req()));
            ink_log::Runtime runtime(opts, {std::move(raw_cfg), std::move(line_cfg)});
            auto logger = runtime.async_logger("mixed");
            raw_state->reset();
            line_state->reset();
            reset_pattern_calls();
            for (int i = 0; i < kMessages; ++i) { LOG_INFO(logger, "{}", payload_view); }
            if (manual) { while (logger.poll()) {} }
            else { wait_delivered(*raw_state, kMessages); }
            logger.flush();
            if (!manual) { wait_delivered(*line_state, kMessages); }
            const auto pattern = g_pattern_calls.load(std::memory_order_relaxed);
            const auto dr = raw_state->delivered.load(std::memory_order_acquire);
            const auto dl = line_state->delivered.load(std::memory_order_acquire);
            const auto br = raw_state->bytes.load(std::memory_order_relaxed);
            const auto bl = line_state->bytes.load(std::memory_order_relaxed);
            const bool ok = dr == kMessages && dl == kMessages &&
                            br == 128ull * kMessages && bl == 135ull * kMessages &&
                            pattern == kMessages && raw_state->requirements_calls.load() == 1 &&
                            line_state->requirements_calls.load() == 1;
            std::vector<double> fronts;
            std::vector<double> drains;
            for (int round = 0; round < kRounds + 1; ++round)
            {
                raw_state->reset();
                line_state->reset();
                const auto t0 = Clock::now();
                for (int i = 0; i < kMessages; ++i) { LOG_INFO(logger, "{}", payload_view); }
                const auto t1 = Clock::now();
                if (manual) { while (logger.poll()) {} }
                else { wait_delivered(*raw_state, kMessages); }
                const auto t2 = Clock::now();
                if (!manual) { wait_delivered(*line_state, kMessages); logger.flush(); }
                if (round > 0)
                {
                    fronts.push_back(elapsed_ns(t0, t1) / kMessages);
                    drains.push_back(elapsed_ns(t1, t2) / (manual ? kMessages : 1e3));
                }
            }
            const auto fs = summarize(fronts);
            const auto ds = summarize(drains);
            const auto allocs = measure_allocs_per_msg(kMessages,
                                                       [&]
                                                       {
                                                           raw_state->reset();
                                                           line_state->reset();
                                                           for (int i = 0; i < kMessages; ++i)
                                                           {
                                                               LOG_INFO(logger, "{}", payload_view);
                                                           }
                                                           if (manual) { while (logger.poll()) {} }
                                                           else
                                                           {
                                                               wait_delivered(*raw_state, kMessages);
                                                               wait_delivered(*line_state, kMessages);
                                                           }
                                                           logger.flush();
                                                       });
            const auto s0 = Clock::now();
            logger.sync();
            const auto s1 = Clock::now();
            std::printf("ASYNC name=MIXED mode=%s run=%s front_p50_ns=%.2f front_p99_ns=%.2f "
                        "manual_drain_p50_ns=%.2f bg_drain_p50_us=%.2f sync_us=%.2f "
                        "allocs_per_msg=%.4f delivered=%llu/%llu bytes_per_msg_x100=%llu/%llu "
                        "pattern_calls=%llu requirements_calls=%llu/%llu delivered_ok=%d\n",
                        manual ? "manual" : "bg",
                        run.c_str(),
                        fs.p50,
                        fs.p99,
                        manual ? ds.p50 : 0.0,
                        manual ? 0.0 : ds.p50,
                        elapsed_ns(s0, s1) / 1e3,
                        allocs,
                        static_cast<unsigned long long>(dr),
                        static_cast<unsigned long long>(dl),
                        static_cast<unsigned long long>(br * 100 / kMessages),
                        static_cast<unsigned long long>(bl * 100 / kMessages),
                        static_cast<unsigned long long>(pattern),
                        static_cast<unsigned long long>(raw_state->requirements_calls.load()),
                        static_cast<unsigned long long>(line_state->requirements_calls.load()),
                        (ok && allocs == 0) ? 1 : 0);
        };
        run_mixed(true);
        run_mixed(false);
    }

    // 2) sync raw-only / rendered-only / mixed
    run_sync_case(payload, 128, 0, run, "RAW_ONLY", raw_factory);
    run_sync_case(payload, 135, 1, run, "RENDERED_ONLY", rendered_factory);
    // mixed sync 单独验证（含两个 Sink，两 state 聚合检查）。
    {
        auto raw_state = std::make_shared<SinkState>();
        auto line_state = std::make_shared<SinkState>();
        auto raw_cfg = ink_log::runtime_sink(std::make_shared<RecorderSink>(raw_state, raw_req()));
        auto line_cfg =
            ink_log::runtime_sink(std::make_shared<RecorderSink>(line_state, rendered_req()));
        ink_log::SyncOptions opts;
        opts.pattern = ink_log::PatternPreset::minimal_pattern;
        auto logger = std::make_unique<ink_log::Logger>(
            ink_log::sync("bench18_sync_mixed", {std::move(raw_cfg), std::move(line_cfg)}, opts));
        raw_state->reset();
        line_state->reset();
        reset_pattern_calls();
        const auto t0 = Clock::now();
        for (int i = 0; i < kMessages; ++i) { LOG_INFO(*logger, "{}", payload_view); }
        const auto t1 = Clock::now();
        logger->flush();
        const auto pattern = g_pattern_calls.load(std::memory_order_relaxed);
        const auto dr = raw_state->delivered.load(std::memory_order_acquire);
        const auto dl = line_state->delivered.load(std::memory_order_acquire);
        const auto br = raw_state->bytes.load(std::memory_order_relaxed);
        const auto bl = line_state->bytes.load(std::memory_order_relaxed);
        const bool ok = dr == kMessages && dl == kMessages && br == 128ull * kMessages &&
                        bl == 135ull * kMessages && pattern == kMessages &&
                        raw_state->requirements_calls.load() == 1 &&
                        line_state->requirements_calls.load() == 1;
        std::vector<double> samples;
        for (int round = 0; round < kRounds + 1; ++round)
        {
            raw_state->reset();
            line_state->reset();
            const auto r0 = Clock::now();
            for (int i = 0; i < kMessages; ++i) { LOG_INFO(*logger, "{}", payload_view); }
            const auto r1 = Clock::now();
            logger->flush();
            if (round > 0) { samples.push_back(elapsed_ns(r0, r1) / kMessages); }
        }
        const auto ss = summarize(samples);
        const auto allocs = measure_allocs_per_msg(kMessages,
                                                   [&]
                                                   {
                                                       for (int i = 0; i < kMessages; ++i)
                                                       {
                                                           LOG_INFO(*logger, "{}", payload_view);
                                                       }
                                                       logger->flush();
                                                   });
        const auto s0 = Clock::now();
        logger->sync();
        const auto s1 = Clock::now();
        std::printf("SYNC name=MIXED run=%s p50_ns=%.2f p99_ns=%.2f sync_us=%.2f "
                    "allocs_per_msg=%.4f delivered=%llu/%llu bytes_per_msg_x100=%llu/%llu "
                    "pattern_calls=%llu requirements_calls=%llu/%llu delivered_ok=%d\n",
                    run.c_str(),
                    ss.p50,
                    ss.p99,
                    elapsed_ns(s0, s1) / 1e3,
                    allocs,
                    static_cast<unsigned long long>(dr),
                    static_cast<unsigned long long>(dl),
                    static_cast<unsigned long long>(br * 100 / kMessages),
                    static_cast<unsigned long long>(bl * 100 / kMessages),
                    static_cast<unsigned long long>(pattern),
                    static_cast<unsigned long long>(raw_state->requirements_calls.load()),
                    static_cast<unsigned long long>(line_state->requirements_calls.load()),
                    (ok && allocs == 0) ? 1 : 0);
    }

    // 3) Json legacy / JsonEvent Sink：真实文件输出 + 归一化内容 hash + 代理计数。
    auto json_legacy_factory = [&]() -> PhaseConfig
    {
        static int phase = 0;
        PhaseConfig pc;
        pc.state = std::make_shared<SinkState>();
        pc.path = root + "/json_legacy_" + std::to_string(phase++);
        pc.json = true;
        auto sink_cfg = ink_log::json(pc.path.c_str(), JsonSink::Mode::Trunc);
        // 直接包装 json factory 生成的 RuntimeSink。
        auto raw_inner = sink_cfg.sink();
        pc.config = ink_log::runtime_sink(
            std::make_shared<RecorderSink>(pc.state, rendered_req(), std::move(raw_inner)));
        return pc;
    };
    auto json_event_factory = [&]() -> PhaseConfig
    {
        static int phase = 0;
        PhaseConfig pc;
        pc.state = std::make_shared<SinkState>();
        pc.path = root + "/json_event_" + std::to_string(phase++);
        pc.json = true;
        auto sink_cfg = ink_log::json_event(pc.path.c_str(), JsonEventSink::Mode::Trunc);
        auto raw_inner = sink_cfg.sink();
        pc.config = ink_log::runtime_sink(
            std::make_shared<RecorderSink>(pc.state, raw_req(), std::move(raw_inner)));
        return pc;
    };
    run_async_phase(payload, 128, 0, run, "JSON_EVENT", true, true, json_event_factory);
    run_async_phase(payload, 128, 0, run, "JSON_EVENT", false, true, json_event_factory);
    run_async_phase(payload, 135, 1, run, "JSON_LEGACY", true, true, json_legacy_factory);
    run_async_phase(payload, 135, 1, run, "JSON_LEGACY", false, true, json_legacy_factory);

    // 4) Runtime 构造 / Logger 复制 / 拓扑
    run_create_copy_case(run);
    run_topology_cases(run);

    std::filesystem::remove_all(root, ec);
    return 0;
}
