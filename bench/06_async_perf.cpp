// Step 04 performance baseline: sync / async front / backend drain /
// multi-producer throughput & latency / sink & payload matrix.
//
// 只用于基准审计与测量，不包含生产代码优化。所有异步测量都核对 Sink
// 实际收到的消息数；同步/异步前端计时不包含 flush、logger 初始化和析构。

#include "step04_bench_common.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{

using namespace step04;

std::atomic<long long> g_allocations {0};
thread_local bool g_count_allocations = false;

} // namespace

void* operator new(std::size_t size)
{
    if (g_count_allocations) { g_allocations.fetch_add(1, std::memory_order_relaxed); }
    if (void* p = std::malloc(size)) { return p; }
    throw std::bad_alloc {};
}
void* operator new[](std::size_t size)
{
    if (g_count_allocations) { g_allocations.fetch_add(1, std::memory_order_relaxed); }
    if (void* p = std::malloc(size)) { return p; }
    throw std::bad_alloc {};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace
{

using namespace step04;

struct Payloads
{
    std::string str64 = std::string(64, 'x');
    std::string str256 = std::string(256, 'y');
    std::string_view sv64 {str64};
    const char* c_short = "short-text";
    const char* c64 = str64.c_str();
    const char* c256 = str256.c_str();
};

Summary single_sample(double value)
{
    Summary s;
    s.min = value;
    s.p50 = value;
    s.p99 = value;
    s.p99_9 = value;
    s.max = value;
    s.samples = 1;
    return s;
}

template <SinkKind Kind, typename PatternT>
auto make_sync_logger(BenchSinkState* state, const char* file_path, PatternT pattern)
{
    return sync_logger<ThreadSafe::False, "step04_sync">() | std::move(pattern) |
           BenchSink<Kind> {state, file_path};
}

template <SinkKind Kind, std::size_t Capacity, QueueFullPolicy Policy, typename PatternT>
auto make_async_logger(BenchSinkState* state, const char* file_path, PatternT pattern)
{
    return async_logger<"step04_async", Capacity, Policy>() | std::move(pattern) |
           BenchSink<Kind> {state, file_path};
}

template <SinkKind Kind, std::size_t Capacity, QueueFullPolicy Policy, typename PatternT>
auto make_gate_logger(BenchSinkState* state, const char* file_path, PatternT pattern)
{
    return async_logger<"step04_gate", Capacity, Policy>() | std::move(pattern) |
           GateBenchSink<Kind> {state, file_path};
}

template <typename MakeLogger, typename Emit>
void run_sync(const char* scenario,
              const char* sink_name,
              const char* pattern_name,
              int messages,
              int rounds,
              BenchSinkState& state,
              MakeLogger make_logger,
              Emit emit)
{
    using LoggerType = decltype(make_logger());
    std::optional<LoggerType> holder;
    const auto init0 = now();
    holder.emplace(make_logger());
    holder->ensure_materialized();
    const auto init1 = now();
    const double init_ms = elapsed_ns(init0, init1) / 1e6;

    auto one_round = [&]() -> std::pair<double, double>
    {
        state.reset_counts();
        const auto t0 = now();
        emit(*holder, messages);
        const auto t1 = now();
        const auto tf0 = now();
        holder->flush();
        const auto tf1 = now();
        return {elapsed_ns(t0, t1) / messages, elapsed_ns(tf0, tf1)};
    };

    bool delivered_ok = true;
    state.reset_counts();
    const auto cold = one_round();
    delivered_ok = delivered_ok && state.delivered.load() == static_cast<std::uint64_t>(messages);

    std::vector<double> steady_ns;
    std::vector<double> flush_ns;
    steady_ns.reserve(rounds);
    flush_ns.reserve(rounds);
    for (int r = 0; r < rounds; ++r)
    {
        const auto sample = one_round();
        delivered_ok = delivered_ok && state.delivered.load() == static_cast<std::uint64_t>(messages);
        steady_ns.push_back(sample.first);
        flush_ns.push_back(sample.second);
    }

    const int alloc_messages = std::min(messages, 20000);
    double allocs_per_msg = 0;
    if (alloc_messages > 0)
    {
        state.reset_counts();
        g_allocations.store(0, std::memory_order_relaxed);
        g_count_allocations = true;
        emit(*holder, alloc_messages);
        g_count_allocations = false;
        holder->flush();
        delivered_ok =
            delivered_ok && state.delivered.load() == static_cast<std::uint64_t>(alloc_messages);
        allocs_per_msg = static_cast<double>(g_allocations.load()) / alloc_messages;
    }

    const auto teardown0 = now();
    holder.reset();
    const auto teardown1 = now();

    const auto steady = summarize(steady_ns);
    const auto flushes = summarize(flush_ns);
    print_sync_line(scenario,
                    sink_name,
                    pattern_name,
                    messages,
                    rounds,
                    single_sample(cold.first),
                    steady,
                    init_ms,
                    single_sample(flushes.p50 / 1e6),
                    elapsed_ns(teardown0, teardown1) / 1e6,
                    allocs_per_msg,
                    delivered_ok);
}

template <typename MakeLogger, typename Emit>
void run_async_single(const char* scenario,
                      const char* sink_name,
                      const char* pattern_name,
                      const char* policy_name,
                      int cap_mb,
                      int messages,
                      int rounds,
                      BenchSinkState& state,
                      MakeLogger make_logger,
                      Emit emit)
{
    using LoggerType = decltype(make_logger());
    std::optional<LoggerType> holder;
    const auto init0 = now();
    holder.emplace(make_logger());
    holder->ensure_materialized();
    const auto init1 = now();
    const double init_ms = elapsed_ns(init0, init1) / 1e6;

    struct Round
    {
        double front_ns;
        double drain_ns;
        double flush_ns;
        bool ok;
    };

    auto one_round = [&]() -> Round
    {
        state.reset_counts();
        const auto t0 = now();
        emit(*holder, messages);
        const auto t1 = now();
        const bool drain_ok = wait_delivered(state, static_cast<std::uint64_t>(messages));
        const auto t2 = now();
        const auto tf0 = now();
        holder->flush();
        const auto tf1 = now();
        const bool ok = drain_ok &&
                        state.delivered.load() == static_cast<std::uint64_t>(messages);
        return {elapsed_ns(t0, t1) / messages,
                elapsed_ns(t1, t2) / messages,
                elapsed_ns(tf0, tf1),
                ok};
    };

    bool delivered_ok = true;
    const auto cold = one_round();
    delivered_ok = delivered_ok && cold.ok;

    std::vector<double> fronts;
    std::vector<double> drains;
    std::vector<double> totals;
    std::vector<double> flushes;
    fronts.reserve(rounds);
    drains.reserve(rounds);
    totals.reserve(rounds);
    flushes.reserve(rounds);
    for (int r = 0; r < rounds; ++r)
    {
        const auto sample = one_round();
        delivered_ok = delivered_ok && sample.ok;
        fronts.push_back(sample.front_ns);
        drains.push_back(sample.drain_ns);
        totals.push_back(sample.front_ns + sample.drain_ns);
        flushes.push_back(sample.flush_ns);
    }

    const int alloc_messages = std::min(messages, 20000);
    double allocs_per_msg = 0;
    if (alloc_messages > 0)
    {
        state.reset_counts();
        g_allocations.store(0, std::memory_order_relaxed);
        g_count_allocations = true;
        emit(*holder, alloc_messages);
        g_count_allocations = false;
        const bool alloc_ok = wait_delivered(state, static_cast<std::uint64_t>(alloc_messages));
        holder->flush();
        delivered_ok = delivered_ok && alloc_ok &&
                       state.delivered.load() == static_cast<std::uint64_t>(alloc_messages);
        allocs_per_msg = static_cast<double>(g_allocations.load()) / alloc_messages;
    }

    const auto teardown0 = now();
    holder.reset();
    const auto teardown1 = now();

    const auto fs = summarize(fronts);
    const auto ds = summarize(drains);
    const auto ts = summarize(totals);
    const auto fl = summarize(flushes);

    std::printf("ASYNC scenario=%s sink=%s pattern=%s policy=%s cap_mb=%d messages=%d rounds=%d "
                "init_ms=%.3f cold_front_ns=%.2f cold_drain_ns=%.2f "
                "front_med_ns=%.2f front_p99_ns=%.2f front_max_ns=%.2f "
                "drain_med_ns=%.2f drain_p99_ns=%.2f drain_max_ns=%.2f "
                "total_med_ns=%.2f total_p99_ns=%.2f "
                "flush_p50_us=%.2f flush_p99_us=%.2f teardown_ms=%.3f "
                "allocs_per_msg=%.4f delivered_ok=%d\n",
                scenario,
                sink_name,
                pattern_name,
                policy_name,
                cap_mb,
                messages,
                rounds,
                init_ms,
                cold.front_ns,
                cold.drain_ns,
                fs.p50,
                fs.p99,
                fs.max,
                ds.p50,
                ds.p99,
                ds.max,
                ts.p50,
                ts.p99,
                fl.p50 / 1e3,
                fl.p99 / 1e3,
                elapsed_ns(teardown0, teardown1) / 1e6,
                allocs_per_msg,
                delivered_ok ? 1 : 0);
}

template <typename MakeLogger, typename Emit>
void run_async_gated(const char* scenario,
                     const char* sink_name,
                     const char* pattern_name,
                     int cap_mb,
                     int messages,
                     int rounds,
                     BenchSinkState& state,
                     MakeLogger make_logger,
                     Emit emit)
{
    using LoggerType = decltype(make_logger());
    std::optional<LoggerType> holder;
    const auto init0 = now();
    holder.emplace(make_logger());
    holder->ensure_materialized();
    const auto init1 = now();
    const double init_ms = elapsed_ns(init0, init1) / 1e6;

    struct Round
    {
        double front_ns;
        double drain_ns;
        double flush_ns;
        bool ok;
    };

    auto one_round = [&]() -> Round
    {
        state.prepare_gate();
        state.reset_counts();
        const auto t0 = now();
        emit(*holder, messages);
        const auto t1 = now();
        const bool front_blocked = state.delivered.load(std::memory_order_acquire) == 0;
        state.release_gate();
        const auto t2 = now();
        const bool drain_ok = wait_delivered(state, static_cast<std::uint64_t>(messages));
        const auto t3 = now();
        const auto tf0 = now();
        holder->flush();
        const auto tf1 = now();
        const bool ok = front_blocked && drain_ok &&
                        state.delivered.load() == static_cast<std::uint64_t>(messages);
        return {elapsed_ns(t0, t1) / messages,
                elapsed_ns(t2, t3) / messages,
                elapsed_ns(tf0, tf1),
                ok};
    };

    bool delivered_ok = true;
    const auto cold = one_round();
    delivered_ok = delivered_ok && cold.ok;
    std::vector<double> fronts;
    std::vector<double> drains;
    std::vector<double> flushes;
    fronts.reserve(rounds);
    drains.reserve(rounds);
    flushes.reserve(rounds);
    for (int r = 0; r < rounds; ++r)
    {
        const auto sample = one_round();
        delivered_ok = delivered_ok && sample.ok;
        fronts.push_back(sample.front_ns);
        drains.push_back(sample.drain_ns);
        flushes.push_back(sample.flush_ns);
    }

    const auto teardown0 = now();
    holder.reset();
    const auto teardown1 = now();

    const auto fs = summarize(fronts);
    const auto ds = summarize(drains);
    const auto fl = summarize(flushes);
    std::printf("BACKEND scenario=%s sink=%s pattern=%s policy=Block cap_mb=%d messages=%d rounds=%d "
                "init_ms=%.3f cold_front_ns=%.2f cold_drain_ns=%.2f "
                "front_med_ns=%.2f front_p99_ns=%.2f front_max_ns=%.2f "
                "drain_med_ns=%.2f drain_p99_ns=%.2f drain_max_ns=%.2f "
                "flush_p50_us=%.2f flush_p99_us=%.2f teardown_ms=%.3f delivered_ok=%d\n",
                scenario,
                sink_name,
                pattern_name,
                cap_mb,
                messages,
                rounds,
                init_ms,
                cold.front_ns,
                cold.drain_ns,
                fs.p50,
                fs.p99,
                fs.max,
                ds.p50,
                ds.p99,
                ds.max,
                fl.p50 / 1e3,
                fl.p99 / 1e3,
                elapsed_ns(teardown0, teardown1) / 1e6,
                delivered_ok ? 1 : 0);
}

template <SinkKind Kind, typename PatternT>
auto make_multi_logger(BenchSinkState* state, const char* file_path, PatternT pattern)
{
    return async_logger<"step04_multi", 8 * 1024 * 1024, QueueFullPolicy::Block>() |
           std::move(pattern) | BenchSink<Kind> {state, file_path};
}

template <typename MakeLogger, typename Emit>
void run_multi_throughput(const char* scenario,
                          int threads,
                          int per_thread,
                          int rounds,
                          BenchSinkState& state,
                          MakeLogger make_logger,
                          Emit emit)
{
    using LoggerType = decltype(make_logger());
    std::optional<LoggerType> holder;
    const auto init0 = now();
    holder.emplace(make_logger());
    holder->ensure_materialized();
    const auto init1 = now();
    const double init_ms = elapsed_ns(init0, init1) / 1e6;
    const std::uint64_t total_messages =
        static_cast<std::uint64_t>(threads) * static_cast<std::uint64_t>(per_thread);

    struct Pool
    {
        std::mutex mutex;
        std::condition_variable work_cv;
        std::condition_variable done_cv;
        int generation = 0;
        int completed = 0;
        bool stop = false;
    } pool;

    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(threads));
    for (int t = 0; t < threads; ++t)
    {
        workers.emplace_back(
            [&, t]
            {
                int seen = 0;
                for (;;)
                {
                    {
                        std::unique_lock lk(pool.mutex);
                        pool.work_cv.wait(lk,
                                          [&] { return pool.stop || pool.generation > seen; });
                        if (pool.stop) { break; }
                        seen = pool.generation;
                    }
                    emit(*holder, t, per_thread);
                    {
                        std::scoped_lock lk(pool.mutex);
                        ++pool.completed;
                    }
                    pool.done_cv.notify_all();
                }
            });
    }

    struct Round
    {
        double front_ns;
        double drain_ns;
        double flush_ns;
        bool ok;
    };

    auto one_round = [&]() -> Round
    {
        state.reset_counts();
        const auto t0 = now();
        {
            std::scoped_lock lk(pool.mutex);
            pool.completed = 0;
            ++pool.generation;
        }
        pool.work_cv.notify_all();
        {
            std::unique_lock lk(pool.mutex);
            pool.done_cv.wait(lk, [&] { return pool.completed == threads; });
        }
        const auto t1 = now();
        const bool drain_ok = wait_delivered(state, total_messages);
        const auto t2 = now();
        const auto tf0 = now();
        holder->flush();
        const auto tf1 = now();
        const bool ok = drain_ok && state.delivered.load() == total_messages;
        return {elapsed_ns(t0, t1) / static_cast<double>(total_messages),
                elapsed_ns(t1, t2) / static_cast<double>(total_messages),
                elapsed_ns(tf0, tf1),
                ok};
    };

    bool delivered_ok = true;
    const auto cold = one_round();
    delivered_ok = delivered_ok && cold.ok;
    std::vector<double> fronts;
    std::vector<double> drains;
    std::vector<double> flushes;
    fronts.reserve(rounds);
    drains.reserve(rounds);
    flushes.reserve(rounds);
    for (int r = 0; r < rounds; ++r)
    {
        const auto sample = one_round();
        delivered_ok = delivered_ok && sample.ok;
        fronts.push_back(sample.front_ns);
        drains.push_back(sample.drain_ns);
        flushes.push_back(sample.flush_ns);
    }

    const auto teardown0 = now();
    {
        std::scoped_lock lk(pool.mutex);
        pool.stop = true;
    }
    pool.work_cv.notify_all();
    for (auto& worker : workers) { worker.join(); }
    holder.reset();
    const auto teardown1 = now();

    const auto fs = summarize(fronts);
    const auto ds = summarize(drains);
    const auto fl = summarize(flushes);
    std::printf("MULTI_TP scenario=%s threads=%d per_thread=%d messages=%llu rounds=%d "
                "policy=Block cap_mb_per_ctx=8 init_ms=%.3f cold_front_ns=%.2f cold_drain_ns=%.2f "
                "front_med_ns=%.2f front_p99_ns=%.2f front_max_ns=%.2f "
                "drain_med_ns=%.2f drain_p99_ns=%.2f drain_max_ns=%.2f "
                "throughput_mmsg_s=%.3f flush_p50_us=%.2f teardown_ms=%.3f delivered_ok=%d\n",
                scenario,
                threads,
                per_thread,
                static_cast<unsigned long long>(total_messages),
                rounds,
                init_ms,
                cold.front_ns,
                cold.drain_ns,
                fs.p50,
                fs.p99,
                fs.max,
                ds.p50,
                ds.p99,
                ds.max,
                fs.p50 > 0 ? 1000.0 / fs.p50 : 0.0,
                fl.p50 / 1e3,
                elapsed_ns(teardown0, teardown1) / 1e6,
                delivered_ok ? 1 : 0);
}

template <typename MakeLogger, typename EmitOne>
void run_multi_latency(const char* scenario,
                       int threads,
                       int per_thread,
                       int rounds,
                       BenchSinkState& state,
                       const Summary& clock_overhead,
                       MakeLogger make_logger,
                       EmitOne emit_one)
{
    using LoggerType = decltype(make_logger());
    std::optional<LoggerType> holder;
    const auto init0 = now();
    holder.emplace(make_logger());
    holder->ensure_materialized();
    const auto init1 = now();
    const double init_ms = elapsed_ns(init0, init1) / 1e6;
    const std::uint64_t total_messages =
        static_cast<std::uint64_t>(threads) * static_cast<std::uint64_t>(per_thread);

    std::vector<std::vector<double>> per_worker(static_cast<std::size_t>(threads));
    for (auto& samples : per_worker) { samples.resize(static_cast<std::size_t>(per_thread)); }

    struct Pool
    {
        std::mutex mutex;
        std::condition_variable work_cv;
        std::condition_variable done_cv;
        int generation = 0;
        int completed = 0;
        bool stop = false;
    } pool;

    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(threads));
    for (int t = 0; t < threads; ++t)
    {
        workers.emplace_back(
            [&, t]
            {
                int seen = 0;
                for (;;)
                {
                    {
                        std::unique_lock lk(pool.mutex);
                        pool.work_cv.wait(lk,
                                          [&] { return pool.stop || pool.generation > seen; });
                        if (pool.stop) { break; }
                        seen = pool.generation;
                    }
                    for (int i = 0; i < per_thread; ++i)
                    {
                        const auto a = now();
                        emit_one(*holder, i);
                        const auto b = now();
                        per_worker[static_cast<std::size_t>(t)][static_cast<std::size_t>(i)] =
                            elapsed_ns(a, b);
                    }
                    {
                        std::scoped_lock lk(pool.mutex);
                        ++pool.completed;
                    }
                    pool.done_cv.notify_all();
                }
            });
    }

    auto start_round = [&](std::vector<double>& out_samples) -> bool
    {
        state.reset_counts();
        {
            std::scoped_lock lk(pool.mutex);
            pool.completed = 0;
            ++pool.generation;
        }
        pool.work_cv.notify_all();
        {
            std::unique_lock lk(pool.mutex);
            pool.done_cv.wait(lk, [&] { return pool.completed == threads; });
        }
        for (const auto& slot : per_worker) { out_samples.insert(out_samples.end(), slot.begin(), slot.end()); }
        const bool drain_ok = wait_delivered(state, total_messages);
        holder->flush();
        return drain_ok && state.delivered.load() == total_messages;
    };

    bool delivered_ok = true;
    std::vector<double> cold_samples;
    cold_samples.reserve(total_messages);
    delivered_ok = delivered_ok && start_round(cold_samples);
    const auto cold_summary = summarize(cold_samples);

    std::vector<double> steady_samples;
    steady_samples.reserve(static_cast<std::size_t>(total_messages) * rounds);
    for (int r = 0; r < rounds; ++r)
    {
        delivered_ok = delivered_ok && start_round(steady_samples);
    }
    const auto steady = summarize(steady_samples);

    const auto teardown0 = now();
    {
        std::scoped_lock lk(pool.mutex);
        pool.stop = true;
    }
    pool.work_cv.notify_all();
    for (auto& worker : workers) { worker.join(); }
    holder.reset();
    const auto teardown1 = now();

    std::printf("LAT scenario=%s threads=%d per_thread=%d rounds=%d messages=%d samples=%zu "
                "init_ms=%.3f cold_p50_ns=%.1f cold_p99_ns=%.1f "
                "p50_ns=%.1f p99_ns=%.1f p99_9_ns=%.1f max_ns=%.1f "
                "clock_p50_ns=%.1f clock_p99_ns=%.1f teardown_ms=%.3f delivered_ok=%d\n",
                scenario,
                threads,
                per_thread,
                rounds,
                static_cast<int>(total_messages),
                steady.samples,
                init_ms,
                cold_summary.p50,
                cold_summary.p99,
                steady.p50,
                steady.p99,
                steady.p99_9,
                steady.max,
                clock_overhead.p50,
                clock_overhead.p99,
                elapsed_ns(teardown0, teardown1) / 1e6,
                delivered_ok ? 1 : 0);
}

void run_raw_format(int messages, int rounds, const Payloads& payloads)
{
    auto print_raw = [&](const char* scenario, double cold, const Summary& summary, double allocs)
    {
        std::printf("RAW scenario=%s messages=%d rounds=%d cold_ns=%.2f median_ns=%.2f "
                    "p99_ns=%.2f max_ns=%.2f allocs_per_msg=%.4f\n",
                    scenario,
                    messages,
                    rounds,
                    cold,
                    summary.p50,
                    summary.p99,
                    summary.max,
                    allocs);
    };

    auto run_stack = [&](const char* scenario, auto emit_one)
    {
        char buf[1024];
        auto once = [&]() -> double
        {
            std::uint64_t checksum = 0;
            const auto t0 = now();
            for (int i = 0; i < messages; ++i)
            {
                char* end = emit_one(buf, i);
                checksum += static_cast<std::uint64_t>(end - buf);
                checksum += static_cast<unsigned char>(buf[0]);
                asm volatile("" : "+r"(checksum) :: "memory");
            }
            const auto t1 = now();
            asm volatile("" :: "r"(checksum) : "memory");
            volatile std::uint64_t observed = checksum;
            (void)observed;
            return elapsed_ns(t0, t1) / messages;
        };

        const auto cold = once();
        std::vector<double> samples;
        samples.reserve(rounds);
        for (int r = 0; r < rounds; ++r) { samples.push_back(once()); }
        print_raw(scenario, cold, summarize(samples), 0.0);
    };

    auto run_string = [&](const char* scenario, auto emit_one)
    {
        auto once = [&]() -> double
        {
            std::uint64_t checksum = 0;
            const auto t0 = now();
            for (int i = 0; i < messages; ++i)
            {
                std::string value = emit_one(i);
                checksum += value.size();
                asm volatile("" : "+r"(checksum) :: "memory");
            }
            const auto t1 = now();
            asm volatile("" :: "r"(checksum) : "memory");
            volatile std::uint64_t observed = checksum;
            (void)observed;
            return elapsed_ns(t0, t1) / messages;
        };

        const auto cold = once();
        std::vector<double> samples;
        samples.reserve(rounds);
        for (int r = 0; r < rounds; ++r) { samples.push_back(once()); }

        g_allocations.store(0, std::memory_order_relaxed);
        g_count_allocations = true;
        std::uint64_t checksum = 0;
        for (int i = 0; i < messages; ++i)
        {
            std::string value = emit_one(i);
            checksum += value.size();
        }
        g_count_allocations = false;
        volatile std::uint64_t observed = checksum;
        (void)observed;
        print_raw(scenario,
                  cold,
                  summarize(samples),
                  static_cast<double>(g_allocations.load()) / messages);
    };

    run_stack("stack_int",
              [](char* buf, int i) { return std::format_to(buf, "value {}", i); });
    run_stack("stack_str64",
              [&](char* buf, int) { return std::format_to(buf, "{}", payloads.str64); });
    run_string("string_alloc_int", [](int i) { return std::format("value {}", i); });
    run_string("string_alloc_str64",
               [&](int) { return std::format("{}", payloads.str64); });
}

Summary measure_clock_overhead(int samples)
{
    std::vector<double> values;
    values.reserve(samples);
    for (int i = 0; i < samples; ++i)
    {
        const auto a = now();
        const auto b = now();
        values.push_back(elapsed_ns(a, b));
    }
    return summarize(values);
}

} // namespace

int main(int argc, char* argv[])
{
    using namespace step04;
    std::string section = "all";
    int messages = 100000;
    int rounds = 7;
    std::string file_path = "/tmp/ink_log_step04_file.log";
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--section" && i + 1 < argc) { section = argv[++i]; }
        else if (arg == "--messages" && i + 1 < argc) { messages = std::atoi(argv[++i]); }
        else if (arg == "--rounds" && i + 1 < argc) { rounds = std::atoi(argv[++i]); }
        else if (arg == "--file" && i + 1 < argc) { file_path = argv[++i]; }
    }
    if (messages <= 0) { messages = 100000; }
    if (rounds <= 0) { rounds = 7; }

    const Payloads payloads;
    BenchSinkState state;

    std::printf("CONFIG tool=bench_async_perf section=%s messages=%d rounds=%d file=%s "
                "capacity_single=64MB capacity_multi=8MB/ctx policy=Block file_policy=Drop "
                "cxx=%ld compiler=%s\n",
                section.c_str(),
                messages,
                rounds,
                file_path.c_str(),
                static_cast<long>(__cplusplus),
                __VERSION__);

    const bool all = section == "all";
    const bool sync_sec = all || section == "sync";
    const bool raw_sec = all || section == "raw";
    const bool async_sec = all || section == "async";
    const bool backend_sec = all || section == "backend";
    const bool multi_sec = all || section == "multi";
    const bool nearcap_sec = all || section == "nearcap";

    if (raw_sec) { run_raw_format(messages, rounds, payloads); }

    if (sync_sec)
    {
        constexpr SinkKind kNull = SinkKind::Null;
        auto sync_case = [&](const char* name, const char* pattern, auto emit)
        {
            BenchSinkState* st = &state;
            run_sync(name,
                     "null",
                     pattern,
                     messages,
                     rounds,
                     state,
                     [st, &payloads]
                     { return make_sync_logger<kNull>(st, nullptr, MinimalPattern {}); },
                     emit);
        };
        (void)sync_case;

        auto run_null = [&](const char* name, auto emit)
        {
            run_sync(name,
                     "null",
                     "minimal",
                     messages,
                     rounds,
                     state,
                     [&] { return make_sync_logger<SinkKind::Null>(&state, nullptr, MinimalPattern {}); },
                     emit);
        };

        run_null("int",
                 [](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "value {}", i); }
                 });
        run_null("int_double",
                 [](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "value {} {}", i, 1.25); }
                 });
        run_null("short_literal",
                 [](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "short literal message"); }
                 });
        run_null("short_cstr",
                 [&](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "{}", payloads.c_short); }
                 });
        run_null("str64_cstr",
                 [&](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "{}", payloads.c64); }
                 });
        run_null("str64_sv",
                 [&](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "{}", payloads.sv64); }
                 });
        run_null("str64_string",
                 [&](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "{}", payloads.str64); }
                 });
        run_null("str256_cstr",
                 [&](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "{}", payloads.c256); }
                 });

        run_sync("int",
                 "devnull",
                 "minimal",
                 messages,
                 rounds,
                 state,
                 [&] { return make_sync_logger<SinkKind::DevNull>(&state, nullptr, MinimalPattern {}); },
                 [](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "value {}", i); }
                 });
        run_sync("int",
                 "file",
                 "minimal",
                 messages,
                 rounds,
                 state,
                 [&] { return make_sync_logger<SinkKind::File>(&state, file_path.c_str(), MinimalPattern {}); },
                 [](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "value {}", i); }
                 });
        run_sync("int",
                 "null",
                 "default",
                 messages,
                 rounds,
                 state,
                 [&] { return make_sync_logger<SinkKind::Null>(&state, nullptr, DefaultPattern {}); },
                 [](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "value {}", i); }
                 });
        run_sync("int",
                 "null",
                 "full",
                 messages,
                 rounds,
                 state,
                 [&] { return make_sync_logger<SinkKind::Null>(&state, nullptr, FullPattern {}); },
                 [](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "value {}", i); }
                 });
    }

    if (async_sec)
    {
        auto run_async_null = [&](const char* name, int msgs, auto emit)
        {
            run_async_single(name,
                             "null",
                             "minimal",
                             "Block",
                             64,
                             msgs,
                             rounds,
                             state,
                             [&]
                             {
                                 return make_async_logger<SinkKind::Null,
                                                          64 * 1024 * 1024,
                                                          QueueFullPolicy::Block>(
                                     &state, nullptr, MinimalPattern {});
                             },
                             emit);
        };

        run_async_null("int",
                       messages,
                       [](auto& logger, int n)
                       {
                           for (int i = 0; i < n; ++i) { LOG_INFO(logger, "value {}", i); }
                       });
        run_async_null("int_double",
                       messages,
                       [](auto& logger, int n)
                       {
                           for (int i = 0; i < n; ++i)
                           {
                               LOG_INFO(logger, "value {} {}", i, 1.25);
                           }
                       });
        run_async_null("short_literal",
                       messages,
                       [](auto& logger, int n)
                       {
                           for (int i = 0; i < n; ++i)
                           {
                               LOG_INFO(logger, "short literal message");
                           }
                       });
        run_async_null("short_cstr",
                       messages,
                       [&](auto& logger, int n)
                       {
                           for (int i = 0; i < n; ++i)
                           {
                               LOG_INFO(logger, "{}", payloads.c_short);
                           }
                       });
        run_async_null("str64_cstr",
                       messages,
                       [&](auto& logger, int n)
                       {
                           for (int i = 0; i < n; ++i) { LOG_INFO(logger, "{}", payloads.c64); }
                       });
        run_async_null("str64_sv",
                       messages,
                       [&](auto& logger, int n)
                       {
                           for (int i = 0; i < n; ++i) { LOG_INFO(logger, "{}", payloads.sv64); }
                       });
        run_async_null("str64_string",
                       messages,
                       [&](auto& logger, int n)
                       {
                           for (int i = 0; i < n; ++i)
                           {
                               LOG_INFO(logger, "{}", payloads.str64);
                           }
                       });
        run_async_null("str256_cstr",
                       messages,
                       [&](auto& logger, int n)
                       {
                           for (int i = 0; i < n; ++i) { LOG_INFO(logger, "{}", payloads.c256); }
                       });
        run_async_null("int_small_batch",
                       1000,
                       [](auto& logger, int n)
                       {
                           for (int i = 0; i < n; ++i)
                           {
                               LOG_INFO(logger, "value {}", i);
                           }
                       });

        run_async_single("int",
                         "devnull",
                         "minimal",
                         "Block",
                         64,
                         messages,
                         rounds,
                         state,
                         [&]
                         {
                             return make_async_logger<SinkKind::DevNull,
                                                      64 * 1024 * 1024,
                                                      QueueFullPolicy::Block>(
                                 &state, nullptr, MinimalPattern {});
                         },
                         [](auto& logger, int n)
                         {
                             for (int i = 0; i < n; ++i)
                             {
                                 LOG_INFO(logger, "value {}", i);
                             }
                         });
        run_async_single("int",
                         "file",
                         "minimal",
                         "Block",
                         64,
                         messages,
                         rounds,
                         state,
                         [&]
                         {
                             return make_async_logger<SinkKind::File,
                                                      64 * 1024 * 1024,
                                                      QueueFullPolicy::Block>(
                                 &state, file_path.c_str(), MinimalPattern {});
                         },
                         [](auto& logger, int n)
                         {
                             for (int i = 0; i < n; ++i)
                             {
                                 LOG_INFO(logger, "value {}", i);
                             }
                         });
    }

    if (nearcap_sec)
    {
        run_async_single("int_near_capacity_drop",
                         "null",
                         "minimal",
                         "Drop",
                         1,
                         10000,
                         rounds,
                         state,
                         [&]
                         {
                             return make_async_logger<SinkKind::Null,
                                                      1024 * 1024,
                                                      QueueFullPolicy::Drop>(
                                 &state, nullptr, MinimalPattern {});
                         },
                         [](auto& logger, int n)
                         {
                             for (int i = 0; i < n; ++i)
                             {
                                 LOG_INFO(logger, "value {}", i);
                             }
                         });
    }

    if (backend_sec)
    {
        auto run_gate = [&](const char* name,
                            const char* sink,
                            const char* pattern,
                            int cap_mb,
                            auto make_logger,
                            auto emit)
        {
            run_async_gated(name,
                            sink,
                            pattern,
                            cap_mb,
                            messages,
                            rounds,
                            state,
                            std::move(make_logger),
                            emit);
        };

        run_gate("int",
                 "null",
                 "minimal",
                 64,
                 [&]
                 {
                     return make_gate_logger<SinkKind::Null, 64 * 1024 * 1024, QueueFullPolicy::Block>(
                         &state, nullptr, MinimalPattern {});
                 },
                 [](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "value {}", i); }
                 });
        run_gate("str64_cstr",
                 "null",
                 "minimal",
                 64,
                 [&]
                 {
                     return make_gate_logger<SinkKind::Null, 64 * 1024 * 1024, QueueFullPolicy::Block>(
                         &state, nullptr, MinimalPattern {});
                 },
                 [&](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "{}", payloads.c64); }
                 });
        run_gate("int",
                 "devnull",
                 "minimal",
                 64,
                 [&]
                 {
                     return make_gate_logger<SinkKind::DevNull, 64 * 1024 * 1024, QueueFullPolicy::Block>(
                         &state, nullptr, MinimalPattern {});
                 },
                 [](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "value {}", i); }
                 });
        run_gate("int",
                 "file",
                 "minimal",
                 64,
                 [&]
                 {
                     return make_gate_logger<SinkKind::File, 64 * 1024 * 1024, QueueFullPolicy::Block>(
                         &state, file_path.c_str(), MinimalPattern {});
                 },
                 [](auto& logger, int n)
                 {
                     for (int i = 0; i < n; ++i) { LOG_INFO(logger, "value {}", i); }
                 });
    }

    if (multi_sec)
    {
        const int multi_per_thread = std::max(1000, messages / 4);
        for (int threads : {1, 2, 4, 8})
        {
            run_multi_throughput(
                "int",
                threads,
                multi_per_thread,
                rounds,
                state,
                [&]
                {
                    return make_multi_logger<SinkKind::Null>(&state, nullptr, MinimalPattern {});
                },
                [](auto& logger, int, int n)
                {
                    for (int i = 0; i < n; ++i) { LOG_INFO(logger, "value {}", i); }
                });
            run_multi_throughput(
                "str64_cstr",
                threads,
                multi_per_thread,
                rounds,
                state,
                [&]
                {
                    return make_multi_logger<SinkKind::Null>(&state, nullptr, MinimalPattern {});
                },
                [&](auto& logger, int, int n)
                {
                    for (int i = 0; i < n; ++i) { LOG_INFO(logger, "{}", payloads.c64); }
                });
        }

        const Summary clock_overhead = measure_clock_overhead(100000);
        std::printf("CLOCK samples=100000 p50_ns=%.1f p99_ns=%.1f p99_9_ns=%.1f max_ns=%.1f\n",
                    clock_overhead.p50,
                    clock_overhead.p99,
                    clock_overhead.p99_9,
                    clock_overhead.max);
        for (int threads : {1, 2, 4, 8})
        {
            run_multi_latency(
                "int",
                threads,
                20000,
                rounds,
                state,
                clock_overhead,
                [&]
                {
                    return make_multi_logger<SinkKind::Null>(&state, nullptr, MinimalPattern {});
                },
                [](auto& logger, int i) { LOG_INFO(logger, "value {}", i); });
        }
    }

    return 0;
}
