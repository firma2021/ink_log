// 后端成本拆解基准（Step 04 审计与修正版）
//
// 目的：在可验证交付的前提下，分离：
//   1. 纯 std::format_to（栈缓冲 + 防优化 checksum）
//   2. 同步日志：格式化 + Pattern + NullSink（全部生产者线程内）
//   3. 异步预装队列：前端入队（后端被闸门暂停）与后端排空（释放闸门到全部交付）
//
// 与旧版不同：异步段不再把生产者并发排空的重叠时间当作后端总成本；
// 所有轮次都确认 Sink 收到 N 条消息；冷启动、稳态和收尾分开报告。

#include "step04_bench_common.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace step04;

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

double raw_format_once(int messages, std::uint64_t& observed_checksum)
{
    char buf[1024];
    std::uint64_t checksum = 0;
    const auto t0 = now();
    for (int i = 0; i < messages; ++i)
    {
        char* end = std::format_to(buf, "value {}", i);
        checksum += static_cast<std::uint64_t>(end - buf);
        checksum += static_cast<unsigned char>(buf[0]);
        asm volatile("" : "+r"(checksum) :: "memory");
    }
    const auto t1 = now();
    asm volatile("" :: "r"(checksum) : "memory");
    observed_checksum = checksum;
    return elapsed_ns(t0, t1) / messages;
}

} // namespace

int main(int argc, char* argv[])
{
    using namespace step04;
    int messages = 100000;
    int rounds = 7;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--messages" && i + 1 < argc) { messages = std::atoi(argv[++i]); }
        else if (arg == "--rounds" && i + 1 < argc) { rounds = std::atoi(argv[++i]); }
    }
    if (messages <= 0) { messages = 100000; }
    if (rounds <= 0) { rounds = 7; }

    std::printf("CONFIG tool=bench_backend_breakdown messages=%d rounds=%d capacity=64MB "
                "policy=Block cxx=%ld compiler=%s\n",
                messages,
                rounds,
                static_cast<long>(__cplusplus),
                __VERSION__);

    // 1) 纯格式化（栈缓冲，checksum + 编译器屏障防删除）
    std::uint64_t sink_checksum = 0;
    const double raw_cold = raw_format_once(messages, sink_checksum);
    std::vector<double> raw_samples;
    raw_samples.reserve(rounds);
    for (int r = 0; r < rounds; ++r)
    {
        raw_samples.push_back(raw_format_once(messages, sink_checksum));
    }
    const auto raw = summarize(raw_samples);
    std::printf("BREAKDOWN line=format_stack_int messages=%d rounds=%d cold_ns=%.2f "
                "median_ns=%.2f p99_ns=%.2f max_ns=%.2f samples=%zu checksum=%llu\n",
                messages,
                rounds,
                raw_cold,
                raw.p50,
                raw.p99,
                raw.max,
                raw.samples,
                static_cast<unsigned long long>(sink_checksum));

    // 2) 同步日志：format + MinimalPattern + NullSink（带实际 write 调用计数）
    BenchSinkState sync_state;
    double sync_cold = 0;
    Summary sync_summary;
    double sync_init_ms = 0;
    double sync_teardown_ms = 0;
    bool sync_delivered_ok = true;
    {
        using SyncLogger = decltype(sync_logger<ThreadSafe::False, "step04_bd">() |
                                    MinimalPattern {} |
                                    BenchSink<SinkKind::Null> {});
        std::optional<SyncLogger> holder;
        const auto i0 = now();
        holder.emplace(sync_logger<ThreadSafe::False, "step04_bd">() | MinimalPattern {} |
                       BenchSink<SinkKind::Null> {&sync_state, nullptr});
        holder->ensure_materialized();
        const auto i1 = now();
        sync_init_ms = elapsed_ns(i0, i1) / 1e6;

        auto once = [&]() -> double
        {
            sync_state.reset_counts();
            const auto t0 = now();
            for (int i = 0; i < messages; ++i) { LOG_INFO((*holder), "value {}", i); }
            const auto t1 = now();
            sync_delivered_ok =
                sync_delivered_ok &&
                sync_state.delivered.load() == static_cast<std::uint64_t>(messages);
            return elapsed_ns(t0, t1) / messages;
        };

        sync_cold = once();
        std::vector<double> samples;
        samples.reserve(rounds);
        for (int r = 0; r < rounds; ++r) { samples.push_back(once()); }
        sync_summary = summarize(samples);

        const auto t0 = now();
        holder.reset();
        const auto t1 = now();
        sync_teardown_ms = elapsed_ns(t0, t1) / 1e6;
    }
    std::printf("BREAKDOWN line=sync_minimal_null_int messages=%d rounds=%d init_ms=%.3f "
                "cold_ns=%.2f median_ns=%.2f p99_ns=%.2f max_ns=%.2f samples=%zu "
                "teardown_ms=%.3f delivered_ok=%d\n",
                messages,
                rounds,
                sync_init_ms,
                sync_cold,
                sync_summary.p50,
                sync_summary.p99,
                sync_summary.max,
                sync_summary.samples,
                sync_teardown_ms,
                sync_delivered_ok ? 1 : 0);

    // 3) 异步预装队列：后端在第一次 Sink write 被闸门暂停。
    //    前端只计时入队；释放闸门后计时后端排空到 Sink 收到全部 N 条。
    BenchSinkState async_state;
    double preload_cold_front = 0;
    double preload_cold_drain = 0;
    Summary front_summary;
    Summary drain_summary;
    double async_init_ms = 0;
    double async_teardown_ms = 0;
    bool async_delivered_ok = true;
    std::uint64_t async_flushes = 0;
    {
        using AsyncLogger = decltype(async_logger<"step04_bd_async",
                                                  64 * 1024 * 1024,
                                                  QueueFullPolicy::Block>() |
                                    MinimalPattern {} |
                                    GateBenchSink<SinkKind::Null> {});
        std::optional<AsyncLogger> holder;
        const auto i0 = now();
        holder.emplace(async_logger<"step04_bd_async", 64 * 1024 * 1024, QueueFullPolicy::Block>() |
                       MinimalPattern {} | GateBenchSink<SinkKind::Null> {&async_state, nullptr});
        holder->ensure_materialized();
        const auto i1 = now();
        async_init_ms = elapsed_ns(i0, i1) / 1e6;

        struct Round
        {
            double front_ns;
            double drain_ns;
            bool ok;
        };

        auto one_round = [&]() -> Round
        {
            async_state.prepare_gate();
            async_state.reset_counts();
            const auto t0 = now();
            for (int i = 0; i < messages; ++i) { LOG_INFO((*holder), "value {}", i); }
            const auto t1 = now();
            const bool blocked = async_state.delivered.load(std::memory_order_acquire) == 0;
            async_state.release_gate();
            const auto t2 = now();
            const bool drained =
                wait_delivered(async_state, static_cast<std::uint64_t>(messages));
            const auto t3 = now();
            holder->flush();
            const bool ok = blocked && drained &&
                            async_state.delivered.load() ==
                                static_cast<std::uint64_t>(messages);
            return {elapsed_ns(t0, t1) / messages,
                    elapsed_ns(t2, t3) / messages,
                    ok};
        };

        const auto cold = one_round();
        preload_cold_front = cold.front_ns;
        preload_cold_drain = cold.drain_ns;
        async_delivered_ok = async_delivered_ok && cold.ok;
        std::vector<double> fronts;
        std::vector<double> drains;
        fronts.reserve(rounds);
        drains.reserve(rounds);
        for (int r = 0; r < rounds; ++r)
        {
            const auto sample = one_round();
            async_delivered_ok = async_delivered_ok && sample.ok;
            fronts.push_back(sample.front_ns);
            drains.push_back(sample.drain_ns);
        }
        front_summary = summarize(fronts);
        drain_summary = summarize(drains);
        async_flushes = async_state.flushes.load();

        const auto t0 = now();
        holder.reset();
        const auto t1 = now();
        async_teardown_ms = elapsed_ns(t0, t1) / 1e6;
    }
    std::printf("BREAKDOWN line=async_preloaded_int messages=%d rounds=%d init_ms=%.3f "
                "cold_front_ns=%.2f cold_drain_ns=%.2f "
                "front_median_ns=%.2f front_p99_ns=%.2f front_max_ns=%.2f "
                "drain_median_ns=%.2f drain_p99_ns=%.2f drain_max_ns=%.2f "
                "teardown_ms=%.3f flushes=%llu delivered_ok=%d\n",
                messages,
                rounds,
                async_init_ms,
                preload_cold_front,
                preload_cold_drain,
                front_summary.p50,
                front_summary.p99,
                front_summary.max,
                drain_summary.p50,
                drain_summary.p99,
                drain_summary.max,
                async_teardown_ms,
                static_cast<unsigned long long>(async_flushes),
                async_delivered_ok ? 1 : 0);

    std::printf("DERIVED format_ns=%.2f sync_ns=%.2f async_front_preload_ns=%.2f "
                "async_drain_preload_ns=%.2f sync_minus_format_ns=%.2f "
                "serial_queue_overhead_ns=%.2f\n",
                raw.p50,
                sync_summary.p50,
                front_summary.p50,
                drain_summary.p50,
                sync_summary.p50 - raw.p50,
                (front_summary.p50 + drain_summary.p50) - sync_summary.p50);
    return 0;
}
