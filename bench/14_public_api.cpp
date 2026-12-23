// Step 07A：旧模板 API 与公开 Runtime/Logger API 的同步/异步基准。
// 输出冷启动/稳态 P50/P99 每消息成本、稳态分配计数与交付校验。

#include "step04_bench_common.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <optional>
#include <string>
#include <vector>

namespace
{

using namespace step04;

std::atomic<long long> g_allocations {0};
std::atomic<bool> g_record_allocations {false};

struct RuntimeProbe
{ std::atomic<std::uint64_t> delivered {0}; };

class BenchRuntimeSink final : public ink_log::RuntimeSink
{
public:
    explicit BenchRuntimeSink(RuntimeProbe* probe) : probe_(probe) {}

    [[nodiscard]] SinkRequirements requirements() const noexcept override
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
    void write_line(const RenderedLine&, const ErrorHandler&) override
    { probe_->delivered.fetch_add(1, std::memory_order_release); }
    void flush(const ErrorHandler&) override {}
    void sync(const ErrorHandler&) override {}

private:
    RuntimeProbe* probe_;
};

bool wait_delivered(std::atomic<std::uint64_t>& delivered, std::uint64_t expected)
{
    const auto deadline = Clock::now() + std::chrono::seconds(90);
    while (delivered.load(std::memory_order_acquire) < expected)
    {
        if (Clock::now() > deadline) { return false; }
        std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
    return delivered.load(std::memory_order_acquire) == expected;
}

void print_line(const char* kind,
                const char* api,
                const Summary& summary,
                double cold_ns,
                double allocs_per_msg,
                std::uint64_t delivered,
                std::uint64_t expected)
{
    std::printf("%s api=%s p50_ns=%.2f p99_ns=%.2f cold_ns=%.2f allocs_per_msg=%.4f "
                "delivered=%llu expected=%llu delivered_ok=%d\n",
                kind,
                api,
                summary.p50,
                summary.p99,
                cold_ns,
                allocs_per_msg,
                static_cast<unsigned long long>(delivered),
                static_cast<unsigned long long>(expected),
                delivered == expected ? 1 : 0);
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
void operator delete(void* p) noexcept
{ std::free(p); }
void operator delete[](void* p) noexcept
{ std::free(p); }
void operator delete(void* p, std::size_t) noexcept
{ std::free(p); }
void operator delete[](void* p, std::size_t) noexcept
{ std::free(p); }

int main(int argc, char** argv)
{
    using namespace step04;
    int messages = 20000;
    int rounds = 7;
    int run_id = 1;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--messages" && i + 1 < argc) { messages = std::atoi(argv[++i]); }
        else if (arg == "--rounds" && i + 1 < argc) { rounds = std::atoi(argv[++i]); }
        else if (arg == "--run" && i + 1 < argc) { run_id = std::atoi(argv[++i]); }
    }
    std::printf("CONFIG tool=bench_public_api messages=%d rounds=%d run=%d cxx=%ld compiler=%s\n",
                messages,
                rounds,
                run_id,
                static_cast<long>(__cplusplus),
                __VERSION__);

    auto measure_rounds = [&](auto&& once, double& cold_ns) -> Summary
    {
        std::vector<double> samples;
        samples.reserve(static_cast<std::size_t>(rounds));
        cold_ns = once();
        for (int r = 0; r < rounds; ++r) { samples.push_back(once()); }
        return summarize(samples);
    };

    auto measure_allocs = [&](auto&& loop) -> double
    {
        g_allocations.store(0, std::memory_order_relaxed);
        g_record_allocations.store(true, std::memory_order_release);
        loop();
        g_record_allocations.store(false, std::memory_order_release);
        return static_cast<double>(g_allocations.load()) / messages;
    };

    // 1) 同步：旧 sync_logger vs 新 ink_log::sync（MinimalPattern + 旧 NullSink）
    {
        BenchSinkState old_state;
        auto old_logger = sync_logger<ThreadSafe::False, "old_sync">() | MinimalPattern {} |
                          BenchSink<SinkKind::Null> {&old_state, nullptr};
        double old_cold = 0;
        auto old_sum = measure_rounds(
            [&]() -> double
            {
                old_state.reset_counts();
                const auto t0 = now();
                for (int i = 0; i < messages; ++i) { LOG_INFO(old_logger, "value {}", i); }
                const auto t1 = now();
                old_logger.flush();
                return elapsed_ns(t0, t1) / messages;
            },
            old_cold);
        const double old_allocs = measure_allocs(
            [&]()
            {
                old_state.reset_counts();
                for (int i = 0; i < messages; ++i) { LOG_INFO(old_logger, "value {}", i); }
                old_logger.flush();
            });

        BenchSinkState new_state;
        auto new_logger =
            ink_log::sync("new_sync",
                          {ink_log::sink(BenchSink<SinkKind::Null> {&new_state, nullptr})},
                          {.pattern = ink_log::PatternPreset::minimal_pattern});
        double new_cold = 0;
        auto new_sum = measure_rounds(
            [&]() -> double
            {
                new_state.reset_counts();
                const auto t0 = now();
                for (int i = 0; i < messages; ++i) { LOG_INFO(new_logger, "value {}", i); }
                const auto t1 = now();
                new_logger.flush();
                return elapsed_ns(t0, t1) / messages;
            },
            new_cold);
        const double new_allocs = measure_allocs(
            [&]()
            {
                new_state.reset_counts();
                for (int i = 0; i < messages; ++i) { LOG_INFO(new_logger, "value {}", i); }
                new_logger.flush();
            });

        print_line("SYNC",
                   "old",
                   old_sum,
                   old_cold,
                   old_allocs,
                   old_state.delivered.load(std::memory_order_acquire),
                   static_cast<std::uint64_t>(messages));
        print_line("SYNC",
                   "new",
                   new_sum,
                   new_cold,
                   new_allocs,
                   new_state.delivered.load(std::memory_order_acquire),
                   static_cast<std::uint64_t>(messages));
    }

    // 2) 异步前端（ManualPump）：旧 async_logger vs 新 ink_log::async
    {
        BenchSinkState old_state;
        auto old_logger = async_logger<"old_manual", 64 * 1024 * 1024, QueueFullPolicy::Block>() |
                          ManualPump {} | MinimalPattern {} |
                          BenchSink<SinkKind::Null> {&old_state, nullptr};
        double old_cold = 0;
        auto old_sum = measure_rounds(
            [&]() -> double
            {
                old_state.reset_counts();
                const auto t0 = now();
                for (int i = 0; i < messages; ++i) { LOG_INFO(old_logger, "value {}", i); }
                const auto t1 = now();
                old_logger.flush();
                return elapsed_ns(t0, t1) / messages;
            },
            old_cold);
        const double old_allocs = measure_allocs(
            [&]()
            {
                old_state.reset_counts();
                for (int i = 0; i < messages; ++i) { LOG_INFO(old_logger, "value {}", i); }
                old_logger.flush();
            });

        BenchSinkState new_state;
        auto new_logger =
            ink_log::async("new_manual",
                           {ink_log::sink(BenchSink<SinkKind::Null> {&new_state, nullptr})},
                           {.queue_capacity = 64 * 1024 * 1024,
                            .overflow = ink_log::Overflow::block,
                            .pattern = ink_log::PatternPreset::minimal_pattern,
                            .manual_pump = true});
        double new_cold = 0;
        auto new_sum = measure_rounds(
            [&]() -> double
            {
                new_state.reset_counts();
                const auto t0 = now();
                for (int i = 0; i < messages; ++i) { LOG_INFO(new_logger, "value {}", i); }
                const auto t1 = now();
                new_logger.flush();
                return elapsed_ns(t0, t1) / messages;
            },
            new_cold);
        const double new_allocs = measure_allocs(
            [&]()
            {
                new_state.reset_counts();
                for (int i = 0; i < messages; ++i) { LOG_INFO(new_logger, "value {}", i); }
                new_logger.flush();
            });

        print_line("ASYNC_FRONT",
                   "old",
                   old_sum,
                   old_cold,
                   old_allocs,
                   old_state.delivered.load(std::memory_order_acquire),
                   static_cast<std::uint64_t>(messages));
        print_line("ASYNC_FRONT",
                   "new",
                   new_sum,
                   new_cold,
                   new_allocs,
                   new_state.delivered.load(std::memory_order_acquire),
                   static_cast<std::uint64_t>(messages));
    }

    // 3) 异步端到端（后台线程）：旧 async_logger vs 新 ink_log::Runtime::async_logger
    {
        BenchSinkState old_state;
        auto old_factory = [&]()
        {
            return async_logger<"old_e2e", 64 * 1024, QueueFullPolicy::Block>() |
                   MinimalPattern {} | BenchSink<SinkKind::Null> {&old_state, nullptr};
        };
        std::optional<decltype(old_factory())> old_holder;
        old_holder.emplace(old_factory());
        LOG_INFO((*old_holder), "warm {}", 0);
        if (!wait_delivered(old_state.delivered, 1)) { std::abort(); }
        old_state.reset_counts();
        double old_cold = 0;
        auto old_sum = measure_rounds(
            [&]() -> double
            {
                old_state.reset_counts();
                const auto t0 = now();
                for (int i = 0; i < messages; ++i) { LOG_INFO((*old_holder), "value {}", i); }
                const bool ok =
                    wait_delivered(old_state.delivered, static_cast<std::uint64_t>(messages));
                if (!ok) { std::abort(); }
                const auto t1 = now();
                old_holder->flush();
                return elapsed_ns(t0, t1) / messages;
            },
            old_cold);
        const double old_allocs = measure_allocs(
            [&]()
            {
                old_state.reset_counts();
                for (int i = 0; i < messages; ++i) { LOG_INFO((*old_holder), "value {}", i); }
                if (!wait_delivered(old_state.delivered, static_cast<std::uint64_t>(messages)))
                {
                    std::abort();
                }
                old_holder->flush();
            });

        BenchSinkState new_state;
        ink_log::Runtime runtime(
            ink_log::AsyncOptions {.queue_capacity = 64 * 1024,
                                   .overflow = ink_log::Overflow::block,
                                   .pattern = ink_log::PatternPreset::minimal_pattern},
            {ink_log::sink(BenchSink<SinkKind::Null> {&new_state, nullptr})});
        auto new_logger = runtime.async_logger("new_e2e");
        LOG_INFO(new_logger, "warm {}", 0);
        if (!wait_delivered(new_state.delivered, 1)) { std::abort(); }
        new_state.reset_counts();
        double new_cold = 0;
        auto new_sum = measure_rounds(
            [&]() -> double
            {
                new_state.reset_counts();
                const auto t0 = now();
                for (int i = 0; i < messages; ++i) { LOG_INFO(new_logger, "value {}", i); }
                const bool ok =
                    wait_delivered(new_state.delivered, static_cast<std::uint64_t>(messages));
                if (!ok) { std::abort(); }
                const auto t1 = now();
                new_logger.flush();
                return elapsed_ns(t0, t1) / messages;
            },
            new_cold);
        const double new_allocs = measure_allocs(
            [&]()
            {
                new_state.reset_counts();
                for (int i = 0; i < messages; ++i) { LOG_INFO(new_logger, "value {}", i); }
                if (!wait_delivered(new_state.delivered, static_cast<std::uint64_t>(messages)))
                {
                    std::abort();
                }
                new_logger.flush();
            });

        print_line("ASYNC_E2E",
                   "old",
                   old_sum,
                   old_cold,
                   old_allocs,
                   old_state.delivered.load(std::memory_order_acquire),
                   static_cast<std::uint64_t>(messages));
        print_line("ASYNC_E2E",
                   "new",
                   new_sum,
                   new_cold,
                   new_allocs,
                   new_state.delivered.load(std::memory_order_acquire),
                   static_cast<std::uint64_t>(messages));
    }

    // 4) 单 Runtime 多 Sink（2 个自定义 RuntimeSink，后台端到端）：两条输出均收到全部消息。
    {
        RuntimeProbe p1;
        RuntimeProbe p2;
        ink_log::Runtime runtime(
            ink_log::AsyncOptions {.queue_capacity = 64 * 1024,
                                   .overflow = ink_log::Overflow::block,
                                   .pattern = ink_log::PatternPreset::minimal_pattern},
            {ink_log::runtime_sink(std::make_shared<BenchRuntimeSink>(&p1)),
             ink_log::runtime_sink(std::make_shared<BenchRuntimeSink>(&p2))});
        auto log = runtime.async_logger("multi_sink");
        LOG_INFO(log, "warm {}", 0);
        if (!wait_delivered(p1.delivered, 1) || !wait_delivered(p2.delivered, 1)) { std::abort(); }
        p1.delivered.store(0, std::memory_order_relaxed);
        p2.delivered.store(0, std::memory_order_relaxed);
        double cold = 0;
        auto sum = measure_rounds(
            [&]() -> double
            {
                p1.delivered.store(0, std::memory_order_release);
                p2.delivered.store(0, std::memory_order_release);
                const auto t0 = now();
                for (int i = 0; i < messages; ++i) { LOG_INFO(log, "value {}", i); }
                if (!wait_delivered(p1.delivered, static_cast<std::uint64_t>(messages)) ||
                    !wait_delivered(p2.delivered, static_cast<std::uint64_t>(messages)))
                {
                    std::abort();
                }
                const auto t1 = now();
                log.flush();
                return elapsed_ns(t0, t1) / messages;
            },
            cold);
        const double allocs = measure_allocs(
            [&]()
            {
                p1.delivered.store(0, std::memory_order_release);
                p2.delivered.store(0, std::memory_order_release);
                for (int i = 0; i < messages; ++i) { LOG_INFO(log, "value {}", i); }
                if (!wait_delivered(p1.delivered, static_cast<std::uint64_t>(messages)) ||
                    !wait_delivered(p2.delivered, static_cast<std::uint64_t>(messages)))
                {
                    std::abort();
                }
                log.flush();
            });
        print_line("MULTI_SINK",
                   "new",
                   sum,
                   cold,
                   allocs,
                   p1.delivered.load(std::memory_order_acquire),
                   static_cast<std::uint64_t>(messages));
    }

    // 5) 单 Runtime 多 Logger（4 个 Logger 句柄共享同一 Backend/Sink，轮转提交）。
    {
        RuntimeProbe probe;
        ink_log::Runtime runtime(
            ink_log::AsyncOptions {.queue_capacity = 64 * 1024,
                                   .overflow = ink_log::Overflow::block,
                                   .pattern = ink_log::PatternPreset::minimal_pattern},
            {ink_log::runtime_sink(std::make_shared<BenchRuntimeSink>(&probe))});
        ink_log::Logger logs[4] {runtime.async_logger("l0"),
                                 runtime.async_logger("l1"),
                                 runtime.async_logger("l2"),
                                 runtime.async_logger("l3")};
        LOG_INFO(logs[0], "warm {}", 0);
        if (!wait_delivered(probe.delivered, 1)) { std::abort(); }
        probe.delivered.store(0, std::memory_order_relaxed);
        double cold = 0;
        auto sum = measure_rounds(
            [&]() -> double
            {
                probe.delivered.store(0, std::memory_order_release);
                const auto t0 = now();
                for (int i = 0; i < messages; ++i) { LOG_INFO(logs[i & 3], "value {}", i); }
                if (!wait_delivered(probe.delivered, static_cast<std::uint64_t>(messages)))
                {
                    std::abort();
                }
                const auto t1 = now();
                runtime.flush();
                return elapsed_ns(t0, t1) / messages;
            },
            cold);
        const double allocs = measure_allocs(
            [&]()
            {
                probe.delivered.store(0, std::memory_order_release);
                for (int i = 0; i < messages; ++i) { LOG_INFO(logs[i & 3], "value {}", i); }
                if (!wait_delivered(probe.delivered, static_cast<std::uint64_t>(messages)))
                {
                    std::abort();
                }
                runtime.flush();
            });
        print_line("MULTI_LOGGER",
                   "new",
                   sum,
                   cold,
                   allocs,
                   probe.delivered.load(std::memory_order_acquire),
                   static_cast<std::uint64_t>(messages));
    }
    return 0;
}
