// Step 11 0.2-2 D1 TLS MRU 快速槽基准：
// 同源在 INK_LOG_ENABLE_TLS_MRU_FASTPATH=1/0 两个目标下构建运行。
// 覆盖 N=1/4/16/64/256 个顺序短 Runtime、同一长命线程切换 Core、front p50/p99、
// drain、TLS 保留净字节、线程退出净释放、稳态 alloc/msg、交付字节不变。

#include "step04_bench_common.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{

using namespace step04;

struct Tracker
{
    static inline std::atomic<long long> live_bytes {0};
    static inline std::atomic<long long> alloc_calls {0};
    static inline std::atomic<long long> free_calls {0};
};

thread_local bool g_track_alloc = false;

struct alignas(std::max_align_t) AllocHeader
{
    std::size_t size;
};
static_assert(sizeof(AllocHeader) % alignof(std::max_align_t) == 0);

void* tracked_new(std::size_t size)
{
    if (g_track_alloc)
    {
        Tracker::alloc_calls.fetch_add(1, std::memory_order_relaxed);
    }
    void* raw = std::malloc(size + sizeof(AllocHeader));
    if (!raw) { throw std::bad_alloc {}; }
    auto* header = static_cast<AllocHeader*>(raw);
    header->size = size;
    Tracker::live_bytes.fetch_add(static_cast<long long>(size), std::memory_order_relaxed);
    return static_cast<char*>(raw) + sizeof(AllocHeader);
}

void tracked_delete(void* ptr) noexcept
{
    if (!ptr) { return; }
    auto* raw = static_cast<char*>(ptr) - sizeof(AllocHeader);
    auto* header = reinterpret_cast<AllocHeader*>(raw);
    if (g_track_alloc)
    {
        Tracker::free_calls.fetch_add(1, std::memory_order_relaxed);
    }
    Tracker::live_bytes.fetch_sub(static_cast<long long>(header->size),
                                  std::memory_order_relaxed);
    std::free(raw);
}

struct SinkState
{
    std::atomic<std::uint64_t> writes {0};
    std::atomic<std::uint64_t> bytes {0};
};

class NullRenderedSink final : public ink_log::RuntimeSink
{
public:
    explicit NullRenderedSink(std::shared_ptr<SinkState> state) : state_(std::move(state)) {}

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
    void write_line(const RenderedLine& line, const ErrorHandler&) override
    {
        state_->writes.fetch_add(1, std::memory_order_relaxed);
        state_->bytes.fetch_add(line.size, std::memory_order_relaxed);
    }
    void flush(const ErrorHandler&) override {}
    void sync(const ErrorHandler& handler) override { flush(handler); }

private:
    std::shared_ptr<SinkState> state_;
};

struct CaseResult
{
    int runtimes = 0;
    long long retained_cycles = 0;
    long long retained_with_final = 0;
    long long retained_after_exit = 0;
    double construct_ns = 0;
    double front_cold_ns = 0;
    double front_p50 = 0;
    double front_p99 = 0;
    double drain_p50 = 0;
    double sync_us = 0;
    double allocs_per_msg = 0;
    std::uint64_t delivered = 0;
    std::uint64_t bytes_delivered = 0;
    bool ok = false;
};

} // namespace

void* operator new(std::size_t size) { return tracked_new(size); }
void* operator new[](std::size_t size) { return tracked_new(size); }
void operator delete(void* ptr) noexcept { tracked_delete(ptr); }
void operator delete[](void* ptr) noexcept { tracked_delete(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { tracked_delete(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { tracked_delete(ptr); }

int main(int argc, char** argv)
{
    std::string run = "1";
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--run" && i + 1 < argc) { run = argv[++i]; }
    }
    std::printf("CONFIG tool=bench_step11_d1_tls_mru run=%s tls_mru=%d compiler=%s\n",
                run.c_str(),
                INK_LOG_ENABLE_TLS_MRU_FASTPATH,
                __VERSION__);

    const int core_counts[] = {1, 4, 16, 64, 256};
    constexpr int kMessages = 20000;
    constexpr int kRounds = 9;
    const std::string payload(8, 'a');
    const std::string_view payload_view {payload};
    const long long overall_baseline = Tracker::live_bytes.load(std::memory_order_acquire);

    for (const int runtime_count : core_counts)
    {
        CaseResult result;
        result.runtimes = runtime_count;
        const long long before_thread = Tracker::live_bytes.load(std::memory_order_acquire);
        std::thread worker(
            [&]
            {
                ink_log::AsyncOptions opts;
                opts.queue_capacity = 4 * 1024 * 1024;
                opts.overflow = ink_log::Overflow::block;
                opts.pattern = ink_log::PatternPreset::minimal_pattern;
                opts.manual_pump = true;
                bool ok = true;
                for (int i = 0; i < runtime_count; ++i)
                {
                    auto state = std::make_shared<SinkState>();
                    ink_log::Runtime runtime(
                        opts,
                        {ink_log::runtime_sink(std::make_shared<NullRenderedSink>(state))});
                    auto log = runtime.async_logger("short");
                    LOG_INFO(log, "{}", payload_view);
                    while (log.poll()) {}
                    log.flush();
                    ok = ok && state->writes.load(std::memory_order_relaxed) == 1 &&
                         state->bytes.load(std::memory_order_relaxed) == 15;
                    runtime.stop();
                }
                result.retained_cycles = Tracker::live_bytes.load(std::memory_order_acquire) -
                                         before_thread;

                auto state = std::make_shared<SinkState>();
                const auto c0 = Clock::now();
                ink_log::Runtime runtime(
                    opts,
                    {ink_log::runtime_sink(std::make_shared<NullRenderedSink>(state))});
                auto log = runtime.async_logger("final");
                const auto c1 = Clock::now();
                result.construct_ns = elapsed_ns(c0, c1);
                result.retained_with_final =
                    Tracker::live_bytes.load(std::memory_order_acquire) - before_thread;

                std::vector<double> fronts;
                std::vector<double> drains;
                fronts.reserve(kRounds);
                drains.reserve(kRounds);
                for (int round = 0; round < kRounds + 1; ++round)
                {
                    state->writes.store(0, std::memory_order_relaxed);
                    state->bytes.store(0, std::memory_order_relaxed);
                    const auto t0 = Clock::now();
                    for (int i = 0; i < kMessages; ++i)
                    {
                        LOG_INFO(log, "{}", payload_view);
                    }
                    const auto t1 = Clock::now();
                    while (log.poll()) {}
                    const auto t2 = Clock::now();
                    log.flush();
                    const auto delivered = state->writes.load(std::memory_order_relaxed);
                    const auto bytes = state->bytes.load(std::memory_order_relaxed);
                    if (delivered != kMessages || bytes != 15ull * kMessages) { ok = false; }
                    if (round == 0)
                    {
                        result.front_cold_ns = elapsed_ns(t0, t1) / kMessages;
                    }
                    else
                    {
                        fronts.push_back(elapsed_ns(t0, t1) / kMessages);
                        drains.push_back(elapsed_ns(t1, t2) / kMessages);
                    }
                    result.delivered = delivered;
                    result.bytes_delivered = bytes;
                }
                const auto fs = summarize(fronts);
                const auto ds = summarize(drains);
                result.front_p50 = fs.p50;
                result.front_p99 = fs.p99;
                result.drain_p50 = ds.p50;

                // 稳态 alloc/msg：再多执行一个完整批次并计数全部线程分配。
                Tracker::alloc_calls.store(0, std::memory_order_relaxed);
                g_track_alloc = true;
                for (int i = 0; i < kMessages; ++i) { LOG_INFO(log, "{}", payload_view); }
                while (log.poll()) {}
                log.flush();
                g_track_alloc = false;
                result.allocs_per_msg =
                    static_cast<double>(Tracker::alloc_calls.load(std::memory_order_relaxed)) /
                    kMessages;
                if (result.allocs_per_msg != 0.0) { ok = false; }

                const auto s0 = Clock::now();
                log.sync();
                const auto s1 = Clock::now();
                result.sync_us = elapsed_ns(s0, s1) / 1e3;
                log.stop();
                runtime.stop();
                result.retained_with_final =
                    std::max(result.retained_with_final,
                             Tracker::live_bytes.load(std::memory_order_acquire) -
                                 before_thread);
                result.ok = ok;
            });
        worker.join();
        result.retained_after_exit =
            Tracker::live_bytes.load(std::memory_order_acquire) - before_thread;
        result.ok = result.ok && result.retained_after_exit == 0;
        std::printf("D1 runtimes=%d run=%s retained_cycles_bytes=%lld "
                    "retained_with_final_bytes=%lld retained_after_thread_exit_bytes=%lld "
                    "tls_fast_slot_static_bytes=%d construct_ns=%.2f front_cold_ns=%.2f "
                    "front_p50_ns=%.2f front_p99_ns=%.2f drain_p50_ns=%.2f sync_us=%.2f "
                    "allocs_per_msg=%.4f delivered=%llu bytes_delivered=%llu delivered_ok=%d\n",
                    runtime_count,
                    run.c_str(),
                    result.retained_cycles,
                    result.retained_with_final,
                    result.retained_after_exit,
                    INK_LOG_ENABLE_TLS_MRU_FASTPATH ? 16 : 0,
                    result.construct_ns,
                    result.front_cold_ns,
                    result.front_p50,
                    result.front_p99,
                    result.drain_p50,
                    result.sync_us,
                    result.allocs_per_msg,
                    static_cast<unsigned long long>(result.delivered),
                    static_cast<unsigned long long>(result.bytes_delivered),
                    result.ok ? 1 : 0);
    }
    const long long overall_after = Tracker::live_bytes.load(std::memory_order_acquire);
    std::printf("D1_FINAL run=%s baseline_live=%lld final_live=%lld net_delta=%lld\n",
                run.c_str(),
                overall_baseline,
                overall_after,
                overall_after - overall_baseline);
    return 0;
}
