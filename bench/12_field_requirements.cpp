// Step 06A：字段需求（按需共享批次时间）端到端基准
//
// 对比：
//   minimal        MinimalPattern（不采集共享 system_clock::now）
//   minimal_forced MinimalPattern + 强制旧行为（每轮仍采集共享时间，仅作因果对照）
//   default        DefaultPattern（Time + Message）
//   full           FullPattern（Time + ThreadId + SourceLocation + Message）
// 场景：
//   BURST 预先入队（gate 暂停后端）→ 释放闸门后台排空 → flush → teardown；单/4 生产者
//   STREAM 每发一条消息等待交付的单消息后台 drain 延迟（大量样本）
//   FLUSH  批量入队后 flush() 往返
//   STOP   stop() 收尾（含后端 join 与 flush_all）
// NullSink 与文件 Sink（与 FileSink 相同的 fopen + write_stream_unlocked 路径）。
// 输出完整统计 P50/P99、样本数、调用数、交付数与 delivered_ok。

#include "step04_bench_common.hpp"

#include <algorithm>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#ifdef __linux__
    #include <sched.h>
    #include <unistd.h>
#endif

namespace
{

using namespace step04;
constexpr char kLogName[] = "step06a";

int g_pin_main = 0;
int g_pin_backend = 2;
#ifdef __linux__
cpu_set_t g_initial_cpuset;
bool g_have_initial = false;
#endif

bool pin_current_cpu(int cpu) noexcept
{
#ifdef __linux__
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return ::sched_setaffinity(0, sizeof(set), &set) == 0;
#else
    (void)cpu;
    return false;
#endif
}

bool pin_current_except(int cpu) noexcept
{
#ifdef __linux__
    if (!g_have_initial) { return false; }
    cpu_set_t set;
    CPU_ZERO(&set);
    const long online = ::sysconf(_SC_NPROCESSORS_CONF);
    const int limit = online >= 10 ? 10 : static_cast<int>(online);
    for (int c = 0; c < limit; ++c)
    {
        if (c != cpu && CPU_ISSET(c, &g_initial_cpuset)) { CPU_SET(c, &set); }
    }
    return ::sched_setaffinity(0, sizeof(set), &set) == 0;
#else
    (void)cpu;
    return false;
#endif
}

void warmup_cpu(int cpu, int ms)
{
    auto body = [cpu, ms]
    {
        if (cpu >= 0) { (void)pin_current_cpu(cpu); }
        const auto end = Clock::now() + std::chrono::milliseconds(ms);
        volatile std::uint64_t x = 0x9e3779b97f4a7c15ull;
        while (Clock::now() < end)
        {
            for (int i = 0; i < 1024; ++i) { x = x * 6364136223846793005ull + 1; }
        }
        (void)x;
    };
    std::thread t(body);
    t.join();
}

int parse_int(const char* s) { return std::atoi(s); }

const char* kind_name(SinkKind kind) noexcept
{
    switch (kind)
    {
        case SinkKind::Null: return "null";
        case SinkKind::DevNull: return "devnull";
        case SinkKind::File: return "file";
    }
    return "?";
}

const char* pattern_name(int id) noexcept
{
    switch (id)
    {
        case 0: return "minimal";
        case 1: return "minimal_forced";
        case 2: return "default";
        case 3: return "full";
    }
    return "?";
}

// ============================================================
// BURST
// ============================================================
struct BurstResult
{
    double cold_front = 0;
    double cold_drain = 0;
    double cold_flush = 0;
    Summary front;
    Summary drain;
    Summary flush;
    std::size_t front_samples = 0;
    std::size_t drain_samples = 0;
    std::size_t flush_samples = 0;
    long long calls = 0;
    double init_ms = 0;
    double teardown_ms = 0;
    bool delivered_ok = true;
    int delivered_total = 0;
};

template <typename PatternT, SinkKind Kind>
void run_burst(int pid,
               SinkKind /*kind*/,
               bool force_time,
               const char* file_path,
               int messages,
               int rounds,
               int producers)
{
    using SinkT = GateBenchSink<Kind>;
    using Sinks = SinkList<SinkT>;
    using LoggerT = AsyncLogger<PatternT, Sinks, kLogName, 16 * 1024 * 1024, QueueFullPolicy::Block>;
    using CoreT = AsyncLoggerCore<Sinks>;
    using BackendT = ink_log::SharedBackend<Sinks>;

    const int per_producer = messages / producers;
    if (per_producer * producers != messages) { return; }

    BenchSinkState state;
    BurstResult res;
    res.calls = static_cast<long long>(messages) * (rounds + 1);

    if (g_pin_main >= 0) { (void)pin_current_cpu(g_pin_main); }
    auto init0 = Clock::now();
    typename CoreT::BackendConfig cfg {};
    cfg.cpu_affinity = g_pin_backend;
    auto backend = std::make_optional<BackendT>(cfg, SinkT {&state, file_path});
    auto logger = std::make_optional<LoggerT>(backend->core());
    if constexpr (std::is_same_v<PatternT, MinimalPattern>)
    {
        if (force_time) { backend->core()->set_shared_time_required(true); }
    }
    auto init1 = Clock::now();
    res.init_ms = elapsed_ns(init0, init1) / 1e6;
    if (producers > 1) { (void)pin_current_except(g_pin_backend); }

    std::barrier start_barrier(producers + 1);
    std::barrier done_barrier(producers + 1);
    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(producers));
    for (int t = 0; t < producers; ++t)
    {
        workers.emplace_back(
            [&, t]
            {
                const int base = t * per_producer;
                for (int r = 0; r < rounds + 1; ++r)
                {
                    start_barrier.arrive_and_wait();
                    for (int i = 0; i < per_producer; ++i)
                    {
                        LOG_INFO((*logger), "value {}", base + i);
                    }
                    done_barrier.arrive_and_wait();
                }
            });
    }

    std::vector<double> front_samples;
    std::vector<double> drain_samples;
    std::vector<double> flush_samples;
    front_samples.reserve(static_cast<std::size_t>(rounds));
    drain_samples.reserve(static_cast<std::size_t>(rounds));
    flush_samples.reserve(static_cast<std::size_t>(rounds));

    auto one_round = [&](bool cold)
    {
        state.prepare_gate();
        state.reset_counts();
        const auto t0 = Clock::now();
        start_barrier.arrive_and_wait();
        done_barrier.arrive_and_wait();
        const auto t1 = Clock::now();
        const bool blocked_ok = state.delivered.load(std::memory_order_acquire) == 0;
        state.release_gate();
        const auto t2 = Clock::now();
        const bool drain_ok = wait_delivered(state, static_cast<std::uint64_t>(messages));
        const auto t3 = Clock::now();
        const auto f0 = Clock::now();
        backend->flush();
        const auto f1 = Clock::now();
        const bool ok = blocked_ok && drain_ok &&
                        state.delivered.load(std::memory_order_acquire) ==
                            static_cast<std::uint64_t>(messages);
        res.delivered_ok = res.delivered_ok && ok;
        res.delivered_total += ok ? 1 : 0;
        const double front_ns = elapsed_ns(t0, t1) / messages;
        const double drain_ns = elapsed_ns(t2, t3) / messages;
        const double flush_us = elapsed_ns(f0, f1) / 1e3;
        if (cold)
        {
            res.cold_front = front_ns;
            res.cold_drain = drain_ns;
            res.cold_flush = flush_us;
        }
        else
        {
            front_samples.push_back(front_ns);
            drain_samples.push_back(drain_ns);
            flush_samples.push_back(flush_us);
        }
    };

    one_round(true);
    for (int r = 0; r < rounds; ++r) { one_round(false); }

    for (auto& t : workers) { t.join(); }

    auto td0 = Clock::now();
    logger.reset();
    backend.reset();
    auto td1 = Clock::now();
    res.teardown_ms = elapsed_ns(td0, td1) / 1e6;

    res.front = summarize(front_samples);
    res.drain = summarize(drain_samples);
    res.flush = summarize(flush_samples);
    res.front_samples = res.front.samples;
    res.drain_samples = res.drain.samples;
    res.flush_samples = res.flush.samples;

    std::printf("BURST pattern=%s sink=%s producers=%d messages=%d rounds=%d "
                "init_ms=%.3f cold_front_ns=%.2f cold_drain_ns=%.2f cold_flush_us=%.2f "
                "front_p50_ns=%.2f front_p99_ns=%.2f front_samples=%zu "
                "drain_p50_ns=%.2f drain_p99_ns=%.2f drain_samples=%zu "
                "flush_p50_us=%.2f flush_p99_us=%.2f flush_samples=%zu "
                "teardown_ms=%.3f calls=%lld delivered_rounds=%d delivered_ok=%d\n",
                pattern_name(pid),
                kind_name(Kind),
                producers,
                messages,
                rounds,
                res.init_ms,
                res.cold_front,
                res.cold_drain,
                res.cold_flush,
                res.front.p50,
                res.front.p99,
                res.front_samples,
                res.drain.p50,
                res.drain.p99,
                res.drain_samples,
                res.flush.p50,
                res.flush.p99,
                res.flush_samples,
                res.teardown_ms,
                res.calls,
                res.delivered_total,
                res.delivered_ok ? 1 : 0);
}

template <SinkKind Kind>
void dispatch_burst(int pid,
                    bool force_time,
                    const char* file_path,
                    int messages,
                    int rounds,
                    int producers)
{
    switch (pid)
    {
        case 0:
            run_burst<MinimalPattern, Kind>(
                pid, Kind, false, file_path, messages, rounds, producers);
            break;
        case 1:
            run_burst<MinimalPattern, Kind>(
                pid, Kind, true, file_path, messages, rounds, producers);
            break;
        case 2:
            run_burst<DefaultPattern, Kind>(
                pid, Kind, false, file_path, messages, rounds, producers);
            break;
        case 3:
            run_burst<FullPattern, Kind>(
                pid, Kind, false, file_path, messages, rounds, producers);
            break;
    }
}

// ============================================================
// STREAM（每发 1 条等待交付）
// ============================================================
template <typename PatternT, SinkKind Kind>
void run_stream(int pid,
                SinkKind /*kind*/,
                bool force_time,
                const char* file_path,
                int samples,
                int warmup_iters)
{
    using SinkT = BenchSink<Kind>;
    using Sinks = SinkList<SinkT>;
    using LoggerT = AsyncLogger<PatternT, Sinks, kLogName, 16 * 1024 * 1024, QueueFullPolicy::Block>;
    using CoreT = AsyncLoggerCore<Sinks>;
    using BackendT = ink_log::SharedBackend<Sinks>;

    BenchSinkState state;
    if (g_pin_main >= 0) { (void)pin_current_cpu(g_pin_main); }
    auto init0 = Clock::now();
    typename CoreT::BackendConfig cfg {};
    cfg.cpu_affinity = g_pin_backend;
    auto backend = std::make_optional<BackendT>(cfg, SinkT {&state, file_path});
    auto logger = std::make_optional<LoggerT>(backend->core());
    if constexpr (std::is_same_v<PatternT, MinimalPattern>)
    {
        if (force_time) { backend->core()->set_shared_time_required(true); }
    }
    auto init1 = Clock::now();
    const double init_ms = elapsed_ns(init0, init1) / 1e6;

    auto one = [&](int i) -> double
    {
        state.reset_counts();
        const auto t0 = Clock::now();
        LOG_INFO((*logger), "value {}", i);
        const bool ok = wait_delivered(state, 1);
        const auto t1 = Clock::now();
        if (!ok) { throw std::runtime_error("stream delivery failed"); }
        return elapsed_ns(t0, t1);
    };

    double cold = one(-1);
    long long calls = 1;
    bool ok = true;
    for (int i = 0; i < warmup_iters; ++i)
    {
        (void)one(i);
        ++calls;
    }
    std::vector<double> vals;
    vals.reserve(static_cast<std::size_t>(samples));
    for (int i = 0; i < samples; ++i)
    {
        vals.push_back(one(i));
        ++calls;
    }
    const auto summary = summarize(vals);
    // 额外验证完整交付数：最后 100 条连发后 flush 核对。
    constexpr int kBurst = 100;
    state.reset_counts();
    for (int i = 0; i < kBurst; ++i) { LOG_INFO((*logger), "burst {}", i); }
    backend->flush();
    ok = state.delivered.load(std::memory_order_acquire) == kBurst;
    calls += kBurst;

    auto td0 = Clock::now();
    logger.reset();
    backend.reset();
    auto td1 = Clock::now();
    const double teardown_ms = elapsed_ns(td0, td1) / 1e6;

    std::printf("STREAM pattern=%s sink=%s samples=%zu warmup=%d cold_ns=%.2f "
                "p50_ns=%.2f p99_ns=%.2f max_ns=%.2f calls=%lld init_ms=%.3f "
                "teardown_ms=%.3f delivered_ok=%d\n",
                pattern_name(pid),
                kind_name(Kind),
                summary.samples,
                warmup_iters,
                cold,
                summary.p50,
                summary.p99,
                summary.max,
                calls,
                init_ms,
                teardown_ms,
                ok ? 1 : 0);
}

template <SinkKind Kind>
void dispatch_stream(int pid,
                     bool force_time,
                     const char* file_path,
                     int samples,
                     int warmup_iters)
{
    switch (pid)
    {
        case 0:
            run_stream<MinimalPattern, Kind>(pid, Kind, false, file_path, samples, warmup_iters);
            break;
        case 1:
            run_stream<MinimalPattern, Kind>(pid, Kind, true, file_path, samples, warmup_iters);
            break;
        case 2:
            run_stream<DefaultPattern, Kind>(pid, Kind, false, file_path, samples, warmup_iters);
            break;
        case 3:
            run_stream<FullPattern, Kind>(pid, Kind, false, file_path, samples, warmup_iters);
            break;
    }
}

// ============================================================
// FLUSH
// ============================================================
template <typename PatternT, SinkKind Kind>
void run_flush(int pid,
               SinkKind /*kind*/,
               bool force_time,
               const char* file_path,
               int samples,
               int batch)
{
    using SinkT = BenchSink<Kind>;
    using Sinks = SinkList<SinkT>;
    using LoggerT = AsyncLogger<PatternT, Sinks, kLogName, 16 * 1024 * 1024, QueueFullPolicy::Block>;
    using CoreT = AsyncLoggerCore<Sinks>;
    using BackendT = ink_log::SharedBackend<Sinks>;

    BenchSinkState state;
    if (g_pin_main >= 0) { (void)pin_current_cpu(g_pin_main); }
    typename CoreT::BackendConfig cfg {};
    cfg.cpu_affinity = g_pin_backend;
    auto init0 = Clock::now();
    auto backend = std::make_optional<BackendT>(cfg, SinkT {&state, file_path});
    auto logger = std::make_optional<LoggerT>(backend->core());
    if constexpr (std::is_same_v<PatternT, MinimalPattern>)
    {
        if (force_time) { backend->core()->set_shared_time_required(true); }
    }
    auto init1 = Clock::now();
    const double init_ms = elapsed_ns(init0, init1) / 1e6;

    auto one = [&](int base) -> double
    {
        state.reset_counts();
        for (int i = 0; i < batch; ++i) { LOG_INFO((*logger), "value {}", base + i); }
        const auto f0 = Clock::now();
        backend->flush();
        const auto f1 = Clock::now();
        if (state.delivered.load(std::memory_order_acquire) !=
                static_cast<std::uint64_t>(batch) ||
            state.flushes.load(std::memory_order_acquire) == 0)
        {
            throw std::runtime_error("flush delivery failed");
        }
        return elapsed_ns(f0, f1) / 1e3;
    };

    double cold = one(-1);
    for (int i = 0; i < 20; ++i) { (void)one(100000 + i * batch); }
    std::vector<double> vals;
    vals.reserve(static_cast<std::size_t>(samples));
    for (int i = 0; i < samples; ++i)
    {
        vals.push_back(one(200000 + i * batch));
    }
    const auto summary = summarize(vals);
    long long calls = static_cast<long long>(batch) * (1 + 20 + samples);

    auto td0 = Clock::now();
    logger.reset();
    backend.reset();
    auto td1 = Clock::now();
    const double teardown_ms = elapsed_ns(td0, td1) / 1e6;

    std::printf("FLUSH pattern=%s sink=%s samples=%zu batch=%d cold_us=%.3f "
                "p50_us=%.3f p99_us=%.3f max_us=%.3f calls=%lld init_ms=%.3f "
                "teardown_ms=%.3f delivered_ok=1\n",
                pattern_name(pid),
                kind_name(Kind),
                summary.samples,
                batch,
                cold,
                summary.p50,
                summary.p99,
                summary.max,
                calls,
                init_ms,
                teardown_ms);
}

template <SinkKind Kind>
void dispatch_flush(int pid,
                    bool force_time,
                    const char* file_path,
                    int samples,
                    int batch)
{
    switch (pid)
    {
        case 0:
            run_flush<MinimalPattern, Kind>(pid, Kind, false, file_path, samples, batch);
            break;
        case 1:
            run_flush<MinimalPattern, Kind>(pid, Kind, true, file_path, samples, batch);
            break;
        case 2:
            run_flush<DefaultPattern, Kind>(pid, Kind, false, file_path, samples, batch);
            break;
        case 3:
            run_flush<FullPattern, Kind>(pid, Kind, false, file_path, samples, batch);
            break;
    }
}

// ============================================================
// STOP
// ============================================================
template <typename PatternT, SinkKind Kind>
void run_stop(int pid,
              SinkKind /*kind*/,
              bool force_time,
              const char* file_path,
              int iterations,
              int batch)
{
    using SinkT = BenchSink<Kind>;
    using Sinks = SinkList<SinkT>;
    using LoggerT = AsyncLogger<PatternT, Sinks, kLogName, 16 * 1024 * 1024, QueueFullPolicy::Block>;
    using CoreT = AsyncLoggerCore<Sinks>;
    using BackendT = ink_log::SharedBackend<Sinks>;

    double cold_ms = 0;
    std::vector<double> vals;
    vals.reserve(static_cast<std::size_t>(iterations));
    long long calls = 0;
    bool ok_all = true;
    for (int it = -1; it < iterations; ++it)
    {
        BenchSinkState state;
        if (g_pin_main >= 0) { (void)pin_current_cpu(g_pin_main); }
        typename CoreT::BackendConfig cfg {};
        cfg.cpu_affinity = g_pin_backend;
        auto backend = std::make_optional<BackendT>(cfg, SinkT {&state, file_path});
        auto logger = std::make_optional<LoggerT>(backend->core());
        if constexpr (std::is_same_v<PatternT, MinimalPattern>)
        {
            if (force_time) { backend->core()->set_shared_time_required(true); }
        }
        for (int i = 0; i < batch; ++i) { LOG_INFO((*logger), "value {}", it + i); }
        const auto t0 = Clock::now();
        backend->core()->stop();
        const auto t1 = Clock::now();
        const double ms = elapsed_ns(t0, t1) / 1e6;
        const bool ok = state.delivered.load(std::memory_order_acquire) ==
                        static_cast<std::uint64_t>(batch);
        ok_all = ok_all && ok;
        calls += batch;
        if (it < 0)
        {
            cold_ms = ms;
        }
        else if (it == 0)
        {
            // 首次 stop 作为冷启动样本，不计入稳态 P50/P99。
        }
        else
        {
            vals.push_back(ms);
        }
        // 显式销毁顺序：logger 后 backend（Core 已 Stopped）。
        logger.reset();
        backend.reset();
    }
    const auto summary = summarize(vals);
    std::printf("STOP pattern=%s sink=%s samples=%zu iterations=%d batch=%d "
                "cold_ms=%.3f p50_ms=%.3f p99_ms=%.3f max_ms=%.3f calls=%lld "
                "delivered_ok=%d\n",
                pattern_name(pid),
                kind_name(Kind),
                summary.samples,
                iterations,
                batch,
                cold_ms,
                summary.p50,
                summary.p99,
                summary.max,
                calls,
                ok_all ? 1 : 0);
}

template <SinkKind Kind>
void dispatch_stop(int pid,
                   bool force_time,
                   const char* file_path,
                   int iterations,
                   int batch)
{
    switch (pid)
    {
        case 0:
            run_stop<MinimalPattern, Kind>(pid, Kind, false, file_path, iterations, batch);
            break;
        case 1:
            run_stop<MinimalPattern, Kind>(pid, Kind, true, file_path, iterations, batch);
            break;
        case 2:
            run_stop<DefaultPattern, Kind>(pid, Kind, false, file_path, iterations, batch);
            break;
        case 3:
            run_stop<FullPattern, Kind>(pid, Kind, false, file_path, iterations, batch);
            break;
    }
}

} // namespace

int main(int argc, char** argv)
{
    std::string section = "all";
    std::string file_path = "/home/firma/ink_log_step06a_bench.log";
    int burst_messages = 20000;
    int rounds = 7;
    int stream_samples = 10000;
    int stream_warmup = 500;
    int flush_samples = 200;
    int flush_batch = 64;
    int stop_iterations = 15;
    int stop_batch = 1000;

    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--section" && i + 1 < argc) { section = argv[++i]; }
        else if (arg == "--file" && i + 1 < argc) { file_path = argv[++i]; }
        else if (arg == "--messages" && i + 1 < argc) { burst_messages = parse_int(argv[++i]); }
        else if (arg == "--rounds" && i + 1 < argc) { rounds = parse_int(argv[++i]); }
        else if (arg == "--stream-samples" && i + 1 < argc) { stream_samples = parse_int(argv[++i]); }
        else if (arg == "--flush-samples" && i + 1 < argc) { flush_samples = parse_int(argv[++i]); }
        else if (arg == "--stop-iterations" && i + 1 < argc) { stop_iterations = parse_int(argv[++i]); }
        else if (arg == "--pin-main" && i + 1 < argc) { g_pin_main = parse_int(argv[++i]); }
        else if (arg == "--pin-backend" && i + 1 < argc) { g_pin_backend = parse_int(argv[++i]); }
    }

#ifdef __linux__
    if (::sched_getaffinity(0, sizeof(g_initial_cpuset), &g_initial_cpuset) == 0)
    {
        g_have_initial = true;
    }
#endif
    warmup_cpu(g_pin_main, 300);
    if (g_pin_backend >= 0 && g_pin_backend != g_pin_main) { warmup_cpu(g_pin_backend, 300); }

    std::printf("CONFIG tool=bench_field_requirements section=%s burst_messages=%d rounds=%d "
                "stream_samples=%d flush_samples=%d stop_iterations=%d pin_main=%d "
                "pin_backend=%d cxx=%ld compiler=%s\n",
                section.c_str(),
                burst_messages,
                rounds,
                stream_samples,
                flush_samples,
                stop_iterations,
                g_pin_main,
                g_pin_backend,
                static_cast<long>(__cplusplus),
                __VERSION__);

    const bool all = section == "all";
    const bool burst = all || section == "burst";
    const bool stream = all || section == "stream";
    const bool flush = all || section == "flush";
    const bool stop = all || section == "stop";

    if (burst)
    {
        for (int p = 0; p < 4; ++p)
        {
            for (int producers : {1, 4})
            {
                dispatch_burst<SinkKind::Null>(p, p == 1, nullptr, burst_messages, rounds,
                                               producers);
                dispatch_burst<SinkKind::File>(p, p == 1, file_path.c_str(),
                                               std::min(burst_messages, 10000), rounds,
                                               producers);
            }
        }
    }
    if (stream)
    {
        for (int p = 0; p < 4; ++p)
        {
            dispatch_stream<SinkKind::Null>(p, p == 1, nullptr, stream_samples, stream_warmup);
            dispatch_stream<SinkKind::File>(p, p == 1, file_path.c_str(), stream_samples,
                                            stream_warmup);
        }
    }
    if (flush)
    {
        for (int p = 0; p < 4; ++p)
        {
            dispatch_flush<SinkKind::Null>(p, p == 1, nullptr, flush_samples, flush_batch);
            dispatch_flush<SinkKind::File>(p, p == 1, file_path.c_str(), flush_samples,
                                           flush_batch);
        }
    }
    if (stop)
    {
        for (int p = 0; p < 4; ++p)
        {
            dispatch_stop<SinkKind::Null>(p, p == 1, nullptr, stop_iterations, stop_batch);
            dispatch_stop<SinkKind::File>(p, p == 1, file_path.c_str(), stop_iterations,
                                          stop_batch);
        }
    }
    return 0;
}
