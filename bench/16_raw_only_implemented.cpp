// Step 08B-1：生产 legacy-compatible raw-only Pattern skip 实现基准（old vs new）。
// 同一源码由两个 CMake 目标编译：
//   bench_raw_only_implemented         (INK_LOG_ENABLE_LEGACY_RAW_SKIP=1，新 skip 路径)
//   bench_raw_only_implemented_legacy  (INK_LOG_ENABLE_LEGACY_RAW_SKIP=0，回退旧完整 Pattern)
// 所有场景 MinimalPattern / info / 相同队列容量 / Block / 相同 no-op atomic Sink / 相同 flush；
// raw-only old/new 输出必须逐字节相同（由 test/39 与 sink_bytes_per_msg 验证）。
// 注意：benchmark 以 INK_LOG_ASYNC_TEST_HOOKS 编译仅为 Pattern 调用次数诊断；计时阶段
// hook 指针为 null（format_pattern 内仅有一次 relaxed load；新 skip 路径不执行该 load）。

#include "step04_bench_common.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <new>
#include <string>
#include <string_view>
#include <vector>

struct BenchZeroWidthField
{
    static char* format_to(char* pos, FormatContext&) noexcept { return pos; }
};

namespace ink_log_detail
{
template <>
struct IsBuiltinMsgSafeField<BenchZeroWidthField> : std::true_type
{};
} // namespace ink_log_detail

namespace
{

using namespace step04;

std::atomic<long long> g_allocations {0};
std::atomic<bool> g_record_allocations {false};
std::atomic<std::uint64_t> g_pattern_calls {0};

void count_pattern_call() noexcept
{ g_pattern_calls.fetch_add(1, std::memory_order_relaxed); }

struct DeliveryState
{
    std::atomic<std::uint64_t> delivered {0};
    std::atomic<std::uint64_t> bytes {0};
    std::atomic<std::uint64_t> flushes {0};

    void reset()
    {
        delivered.store(0, std::memory_order_relaxed);
        bytes.store(0, std::memory_order_relaxed);
        flushes.store(0, std::memory_order_relaxed);
    }
};

class BenchRawSink
{
public:
    explicit BenchRawSink(DeliveryState* state = nullptr) : state_(state) {}

    void write_record(const LogRecordView& record, const ErrorHandler&) noexcept
    {
        if (state_ == nullptr) { return; }
        state_->delivered.fetch_add(1, std::memory_order_release);
        state_->bytes.fetch_add(record.message.size(), std::memory_order_relaxed);
    }

    void write(const FormattedMsg&, const ErrorHandler&) noexcept {}
    void flush(const ErrorHandler&) noexcept
    {
        if (state_ != nullptr) { state_->flushes.fetch_add(1, std::memory_order_relaxed); }
    }

private:
    DeliveryState* state_;
};

class BenchRenderedSink
{
public:
    explicit BenchRenderedSink(DeliveryState* state = nullptr) : state_(state) {}

    void write_line(const RenderedLine& line, const ErrorHandler&) noexcept
    {
        if (state_ == nullptr) { return; }
        state_->delivered.fetch_add(1, std::memory_order_release);
        state_->bytes.fetch_add(line.size, std::memory_order_relaxed);
    }

    void write(const FormattedMsg& msg, const ErrorHandler&) noexcept
    { write_line(make_rendered_line(msg), default_error_handler); }

    void flush(const ErrorHandler&) noexcept
    {
        if (state_ != nullptr) { state_->flushes.fetch_add(1, std::memory_order_relaxed); }
    }

private:
    DeliveryState* state_;
};

// 与 MinimalPattern 输出字节相同但分类器强制回退完整 Pattern 的参考 Pattern
// （额外零宽 Field 只增加一次平凡调用，用于同进程内对照旧完整 Pattern 路径）。
using ReferenceMinimalPattern = Pattern<LogLevelField, Literal<": ">, BenchZeroWidthField, Message>;

bool wait_delivered(DeliveryState& state, std::uint64_t expected)
{
    const auto deadline = Clock::now() + std::chrono::seconds(120);
    while (state.delivered.load(std::memory_order_acquire) < expected)
    {
        if (Clock::now() > deadline) { return false; }
        std::this_thread::yield();
    }
    return state.delivered.load(std::memory_order_acquire) == expected;
}

bool wait_all_delivered(std::initializer_list<DeliveryState*> states, std::uint64_t expected)
{
    for (auto* state : states)
    {
        if (!wait_delivered(*state, expected)) { return false; }
    }
    return true;
}

void reset_all(std::initializer_list<DeliveryState*> states)
{
    for (auto* state : states) { state->reset(); }
}

std::uint64_t all_bytes(std::initializer_list<DeliveryState*> states)
{
    std::uint64_t total = 0;
    for (auto* state : states) { total += state->bytes.load(std::memory_order_relaxed); }
    return total;
}

struct SizeSpec
{
    std::size_t bytes = 0;
    int messages = 0;
};

constexpr std::size_t kQueueCapacity = 16 * 1024 * 1024;
constexpr int kRounds = 7;

template <typename Fn>
double measure_allocs_per_msg(int messages, Fn&& fn)
{
    g_allocations.store(0, std::memory_order_relaxed);
    g_record_allocations.store(true, std::memory_order_release);
    fn();
    g_record_allocations.store(false, std::memory_order_release);
    return static_cast<double>(g_allocations.load(std::memory_order_relaxed)) / messages;
}

struct AsyncResult
{
    double cold_front_ns = 0;
    double cold_drain_ns = 0;
    double cold_e2e_ns = 0;
    Summary front;
    Summary drain;
    Summary e2e;
    double allocs_manual = 0;
    double allocs_e2e = 0;
    std::uint64_t sink_bytes = 0;
    bool ok = true;
};

template <typename PatternType,
          typename SinkListT,
          StringLiteral NameManual,
          StringLiteral NameBg,
          typename... SinkTypes>
AsyncResult run_async_current(const SizeSpec& spec,
                              std::initializer_list<DeliveryState*> states,
                              SinkTypes... sinks)
{
    const std::string payload(spec.bytes, 'a');
    const std::string_view payload_view {payload};
    using LoggerManual =
        AsyncLogger<PatternType, SinkListT, NameManual, kQueueCapacity, QueueFullPolicy::Block>;
    using LoggerBg =
        AsyncLogger<PatternType, SinkListT, NameBg, kQueueCapacity, QueueFullPolicy::Block>;

    AsyncResult result;
    LoggerManual manual {typename LoggerManual::ManualPumpTag {}, sinks...};
    auto once_manual = [&]() -> std::pair<double, double>
    {
        reset_all(states);
        const auto t0 = Clock::now();
        for (int i = 0; i < spec.messages; ++i) { LOG_INFO(manual, "{}", payload_view); }
        const auto t1 = Clock::now();
        const auto f0 = Clock::now();
        manual.flush();
        const auto f1 = Clock::now();
        result.ok =
            result.ok && wait_all_delivered(states, static_cast<std::uint64_t>(spec.messages));
        return {elapsed_ns(t0, t1) / spec.messages, elapsed_ns(f0, f1) / spec.messages};
    };
    const auto cold = once_manual();
    result.cold_front_ns = cold.first;
    result.cold_drain_ns = cold.second;
    std::vector<double> fronts;
    std::vector<double> drains;
    fronts.reserve(kRounds);
    drains.reserve(kRounds);
    for (int r = 0; r < kRounds; ++r)
    {
        const auto sample = once_manual();
        fronts.push_back(sample.first);
        drains.push_back(sample.second);
    }
    result.front = summarize(fronts);
    result.drain = summarize(drains);
    result.allocs_manual = measure_allocs_per_msg(spec.messages,
                                                  [&]
                                                  {
                                                      reset_all(states);
                                                      for (int i = 0; i < spec.messages; ++i)
                                                      {
                                                          LOG_INFO(manual, "{}", payload_view);
                                                      }
                                                      manual.flush();
                                                  });
    result.sink_bytes = all_bytes(states);

    LoggerBg bg {sinks...};
    auto once_bg = [&]() -> double
    {
        reset_all(states);
        const auto t0 = Clock::now();
        for (int i = 0; i < spec.messages; ++i) { LOG_INFO(bg, "{}", payload_view); }
        if (!wait_all_delivered(states, static_cast<std::uint64_t>(spec.messages)))
        {
            result.ok = false;
        }
        const auto t1 = Clock::now();
        bg.flush();
        return elapsed_ns(t0, t1) / spec.messages;
    };
    result.cold_e2e_ns = once_bg();
    std::vector<double> e2e;
    e2e.reserve(kRounds);
    for (int r = 0; r < kRounds; ++r) { e2e.push_back(once_bg()); }
    result.e2e = summarize(e2e);
    result.allocs_e2e = measure_allocs_per_msg(
        spec.messages,
        [&]
        {
            reset_all(states);
            for (int i = 0; i < spec.messages; ++i) { LOG_INFO(bg, "{}", payload_view); }
            if (!wait_all_delivered(states, static_cast<std::uint64_t>(spec.messages)))
            {
                result.ok = false;
            }
            bg.flush();
        });
    return result;
}

struct SyncResult
{
    double cold_ns = 0;
    Summary total;
    double allocs = 0;
    std::uint64_t sink_bytes = 0;
    bool ok = true;
};

template <typename PatternType, typename SinkListT, StringLiteral Name, typename... SinkTypes>
SyncResult run_sync_current(const SizeSpec& spec,
                            std::initializer_list<DeliveryState*> states,
                            SinkTypes... sinks)
{
    const std::string payload(spec.bytes, 'a');
    const std::string_view payload_view {payload};
    SyncResult result;
    SyncLogger<PatternType, SinkListT, ThreadSafe::True, Name> logger {sinks...};
    auto once = [&]() -> double
    {
        reset_all(states);
        const auto t0 = Clock::now();
        for (int i = 0; i < spec.messages; ++i) { LOG_INFO(logger, "{}", payload_view); }
        const auto t1 = Clock::now();
        logger.flush();
        result.ok =
            result.ok && wait_all_delivered(states, static_cast<std::uint64_t>(spec.messages));
        return elapsed_ns(t0, t1) / spec.messages;
    };
    result.cold_ns = once();
    std::vector<double> samples;
    samples.reserve(kRounds);
    for (int r = 0; r < kRounds; ++r) { samples.push_back(once()); }
    result.total = summarize(samples);
    result.allocs = measure_allocs_per_msg(spec.messages,
                                           [&]
                                           {
                                               reset_all(states);
                                               for (int i = 0; i < spec.messages; ++i)
                                               {
                                                   LOG_INFO(logger, "{}", payload_view);
                                               }
                                               logger.flush();
                                           });
    result.sink_bytes = all_bytes(states);
    return result;
}

void print_async(const char* kind, const SizeSpec& spec, const AsyncResult& r)
{
    std::printf("ASYNC kind=%s bytes=%zu messages=%d rounds=%d capacity=%zu "
                "cold_front_ns=%.2f cold_drain_ns=%.2f cold_e2e_ns=%.2f "
                "front_p50_ns=%.2f front_p99_ns=%.2f drain_p50_ns=%.2f drain_p99_ns=%.2f "
                "e2e_p50_ns=%.2f e2e_p99_ns=%.2f allocs_manual=%.4f allocs_e2e=%.4f "
                "sink_bytes_per_msg=%.2f delivered_ok=%d\n",
                kind,
                spec.bytes,
                spec.messages,
                kRounds,
                kQueueCapacity,
                r.cold_front_ns,
                r.cold_drain_ns,
                r.cold_e2e_ns,
                r.front.p50,
                r.front.p99,
                r.drain.p50,
                r.drain.p99,
                r.e2e.p50,
                r.e2e.p99,
                r.allocs_manual,
                r.allocs_e2e,
                static_cast<double>(r.sink_bytes) / spec.messages,
                r.ok ? 1 : 0);
}

void print_sync(const char* kind, const SizeSpec& spec, const SyncResult& r)
{
    std::printf("SYNC kind=%s bytes=%zu messages=%d rounds=%d capacity=%zu "
                "cold_ns=%.2f p50_ns=%.2f p99_ns=%.2f allocs_per_msg=%.4f "
                "sink_bytes_per_msg=%.2f delivered_ok=%d\n",
                kind,
                spec.bytes,
                spec.messages,
                kRounds,
                kQueueCapacity,
                r.cold_ns,
                r.total.p50,
                r.total.p99,
                r.allocs,
                static_cast<double>(r.sink_bytes) / spec.messages,
                r.ok ? 1 : 0);
}

} // namespace

template <>
struct SinkRequirementsTrait<BenchRawSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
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
};

template <>
struct SinkRequirementsTrait<BenchRenderedSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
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
};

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
    int run_id = 1;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--run" && i + 1 < argc) { run_id = std::atoi(argv[++i]); }
    }
    const bool skip_enabled = ink_log_detail::kRawSkipOptimizationEnabled;
    std::printf("CONFIG tool=bench_raw_only_implemented run=%d skip_enabled=%d rounds=%d "
                "capacity=%zu level=info pattern=minimal policy=block "
                "hook_compiled=1 cxx=%ld compiler=%s\n",
                run_id,
                skip_enabled ? 1 : 0,
                kRounds,
                kQueueCapacity,
                static_cast<long>(__cplusplus),
                __VERSION__);

    const std::vector<SizeSpec> specs {
        {  128, 10000},
        { 1024,  2000},
        { 8192,   200},
        {65536,    40}
    };
    for (const auto& spec : specs)
    {
        {
            DeliveryState rendered;
            const auto r = run_async_current<MinimalPattern,
                                             SinkList<BenchRenderedSink>,
                                             "08b1_rendered_m",
                                             "08b1_rendered_b">(spec,
                                                                {&rendered},
                                                                BenchRenderedSink {&rendered});
            print_async("RENDERED", spec, r);
        }
        {
            DeliveryState raw;
            const auto r = run_async_current<MinimalPattern,
                                             SinkList<BenchRawSink>,
                                             "08b1_raw_m",
                                             "08b1_raw_b">(spec, {&raw}, BenchRawSink {&raw});
            print_async("RAW_ONLY", spec, r);
        }
        {
            DeliveryState raw;
            const auto r = run_async_current<ReferenceMinimalPattern,
                                             SinkList<BenchRawSink>,
                                             "08b1_refraw_m",
                                             "08b1_refraw_b">(spec, {&raw}, BenchRawSink {&raw});
            print_async("RAW_ONLY_REFERENCE", spec, r);
        }
        {
            DeliveryState raw;
            DeliveryState rendered;
            const auto r = run_async_current<MinimalPattern,
                                             SinkList<BenchRawSink, BenchRenderedSink>,
                                             "08b1_mixed_m",
                                             "08b1_mixed_b">(spec,
                                                             {&raw, &rendered},
                                                             BenchRawSink {&raw},
                                                             BenchRenderedSink {&rendered});
            print_async("RAW_PLUS_RENDERED", spec, r);
        }
        {
            DeliveryState rendered;
            const auto r =
                run_sync_current<MinimalPattern, SinkList<BenchRenderedSink>, "08b1_sync_rendered">(
                    spec,
                    {&rendered},
                    BenchRenderedSink {&rendered});
            print_sync("RENDERED", spec, r);
        }
        {
            DeliveryState raw;
            const auto r =
                run_sync_current<MinimalPattern, SinkList<BenchRawSink>, "08b1_sync_raw">(
                    spec,
                    {&raw},
                    BenchRawSink {&raw});
            print_sync("RAW_ONLY", spec, r);
        }
        {
            DeliveryState raw;
            const auto r = run_sync_current<ReferenceMinimalPattern,
                                            SinkList<BenchRawSink>,
                                            "08b1_sync_refraw">(spec, {&raw}, BenchRawSink {&raw});
            print_sync("RAW_ONLY_REFERENCE", spec, r);
        }
    }

    // Pattern 调用次数（仅诊断 section 安装 hook；timing section 中 hook 为 null）。
    constexpr int N = 100;
    const std::string payload(128, 'p');
    const std::string_view view {payload};
    ink_log_test_hook::on_pattern_format_collect.store(&count_pattern_call,
                                                       std::memory_order_release);

    auto count_async_raw = [&]() -> std::uint64_t
    {
        DeliveryState state;
        g_pattern_calls.store(0, std::memory_order_relaxed);
        auto logger = async_logger<"08b1_count_raw_m">() | ManualPump {} | MinimalPattern {} |
                      BenchRawSink {&state};
        for (int i = 0; i < N; ++i) { LOG_INFO(logger, "{}", view); }
        logger.flush();
        return g_pattern_calls.load(std::memory_order_relaxed);
    };
    auto count_async_rendered = [&]() -> std::uint64_t
    {
        DeliveryState state;
        g_pattern_calls.store(0, std::memory_order_relaxed);
        auto logger = async_logger<"08b1_count_rendered_m">() | ManualPump {} | MinimalPattern {} |
                      BenchRenderedSink {&state};
        for (int i = 0; i < N; ++i) { LOG_INFO(logger, "{}", view); }
        logger.flush();
        return g_pattern_calls.load(std::memory_order_relaxed);
    };
    auto count_async_mixed = [&]() -> std::uint64_t
    {
        DeliveryState state;
        g_pattern_calls.store(0, std::memory_order_relaxed);
        auto logger = async_logger<"08b1_count_mixed_m">() | ManualPump {} | MinimalPattern {} |
                      BenchRawSink {&state} | BenchRenderedSink {&state};
        for (int i = 0; i < N; ++i) { LOG_INFO(logger, "{}", view); }
        logger.flush();
        return g_pattern_calls.load(std::memory_order_relaxed);
    };
    auto count_sync_raw = [&]() -> std::uint64_t
    {
        DeliveryState state;
        g_pattern_calls.store(0, std::memory_order_relaxed);
        auto logger = sync_logger<ThreadSafe::False, "08b1_count_sync_raw">() | MinimalPattern {} |
                      BenchRawSink {&state};
        for (int i = 0; i < N; ++i) { LOG_INFO(logger, "{}", view); }
        logger.flush();
        return g_pattern_calls.load(std::memory_order_relaxed);
    };
    auto count_ref_async = [&]() -> std::uint64_t
    {
        DeliveryState state;
        g_pattern_calls.store(0, std::memory_order_relaxed);
        auto logger = async_logger<"08b1_count_ref_m">() | ManualPump {} |
                      ReferenceMinimalPattern {} | BenchRawSink {&state};
        for (int i = 0; i < N; ++i) { LOG_INFO(logger, "{}", view); }
        logger.flush();
        return g_pattern_calls.load(std::memory_order_relaxed);
    };
    auto count_ref_sync = [&]() -> std::uint64_t
    {
        DeliveryState state;
        g_pattern_calls.store(0, std::memory_order_relaxed);
        auto logger = sync_logger<ThreadSafe::False, "08b1_count_ref_sync">() |
                      ReferenceMinimalPattern {} | BenchRawSink {&state};
        for (int i = 0; i < N; ++i) { LOG_INFO(logger, "{}", view); }
        logger.flush();
        return g_pattern_calls.load(std::memory_order_relaxed);
    };
    const auto raw_async_calls = count_async_raw();
    const auto ref_async_calls = count_ref_async();
    const auto rendered_async_calls = count_async_rendered();
    const auto mixed_async_calls = count_async_mixed();
    const auto raw_sync_calls = count_sync_raw();
    const auto ref_sync_calls = count_ref_sync();
    ink_log_test_hook::on_pattern_format_collect.store(nullptr, std::memory_order_release);
    std::printf("PATTERN_COUNT messages=%d skip_enabled=%d raw_async=%llu "
                "ref_raw_async=%llu rendered_async=%llu mixed_async=%llu "
                "raw_sync=%llu ref_raw_sync=%llu\n",
                N,
                skip_enabled ? 1 : 0,
                static_cast<unsigned long long>(raw_async_calls),
                static_cast<unsigned long long>(ref_async_calls),
                static_cast<unsigned long long>(rendered_async_calls),
                static_cast<unsigned long long>(mixed_async_calls),
                static_cast<unsigned long long>(raw_sync_calls),
                static_cast<unsigned long long>(ref_sync_calls));
    return 0;
}
