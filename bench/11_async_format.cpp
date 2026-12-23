// Step 05B: 异步后端格式化路径 A/B/C/D/E 对比基准
//
// 变体由编译期宏 INK_LOG_ASYNC_FORMAT_MODE 选择（每个宏值一个可执行目标）：
//   0 = A 当前实现：thread_local std::string + std::vformat_to(back_inserter)
//   1 = B 可复用动态缓冲：thread_local std::string，先 reserve(4096)，仍走 back_inserter
//   2 = C 有界连续输出迭代器：栈上 1024B 缓冲，超出只计数不写入（单次格式化）
//   3 = D 单次格式化增长缓冲：thread_local 1024B 起步，2 倍增长，上限 1 MiB
//   4 = E 直接写入最终 FormattedMsg 缓冲（仅兼容内置 Pattern，其余回退 C）
//
// 输出：
//   RESULT mode=... kind=gated|e2e ... 包含 front/drain/e2e/flush 统计、样本数、
//   交付数、分配计数、初始化/收尾时间。
//   BEHAVIOR ... 输出字节校验/快照/异常/formatter 调用次数/截断边界。
//   COLDALLOC ... 首次消息与目标消息的分配计数。
//
// 完整异步路径使用真实 LoggerPipe/AsyncLogger/SpscRingBuffer；producer 与 backend
// 通过 GateSink 暂停/释放，用 CheckpointSink 每 chunk 条记录一次时间戳得到样本。

#include "step04_bench_common.hpp"

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <new>
#include <optional>
#ifdef __linux__
#include <sched.h>
#endif
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <time.h>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{

using namespace step04;
using Clock = std::chrono::steady_clock;

std::atomic<long long> g_allocations {0};
std::atomic<bool> g_count_allocations {false};
std::atomic<std::uint64_t> g_warm_sink {0};

constexpr std::size_t kChunk = 50;

} // namespace

void* operator new(std::size_t size)
{
    if (g_count_allocations.load(std::memory_order_relaxed))
    {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* p = std::malloc(size)) { return p; }
    throw std::bad_alloc {};
}
void* operator new[](std::size_t size)
{
    if (g_count_allocations.load(std::memory_order_relaxed))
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

namespace
{

constexpr int kMode = INK_LOG_ASYNC_FORMAT_MODE;
int g_pin_main = -1;
int g_pin_backend = -1;
#ifdef __linux__
cpu_set_t g_initial_cpuset;
bool g_have_initial_cpuset = false;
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

void warmup_cpu(int cpu, int ms)
{
    auto body = [cpu, ms]
    {
        if (cpu >= 0) { (void)pin_current_cpu(cpu); }
        const auto end = Clock::now() + std::chrono::milliseconds(ms);
        std::uint64_t x = 0x9e3779b97f4a7c15ull;
        while (Clock::now() < end)
        {
            for (int i = 0; i < 1024; ++i) { x = x * 6364136223846793005ull + 1; }
        }
        g_warm_sink.store(x, std::memory_order_relaxed);
    };
    if (cpu >= 0)
    {
        std::thread t(body);
        t.join();
    }
    else
    {
        body();
    }
}

bool pin_current_except(int cpu) noexcept
{
#ifdef __linux__
    if (!g_have_initial_cpuset) { return false; }
    // 多生产者：限制在前 10 个物理核（CPU 0-9）中除去 backend 的集合，
    // 避免调度器把生产者放到 SMT sibling 上造成不可比波动。
    const long online = ::sysconf(_SC_NPROCESSORS_CONF);
    cpu_set_t set;
    CPU_ZERO(&set);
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

const char* mode_letter() noexcept
{
    switch (kMode)
    {
        case 0: return "A";
        case 1: return "B";
        case 2: return "C";
        case 3: return "D";
        case 4: return "E";
        default: return "?";
    }
}

enum class Payload : int
{
    Int,
    IntDouble,
    Str10,
    Str64,
    Str256,
    Str1023,
    Str1024,
    Str1025,
    Str2048,
    Str8192,
};

constexpr Payload kAllPayloads[] = {Payload::Int,
                                    Payload::IntDouble,
                                    Payload::Str10,
                                    Payload::Str64,
                                    Payload::Str256,
                                    Payload::Str1023,
                                    Payload::Str1024,
                                    Payload::Str1025,
                                    Payload::Str2048,
                                    Payload::Str8192};

struct PayloadSet
{
    std::string s10 = std::string(10, 'a');
    std::string s64 = std::string(64, 'b');
    std::string s256 = std::string(256, 'c');
    std::string s1023 = std::string(1023, 'd');
    std::string s1024 = std::string(1024, 'd');
    std::string s1025 = std::string(1025, 'e');
    std::string s2048 = std::string(2048, 'f');
    std::string s8192 = std::string(8192, 'g');

    std::string_view sv(Payload p) const
    {
        switch (p)
        {
            case Payload::Str10: return s10;
            case Payload::Str64: return s64;
            case Payload::Str256: return s256;
            case Payload::Str1023: return s1023;
            case Payload::Str1024: return s1024;
            case Payload::Str1025: return s1025;
            case Payload::Str2048: return s2048;
            case Payload::Str8192: return s8192;
            default: return {};
        }
    }
};

const char* payload_name(Payload p) noexcept
{
    switch (p)
    {
        case Payload::Int: return "int";
        case Payload::IntDouble: return "int_double";
        case Payload::Str10: return "str10";
        case Payload::Str64: return "str64";
        case Payload::Str256: return "str256";
        case Payload::Str1023: return "str1023";
        case Payload::Str1024: return "str1024";
        case Payload::Str1025: return "str1025";
        case Payload::Str2048: return "str2048";
        case Payload::Str8192: return "str8192";
    }
    return "?";
}

const char* pattern_name(int pid) noexcept
{
    switch (pid)
    {
        case 0: return "minimal";
        case 1: return "default";
        case 2: return "full";
    }
    return "?";
}

const char* sink_name(SinkKind k) noexcept
{
    switch (k)
    {
        case SinkKind::Null: return "null";
        case SinkKind::DevNull: return "devnull";
        case SinkKind::File: return "file";
    }
    return "?";
}

// 每个场景的消息条数：8192 字节场景限制在 5000 条以适配 64MB ring。
int messages_for(Payload p, int base)
{
    if (p == Payload::Str8192) { return std::min(base, 5000); }
    return base;
}

std::uint64_t fnv1a(std::string_view bytes, std::uint64_t seed = 1469598103934665603ull)
{
    std::uint64_t h = seed;
    for (const char c : bytes)
    {
        h ^= static_cast<unsigned char>(c);
        h *= 1099511628211ull;
    }
    return h;
}

std::int64_t thread_cpu_ns() noexcept
{
#if defined(CLOCK_THREAD_CPUTIME_ID)
    timespec ts {};
    if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
    {
        return static_cast<std::int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
    }
#endif
    return 0;
}

struct CheckpointSample
{
    Clock::time_point wall {};
    std::int64_t cpu_ns = 0;
};

// ============================================================
// SinkState：交付计数、flush 计数、gate、checkpoint 时间戳
// ============================================================
struct SinkState
{
    std::atomic<std::uint64_t> delivered {0};
    std::atomic<std::uint64_t> flushes {0};

    // epoch：本轮起点（gated 为 release 那一刻；e2e 为生产者开始前）
    std::atomic<std::int64_t> epoch_ticks {0};

    // checkpoint 只能由 backend 线程在 gate 释放后写；数组由主线程预分配
    CheckpointSample* checkpoints = nullptr;
    std::size_t max_checkpoints = 0;
    std::size_t checkpoint_count = 0;
    std::size_t interval = 0;
    std::uint64_t expected_count = 0;
    std::atomic<std::int64_t> last_delivery_ticks {0};
    std::atomic<std::int64_t> cpu_epoch_ns {0};
    bool cpu_epoch_set = false;

    // 完成通知：主线程 wait 时睡眠，不抢 backend 的 CPU
    std::mutex done_mutex;
    std::condition_variable done_cv;

    // gate
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    std::atomic<bool> gate_pending {false};
    bool gate_release = false;
    bool gate_entered = false;

    void reset_round(std::size_t interval_,
                     CheckpointSample* storage,
                     std::size_t capacity,
                     std::uint64_t expected = 0) noexcept
    {
        delivered.store(0, std::memory_order_relaxed);
        flushes.store(0, std::memory_order_relaxed);
        checkpoints = storage;
        max_checkpoints = capacity;
        checkpoint_count = 0;
        interval = interval_;
        expected_count = expected;
        last_delivery_ticks.store(0, std::memory_order_relaxed);
        cpu_epoch_ns.store(0, std::memory_order_relaxed);
        cpu_epoch_set = false;
        {
            std::scoped_lock lk {done_mutex};
        }
    }

    void set_epoch() noexcept
    {
        epoch_ticks.store(Clock::now().time_since_epoch().count(),
                          std::memory_order_release);
    }

    void prepare_gate() noexcept
    {
        std::scoped_lock lk {gate_mutex};
        gate_release = false;
        gate_entered = false;
        gate_pending.store(true, std::memory_order_release);
    }

    void release_gate()
    {
        {
            std::scoped_lock lk {gate_mutex};
            gate_release = true;
        }
        gate_cv.notify_all();
    }

    Clock::time_point epoch() const noexcept
    {
        const auto ticks = epoch_ticks.load(std::memory_order_acquire);
        return Clock::time_point {Clock::duration {ticks}};
    }

    Clock::time_point last_delivery() const noexcept
    {
        const auto ticks = last_delivery_ticks.load(std::memory_order_acquire);
        return Clock::time_point {Clock::duration {ticks}};
    }

    std::int64_t cpu_epoch() const noexcept
    {
        return cpu_epoch_ns.load(std::memory_order_acquire);
    }
};

template <SinkKind Kind>
class CheckpointSink
{
public:
    CheckpointSink() = default;

    explicit CheckpointSink(SinkState* state, const char* path = nullptr) : state_(state)
    {
        if constexpr (Kind == SinkKind::DevNull)
        {
            file_ = std::fopen("/dev/null", "wb");
            if (file_ == nullptr) { throw std::runtime_error {"open /dev/null failed"}; }
        }
        else if constexpr (Kind == SinkKind::File)
        {
            if (path == nullptr) { throw std::runtime_error {"missing file path"}; }
            file_ = std::fopen(path, "wb");
            if (file_ == nullptr) { throw std::runtime_error {"open output file failed"}; }
        }
    }

    ~CheckpointSink()
    {
        if (file_ != nullptr) { std::fclose(file_); }
    }

    CheckpointSink(const CheckpointSink&) = delete;
    CheckpointSink& operator=(const CheckpointSink&) = delete;

    CheckpointSink(CheckpointSink&& other) noexcept
        : state_(std::exchange(other.state_, nullptr)), file_(std::exchange(other.file_, nullptr))
    {}

    CheckpointSink& operator=(CheckpointSink&& other) noexcept
    {
        if (this != &other)
        {
            if (file_ != nullptr) { std::fclose(file_); }
            state_ = std::exchange(other.state_, nullptr);
            file_ = std::exchange(other.file_, nullptr);
        }
        return *this;
    }

    template <LogLevel Level>
    void write(const FormattedMsg& msg, ErrorHandler const& handler) noexcept
    {
        write_impl(msg, handler);
    }

    void write(const FormattedMsg& msg, ErrorHandler const& handler) noexcept
    {
        write_impl(msg, handler);
    }

    void flush(ErrorHandler const& handler) noexcept
    {
        if (state_ == nullptr) { return; }
        if constexpr (Kind != SinkKind::Null)
        {
            flush_stream_unlocked(file_, handler);
        }
        state_->flushes.fetch_add(1, std::memory_order_relaxed);
    }

private:
    void write_impl(const FormattedMsg& msg, ErrorHandler const& handler) noexcept
    {
        SinkState* s = state_;
        if (s == nullptr) { return; }

        if (s->gate_pending.load(std::memory_order_acquire))
        {
            std::unique_lock lk {s->gate_mutex};
            if (s->gate_pending.load(std::memory_order_relaxed))
            {
                s->gate_entered = true;
                s->gate_cv.notify_all();
                s->gate_cv.wait(lk, [s] { return s->gate_release; });
                s->gate_pending.store(false, std::memory_order_release);
            }
        }

        if (!s->cpu_epoch_set)
        {
            s->cpu_epoch_ns.store(thread_cpu_ns(), std::memory_order_relaxed);
            s->cpu_epoch_set = true;
        }

        if constexpr (Kind != SinkKind::Null)
        {
            write_stream_unlocked(msg.buf,
                                  1,
                                  static_cast<std::size_t>(msg.total_len),
                                  file_,
                                  handler);
        }

        const auto next = s->delivered.load(std::memory_order_relaxed) + 1;
        if (s->interval != 0 && (next % s->interval) == 0)
        {
            const auto now = Clock::now();
            const auto cpu_now = thread_cpu_ns();
            if (s->checkpoint_count < s->max_checkpoints)
            {
                s->checkpoints[s->checkpoint_count++] = CheckpointSample {now, cpu_now};
            }
        }
        // release store 发布计数与 checkpoint_count/checkpoints 写入
        s->delivered.store(next, std::memory_order_release);
        if (next == s->expected_count)
        {
            const auto done = Clock::now();
            s->last_delivery_ticks.store(done.time_since_epoch().count(),
                                         std::memory_order_release);
            {
                std::scoped_lock lk {s->done_mutex};
            }
            s->done_cv.notify_all();
        }
    }

    SinkState* state_ = nullptr;
    FILE* file_ = nullptr;
};

// 简单的捕获 Sink（行为校验用）
struct CaptureSink
{
    std::string* out = nullptr;

    CaptureSink() = default;
    explicit CaptureSink(std::string& s) : out(&s) {}

    template <LogLevel Level>
    void write(const FormattedMsg& msg, ErrorHandler const&) noexcept
    {
        if (out != nullptr) { out->append(msg.buf, static_cast<std::size_t>(msg.total_len)); }
    }

    void write(const FormattedMsg& msg, ErrorHandler const&) noexcept
    {
        if (out != nullptr) { out->append(msg.buf, static_cast<std::size_t>(msg.total_len)); }
    }

    void flush(ErrorHandler const&) noexcept {}
};

struct CountingSink
{
    std::atomic<std::uint64_t>* count = nullptr;

    CountingSink() = default;
    explicit CountingSink(std::atomic<std::uint64_t>& c) : count(&c) {}

    template <LogLevel Level>
    void write(const FormattedMsg&, ErrorHandler const&) noexcept
    {
        if (count != nullptr) { count->fetch_add(1, std::memory_order_relaxed); }
    }

    void write(const FormattedMsg&, ErrorHandler const&) noexcept
    {
        if (count != nullptr) { count->fetch_add(1, std::memory_order_relaxed); }
    }

    void flush(ErrorHandler const&) noexcept {}
};

// ============================================================
// 公共统计与输出
// ============================================================
struct ScenarioStats
{
    std::vector<double> front;
    std::vector<double> drain;
    std::vector<double> drain_cpu;
    double cold_front = 0;
    double cold_drain = 0;
    std::vector<double> flush_us;
    std::size_t rounds = 0;
    long long calls = 0;
    double init_ms = 0;
    double teardown_ms = 0;
    double allocs_per_msg = 0;
    bool delivered_ok = true;
    std::uint64_t total_flushes = 0;
};

struct DecodedSamples
{
    std::vector<double> wall;
    std::vector<double> cpu;
};

DecodedSamples decode_checkpoints(const SinkState& state,
                                  std::size_t interval,
                                  std::size_t expected)
{
    DecodedSamples out;
    const auto count = state.checkpoint_count;
    out.wall.reserve(count);
    out.cpu.reserve(count);
    auto prev = state.epoch();
    auto prev_cpu = state.cpu_epoch();
    for (std::size_t i = 0; i < count; ++i)
    {
        const auto cp = state.checkpoints[i];
        const double ns = elapsed_ns(prev, cp.wall) / static_cast<double>(interval);
        out.wall.push_back(ns);
        if (prev_cpu != 0 && cp.cpu_ns != 0)
        {
            out.cpu.push_back(static_cast<double>(cp.cpu_ns - prev_cpu) /
                              static_cast<double>(interval));
        }
        prev = cp.wall;
        prev_cpu = cp.cpu_ns;
    }
    (void)expected;
    return out;
}

bool wait_delivered(SinkState& state, std::uint64_t expected)
{
    const auto deadline = Clock::now() + std::chrono::seconds(90);
    std::unique_lock lk {state.done_mutex};
    const bool reached = state.done_cv.wait_until(
        lk, deadline, [&]
        { return state.delivered.load(std::memory_order_acquire) >= expected; });
    return reached && state.delivered.load(std::memory_order_acquire) == expected;
}

bool wait_gate_entered(SinkState& state)
{
    std::unique_lock lk {state.gate_mutex};
    return state.gate_cv.wait_for(lk, std::chrono::seconds(10), [&]
                                  { return state.gate_entered; });
}

void print_gated_result(SinkState& state,
                        const char* section_label,
                        SinkKind sink,
                        int pid,
                        Payload pl,
                        int messages,
                        int rounds,
                        std::size_t chunk,
                        int threads,
                        const ScenarioStats& st)
{
    (void)state;
    const auto fs = summarize(st.front);
    const auto ds = summarize(st.drain);
    const auto dc = summarize(st.drain_cpu);
    const auto fl = summarize(st.flush_us);
    std::printf("RESULT mode=%s variant=%d kind=gated section=%s sink=%s pattern=%s "
                "payload=%s threads=%d messages=%d rounds=%d chunk=%zu "
                "front_samples=%zu drain_samples=%zu calls=%lld "
                "cold_front_ns=%.2f cold_drain_ns=%.2f "
                "front_p50_ns=%.2f front_p99_ns=%.2f front_p999_ns=%.2f front_max_ns=%.2f "
                "drain_p50_ns=%.2f drain_p99_ns=%.2f drain_p999_ns=%.2f drain_max_ns=%.2f "
                "drain_cpu_p50_ns=%.2f drain_cpu_p99_ns=%.2f drain_cpu_max_ns=%.2f "
                "flush_p50_us=%.2f flush_p99_us=%.2f flush_samples=%zu "
                "init_ms=%.3f teardown_ms=%.3f allocs_per_msg=%.4f "
                "delivered_ok=%d flushes=%llu\n",
                mode_letter(),
                kMode,
                section_label,
                sink_name(sink),
                pattern_name(pid),
                payload_name(pl),
                threads,
                messages,
                rounds,
                chunk,
                fs.samples,
                ds.samples,
                st.calls,
                st.cold_front,
                st.cold_drain,
                fs.p50,
                fs.p99,
                fs.p99_9,
                fs.max,
                ds.p50,
                ds.p99,
                ds.p99_9,
                ds.max,
                dc.p50,
                dc.p99,
                dc.max,
                fl.p50,
                fl.p99,
                fl.samples,
                st.init_ms,
                st.teardown_ms,
                st.allocs_per_msg,
                st.delivered_ok ? 1 : 0,
                static_cast<unsigned long long>(st.total_flushes));
}

void print_e2e_result(std::vector<double> totals,
                      std::vector<double> fronts,
                      const char* section_label,
                      SinkKind sink,
                      int pid,
                      Payload pl,
                      int messages,
                      int rounds,
                      int threads,
                      const ScenarioStats& st)
{
    const auto ts = summarize(std::move(totals));
    const auto fs = summarize(std::move(fronts));
    std::printf("RESULT mode=%s variant=%d kind=e2e section=%s sink=%s pattern=%s "
                "payload=%s threads=%d messages=%d rounds=%d chunk=%d "
                "e2e_samples=%zu e2e_front_samples=%zu calls=%lld "
                "e2e_total_p50_ns=%.2f e2e_total_p99_ns=%.2f e2e_total_p999_ns=%.2f "
                "e2e_total_max_ns=%.2f e2e_front_p50_ns=%.2f e2e_front_p99_ns=%.2f "
                "e2e_front_max_ns=%.2f flush_p50_us=%.2f flush_samples=%zu "
                "init_ms=%.3f teardown_ms=%.3f allocs_per_msg=%.4f delivered_ok=%d\n",
                mode_letter(),
                kMode,
                section_label,
                sink_name(sink),
                pattern_name(pid),
                payload_name(pl),
                threads,
                messages,
                rounds,
                static_cast<int>(kChunk),
                ts.samples,
                fs.samples,
                st.calls,
                ts.p50,
                ts.p99,
                ts.p99_9,
                ts.max,
                fs.p50,
                fs.p99,
                fs.max,
                st.flush_us.empty() ? 0.0 : summarize(st.flush_us).p50,
                st.flush_us.size(),
                st.init_ms,
                st.teardown_ms,
                st.allocs_per_msg,
                st.delivered_ok ? 1 : 0);
}

// 按 payload 发射 begin 开始的 count 条消息（真实 LOG_INFO 宏路径）
template <typename LoggerT>
inline void emit_range(LoggerT& logger,
                       Payload pl,
                       const PayloadSet& data,
                       int begin,
                       int count)
{
    switch (pl)
    {
        case Payload::Int:
            for (int i = begin; i < begin + count; ++i) { LOG_INFO(logger, "value {}", i); }
            break;
        case Payload::IntDouble:
            for (int i = begin; i < begin + count; ++i)
            {
                LOG_INFO(logger, "value {} {}", i, 1.25);
            }
            break;
        default:
        {
            const std::string_view sv = data.sv(pl);
            for (int i = 0; i < count; ++i) { LOG_INFO(logger, "{}", sv); }
            break;
        }
    }
}

// ============================================================
// 单生产者：gated + e2e
// ============================================================
template <SinkKind Kind, std::size_t Capacity, typename PatternT>
void run_single_scenario(int pid,
                         Payload pl,
                         const PayloadSet& data,
                         SinkState& state,
                         const char* file_path,
                         int base_messages,
                         int rounds,
                         int e2e_rounds,
                         bool do_e2e)
{
    const int messages = messages_for(pl, base_messages);
    const std::size_t chunks = static_cast<std::size_t>(messages) / kChunk;
    std::vector<CheckpointSample> checkpoints(chunks);
    std::vector<double> front_samples;
    std::vector<double> drain_samples;
    std::vector<double> drain_cpu_samples;
    std::vector<double> flush_us;
    front_samples.reserve(static_cast<std::size_t>(rounds) * chunks);
    drain_samples.reserve(static_cast<std::size_t>(rounds) * chunks);
    drain_cpu_samples.reserve(static_cast<std::size_t>(rounds) * chunks);
    flush_us.reserve(static_cast<std::size_t>(rounds));

    ScenarioStats st;
    st.rounds = static_cast<std::size_t>(rounds);
    st.calls = static_cast<long long>(messages) * rounds;

    auto make_logger = [&]
    {
        return async_logger<"step05b", Capacity, QueueFullPolicy::Block>() | PatternT {} |
               CheckpointSink<Kind> {&state, file_path};
    };
    using LoggerType = decltype(make_logger());
    std::optional<LoggerType> holder;

    if (g_pin_backend >= 0) { (void)pin_current_cpu(g_pin_backend); }
    const auto init0 = Clock::now();
    holder.emplace(make_logger());
    holder->ensure_materialized();
    const auto init1 = Clock::now();
    st.init_ms = elapsed_ns(init0, init1) / 1e6;
    if (g_pin_main >= 0) { (void)pin_current_cpu(g_pin_main); }

    auto one_gated_round = [&](bool record)
    {
        state.reset_round(
            kChunk, checkpoints.data(), checkpoints.size(), static_cast<std::uint64_t>(messages));
        state.prepare_gate();
        const auto t0 = Clock::now();
        for (int j = 0; j < static_cast<int>(chunks); ++j)
        {
            const auto a = Clock::now();
            emit_range(*holder, pl, data, j * static_cast<int>(kChunk), static_cast<int>(kChunk));
            const auto b = Clock::now();
            if (record)
            {
                front_samples.push_back(elapsed_ns(a, b) / static_cast<double>(kChunk));
            }
        }
        const auto t1 = Clock::now();
        if (!record) { st.cold_front = elapsed_ns(t0, t1) / messages; }

        state.set_epoch();
        state.release_gate();
        const auto drain_ok = wait_delivered(state, static_cast<std::uint64_t>(messages));
        const auto t2 = Clock::now();
        if (!record)
        {
            st.cold_drain = elapsed_ns(state.epoch(), state.last_delivery()) / messages;
        }
        else if (drain_ok && state.checkpoint_count == chunks)
        {
            auto decoded = decode_checkpoints(state, kChunk, chunks);
            drain_samples.insert(
                drain_samples.end(), decoded.wall.begin(), decoded.wall.end());
            drain_cpu_samples.insert(
                drain_cpu_samples.end(), decoded.cpu.begin(), decoded.cpu.end());
        }
        else
        {
            st.delivered_ok = false;
        }
        st.delivered_ok =
            st.delivered_ok && drain_ok &&
            state.delivered.load(std::memory_order_acquire) ==
                static_cast<std::uint64_t>(messages);

        const auto f0 = Clock::now();
        holder->flush();
        const auto f1 = Clock::now();
        if (record) { flush_us.push_back(elapsed_ns(f0, f1) / 1e3); }
    };

    // cold + steady gated
    for (int r = 0; r < rounds + 1; ++r) { one_gated_round(r > 0); }

    // 分配计数窗口（稳态，gated 或不阻塞；使用 gated 保证后端处理在同一窗口）
    const int alloc_messages = std::min(messages, 2000);
    {
        state.reset_round(0, nullptr, 0, static_cast<std::uint64_t>(alloc_messages));
        state.prepare_gate();
        const auto t0 = Clock::now();
        g_allocations.store(0, std::memory_order_relaxed);
        g_count_allocations.store(true, std::memory_order_release);
        emit_range(*holder, pl, data, 0, alloc_messages);
        state.set_epoch();
        state.release_gate();
        const bool ok = wait_delivered(state, static_cast<std::uint64_t>(alloc_messages));
        g_count_allocations.store(false, std::memory_order_release);
        holder->flush();
        (void)t0;
        st.allocs_per_msg = static_cast<double>(g_allocations.load(std::memory_order_relaxed)) /
                            alloc_messages;
        st.delivered_ok = st.delivered_ok && ok &&
                          state.delivered.load(std::memory_order_acquire) ==
                              static_cast<std::uint64_t>(alloc_messages);
    }

    std::vector<double> e2e_totals;
    std::vector<double> e2e_fronts;
    std::vector<double> e2e_flush_us;
    if (do_e2e)
    {
        e2e_totals.reserve(static_cast<std::size_t>(e2e_rounds));
        e2e_fronts.reserve(static_cast<std::size_t>(e2e_rounds));
        // 一轮预热后采样；不使用 gate，生产者与后端并发。
        for (int r = 0; r < e2e_rounds + 1; ++r)
        {
            state.reset_round(0, nullptr, 0, static_cast<std::uint64_t>(messages));
            state.set_epoch();
            const auto t0 = Clock::now();
            // 分块记录生产者 front 采样（这里只保留整轮 front，避免大矩阵输出过多）
            emit_range(*holder, pl, data, 0, messages);
            const auto t1 = Clock::now();
            const bool ok = wait_delivered(state, static_cast<std::uint64_t>(messages));
            const auto t2 = Clock::now();
            const auto f0 = Clock::now();
            holder->flush();
            const auto f1 = Clock::now();
            st.delivered_ok = st.delivered_ok && ok &&
                              state.delivered.load(std::memory_order_acquire) ==
                                  static_cast<std::uint64_t>(messages);
            if (r > 0)
            {
                e2e_totals.push_back(elapsed_ns(t0, state.last_delivery()) / messages);
                e2e_fronts.push_back(elapsed_ns(t0, t1) / messages);
                e2e_flush_us.push_back(elapsed_ns(f0, f1) / 1e3);
            }
        }
    }

    const auto teardown0 = Clock::now();
    holder.reset();
    const auto teardown1 = Clock::now();
    st.teardown_ms = elapsed_ns(teardown0, teardown1) / 1e6;

    const auto gated_flushes = state.flushes.load(std::memory_order_relaxed);
    st.front = std::move(front_samples);
    st.drain = std::move(drain_samples);
    st.drain_cpu = std::move(drain_cpu_samples);
    st.flush_us = flush_us;
    st.total_flushes = gated_flushes;
    print_gated_result(state,
                       "single",
                       Kind,
                       pid,
                       pl,
                       messages,
                       rounds,
                       kChunk,
                       1,
                       st);
    if (do_e2e)
    {
        ScenarioStats e2e_st = st;
        e2e_st.flush_us = std::move(e2e_flush_us);
        print_e2e_result(std::move(e2e_totals),
                         std::move(e2e_fronts),
                         "single",
                         Kind,
                         pid,
                         pl,
                         messages,
                         e2e_rounds,
                         1,
                         e2e_st);
    }
}

template <SinkKind Kind, std::size_t Capacity>
void run_single_dispatch(int pid,
                         Payload pl,
                         const PayloadSet& data,
                         SinkState& state,
                         const char* file_path,
                         int messages,
                         int rounds,
                         int e2e_rounds,
                         bool do_e2e)
{
    switch (pid)
    {
        case 0:
            run_single_scenario<Kind, Capacity, MinimalPattern>(
                pid, pl, data, state, file_path, messages, rounds, e2e_rounds, do_e2e);
            break;
        case 1:
            run_single_scenario<Kind, Capacity, DefaultPattern>(
                pid, pl, data, state, file_path, messages, rounds, e2e_rounds, do_e2e);
            break;
        case 2:
            run_single_scenario<Kind, Capacity, FullPattern>(
                pid, pl, data, state, file_path, messages, rounds, e2e_rounds, do_e2e);
            break;
    }
}

// ============================================================
// 多生产者：gated + e2e + 分配窗口
// ============================================================
template <std::size_t Capacity, typename PatternT>
void run_multi_scenario(int threads,
                        int pid,
                        Payload pl,
                        const PayloadSet& data,
                        int base_messages,
                        int rounds,
                        int e2e_rounds)
{
    const int messages = messages_for(pl, base_messages);
    // 要求 messages 整除 threads*kChunk（benchmark 默认 10000 与 50 满足 1/2/4/8）
    if (messages % (threads * static_cast<int>(kChunk)) != 0)
    {
        std::printf("SKIP multi threads=%d payload=%s messages=%d not divisible\n",
                    threads,
                    payload_name(pl),
                    messages);
        return;
    }
    const int per_thread = messages / threads;
    const int chunks_per_thread = per_thread / static_cast<int>(kChunk);
    const std::size_t total_chunks = static_cast<std::size_t>(messages) / kChunk;

    SinkState state;
    std::vector<CheckpointSample> checkpoints(total_chunks);
    std::vector<double> drain_samples;
    std::vector<double> drain_cpu_samples;
    drain_samples.reserve(static_cast<std::size_t>(rounds) * total_chunks);
    drain_cpu_samples.reserve(static_cast<std::size_t>(rounds) * total_chunks);
    std::vector<double> flush_us;
    flush_us.reserve(static_cast<std::size_t>(rounds));

    auto make_multi_logger = [&]
    {
        return async_logger<"step05b_multi", Capacity, QueueFullPolicy::Block>() | PatternT {} |
               CheckpointSink<SinkKind::Null> {&state, nullptr};
    };
    using LoggerType = decltype(make_multi_logger());
    std::optional<LoggerType> holder;

    ScenarioStats st;
    st.rounds = static_cast<std::size_t>(rounds);
    st.calls = static_cast<long long>(messages) * rounds;

    if (g_pin_backend >= 0) { (void)pin_current_cpu(g_pin_backend); }
    const auto init0 = Clock::now();
    holder.emplace(make_multi_logger());
    holder->ensure_materialized();
    const auto init1 = Clock::now();
    st.init_ms = elapsed_ns(init0, init1) / 1e6;
    if (g_pin_backend >= 0) { (void)pin_current_except(g_pin_backend); }
    else if (g_pin_main >= 0) { (void)pin_current_cpu(g_pin_main); }

    std::barrier start_barrier(threads + 1);
    std::barrier done_barrier(threads + 1);
    std::vector<std::vector<double>> thread_front(static_cast<std::size_t>(threads));
    for (auto& v : thread_front)
    {
        v.reserve(static_cast<std::size_t>(rounds) * chunks_per_thread);
    }

    // pass 0: gated（cold + steady + 分配窗口一轮）
    // pass 1: e2e（warm + steady）
    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(threads));
    for (int t = 0; t < threads; ++t)
    {
        workers.emplace_back(
            [&, t]
            {
                const int begin = t * per_thread;
                // gated 轮数：1(cold) + rounds(steady) + 1(alloc)
                for (int r = 0; r < rounds + 2; ++r)
                {
                    start_barrier.arrive_and_wait();
                    for (int c = 0; c < chunks_per_thread; ++c)
                    {
                        const auto a = Clock::now();
                        emit_range(*holder,
                                   pl,
                                   data,
                                   begin + c * static_cast<int>(kChunk),
                                   static_cast<int>(kChunk));
                        const auto b = Clock::now();
                        if (r >= 1 && r <= rounds)
                        {
                            thread_front[static_cast<std::size_t>(t)].push_back(
                                elapsed_ns(a, b) / static_cast<double>(kChunk));
                        }
                    }
                    done_barrier.arrive_and_wait();
                }
                // e2e 轮数：1(warm) + e2e_rounds
                for (int r = 0; r < e2e_rounds + 1; ++r)
                {
                    start_barrier.arrive_and_wait();
                    emit_range(*holder, pl, data, begin, per_thread);
                    done_barrier.arrive_and_wait();
                }
            });
    }

    // pass 0 gated
    for (int r = 0; r < rounds + 2; ++r)
    {
        if (r <= rounds)
        {
            state.reset_round(kChunk,
                              checkpoints.data(),
                              checkpoints.size(),
                              static_cast<std::uint64_t>(messages));
            state.prepare_gate();
            const auto tw0 = Clock::now();
            start_barrier.arrive_and_wait();
            done_barrier.arrive_and_wait();
            const auto tw1 = Clock::now();
            if (r == 0) { st.cold_front = elapsed_ns(tw0, tw1) / messages; }

            state.set_epoch();
            state.release_gate();
            const bool ok = wait_delivered(state, static_cast<std::uint64_t>(messages));
            const auto t2 = Clock::now();
            if (r == 0)
            {
                st.cold_drain = elapsed_ns(state.epoch(), state.last_delivery()) / messages;
            }
            else if (ok && state.checkpoint_count == total_chunks)
            {
                auto decoded = decode_checkpoints(state, kChunk, total_chunks);
                drain_samples.insert(
                    drain_samples.end(), decoded.wall.begin(), decoded.wall.end());
                drain_cpu_samples.insert(
                    drain_cpu_samples.end(), decoded.cpu.begin(), decoded.cpu.end());
            }
            else
            {
                st.delivered_ok = false;
            }
            st.delivered_ok = st.delivered_ok && ok &&
                              state.delivered.load(std::memory_order_acquire) ==
                                  static_cast<std::uint64_t>(messages);
            const auto f0 = Clock::now();
            holder->flush();
            const auto f1 = Clock::now();
            if (r >= 1) { flush_us.push_back(elapsed_ns(f0, f1) / 1e3); }
        }
        else
        {
            // 分配窗口轮
            state.reset_round(0, nullptr, 0, static_cast<std::uint64_t>(messages));
            state.prepare_gate();
            g_allocations.store(0, std::memory_order_relaxed);
            g_count_allocations.store(true, std::memory_order_release);
            start_barrier.arrive_and_wait();
            done_barrier.arrive_and_wait();
            state.set_epoch();
            state.release_gate();
            const bool ok = wait_delivered(state, static_cast<std::uint64_t>(messages));
            g_count_allocations.store(false, std::memory_order_release);
            holder->flush();
            st.allocs_per_msg =
                static_cast<double>(g_allocations.load(std::memory_order_relaxed)) / messages;
            st.delivered_ok = st.delivered_ok && ok &&
                              state.delivered.load(std::memory_order_acquire) ==
                                  static_cast<std::uint64_t>(messages);
        }
    }

    const auto gated_flushes = state.flushes.load(std::memory_order_relaxed);

    // pass 1 e2e
    std::vector<double> e2e_totals;
    std::vector<double> e2e_fronts;
    std::vector<double> e2e_flush_us;
    e2e_totals.reserve(static_cast<std::size_t>(e2e_rounds));
    e2e_fronts.reserve(static_cast<std::size_t>(e2e_rounds));
    for (int r = 0; r < e2e_rounds + 1; ++r)
    {
        state.reset_round(0, nullptr, 0, static_cast<std::uint64_t>(messages));
        state.set_epoch();
        const auto t0 = Clock::now();
        start_barrier.arrive_and_wait();
        const bool ok = wait_delivered(state, static_cast<std::uint64_t>(messages));
        const auto t2 = Clock::now();
        done_barrier.arrive_and_wait();
        const auto f0 = Clock::now();
        holder->flush();
        const auto f1 = Clock::now();
        st.delivered_ok = st.delivered_ok && ok &&
                          state.delivered.load(std::memory_order_acquire) ==
                              static_cast<std::uint64_t>(messages);
        if (r > 0)
        {
            e2e_totals.push_back(elapsed_ns(t0, state.last_delivery()) / messages);
            e2e_flush_us.push_back(elapsed_ns(f0, f1) / 1e3);
        }
    }

    for (auto& t : workers) { t.join(); }

    const auto teardown0 = Clock::now();
    holder.reset();
    const auto teardown1 = Clock::now();
    st.teardown_ms = elapsed_ns(teardown0, teardown1) / 1e6;

    std::vector<double> fronts;
    for (auto& v : thread_front)
    {
        fronts.insert(fronts.end(), v.begin(), v.end());
    }
    st.front = std::move(fronts);
    st.drain = std::move(drain_samples);
    st.drain_cpu = std::move(drain_cpu_samples);
    st.flush_us = flush_us;
    st.total_flushes = gated_flushes;
    // multi 行 threads 字段区分；kind=gated 与 e2e 各一行
    print_gated_result(state,
                       "multi",
                       SinkKind::Null,
                       pid,
                       pl,
                       messages,
                       rounds,
                       kChunk,
                       threads,
                       st);
    ScenarioStats e2e_st = st;
    e2e_st.flush_us = std::move(e2e_flush_us);
    print_e2e_result(std::move(e2e_totals),
                     std::move(e2e_fronts),
                     "multi",
                     SinkKind::Null,
                     pid,
                     pl,
                     messages,
                     e2e_rounds,
                     threads,
                     e2e_st);
}

template <typename PatternT>
void run_multi_pattern(int threads,
                       int pid,
                       Payload pl,
                       const PayloadSet& data,
                       int messages,
                       int rounds,
                       int e2e_rounds)
{
    constexpr std::size_t kMultiCapacity = 16 * 1024 * 1024;
    run_multi_scenario<kMultiCapacity, PatternT>(threads, pid, pl, data, messages, rounds, e2e_rounds);
}

// ============================================================
// 行为校验：输出、快照、异常、formatter 调用次数、截断
// ============================================================
std::string expected_message_bytes(std::string_view msg, std::size_t space)
{
    constexpr std::string_view marker = "...<truncated>";
    if (msg.size() <= space) { return std::string(msg); }
    const std::size_t budget = space > 0 ? space - 1 : 0;
    const std::size_t keep = budget > marker.size() ? budget - marker.size() : 0;
    const std::size_t marker_len = std::min(marker.size(), budget - keep);
    std::string out;
    out.append(msg.substr(0, keep));
    out.append(marker.substr(0, marker_len));
    return out;
}

std::string expected_minimal_line(std::string_view msg)
{
    constexpr std::size_t header = 6; // "INFO: "
    constexpr std::size_t buf_end = FormattedMsg::BUFFER_SIZE - 1;
    const std::size_t space = buf_end - header;
    std::string line = "INFO: ";
    line += expected_message_bytes(msg, space);
    if (line.size() < buf_end) { line.push_back('\n'); }
    return line;
}

struct MatrixSummary
{
    std::uint64_t checksum = 1469598103934665603ull;
    std::size_t bytes = 0;
    std::size_t cases = 0;
    bool ok = true;
};

template <typename PatternT>
void verify_pattern_matrix(int pid,
                           const PayloadSet& data,
                           MatrixSummary& minimal_summary)
{
    // 只用 MinimalPattern 做逐字节基线校验；Default/Full 做结构校验。
    for (const Payload p : kAllPayloads)
    {
        std::string captured;
        auto logger = async_logger<"step05b_verify">() | ManualPump{} | PatternT {} |
                      CaptureSink {captured};
        if constexpr (std::is_same_v<PatternT, MinimalPattern>)
        {
            const std::string_view sv =
                p == Payload::Int ? std::string_view {"value 123"}
                : p == Payload::IntDouble ? std::string_view {"value 123 1.25"}
                                          : data.sv(p);
            for (int k = 0; k < 4; ++k) { LOG_INFO(logger, "{}", sv); }
            logger.flush();
            std::string expected;
            for (int k = 0; k < 4; ++k) { expected += expected_minimal_line(sv); }
            if (captured != expected)
            {
                minimal_summary.ok = false;
                std::printf("BEHAVIOR check=minimal_exact mode=%s pattern=%s payload=%s ok=0 "
                            "captured=%zu expected=%zu\n",
                            mode_letter(),
                            pattern_name(pid),
                            payload_name(p),
                            captured.size(),
                            expected.size());
            }
            minimal_summary.bytes += captured.size();
            minimal_summary.checksum = fnv1a(captured, minimal_summary.checksum);
            minimal_summary.cases++;
        }
        else
        {
            std::string_view sv = p == Payload::Int
                                      ? std::string_view {"value 123"}
                                  : p == Payload::IntDouble
                                      ? std::string_view {"value 123 1.25"}
                                      : data.sv(p);
            for (int k = 0; k < 4; ++k) { LOG_INFO(logger, "{}", sv); }
            logger.flush();
            // 结构检查：每条以 '[' 开头、以 '\n' 结尾、长度 <= 1023。
            std::size_t pos = 0;
            int lines = 0;
            while (pos < captured.size())
            {
                const auto nl = captured.find('\n', pos);
                if (nl == std::string::npos) { minimal_summary.ok = false; break; }
                const std::string_view line {captured.data() + pos, nl - pos + 1};
                if (line.size() > FormattedMsg::BUFFER_SIZE - 1 || line.front() != '[' ||
                    line.back() != '\n')
                {
                    minimal_summary.ok = false;
                }
                ++lines;
                pos = nl + 1;
            }
            if (lines != 4) { minimal_summary.ok = false; }
            minimal_summary.cases++;
        }
    }
}

// 自定义类型：可抛异常、统计 formatter 调用次数
struct BoomValue
{
    int id = 0;
};
std::atomic<int> g_boom_calls {0};
std::atomic<bool> g_boom_throw {false};

struct BoomUnknown
{};
std::atomic<int> g_unknown_calls {0};

struct GeneratedText
{
    std::size_t len = 0;
    char ch = 'z';
};
std::atomic<int> g_generated_calls {0};

} // namespace

template <>
struct std::formatter<BoomValue, char> : std::formatter<std::string_view, char>
{
    template <typename FormatContext>
    auto format(const BoomValue& value, FormatContext& ctx) const
    {
        g_boom_calls.fetch_add(1, std::memory_order_relaxed);
        if (g_boom_throw.load(std::memory_order_relaxed))
        {
            throw std::runtime_error {"step05b formatter boom"};
        }
        (void)value;
        return std::formatter<std::string_view, char>::format(std::string_view {"boom"}, ctx);
    }
};

template <>
struct std::formatter<BoomUnknown, char> : std::formatter<std::string_view, char>
{
    template <typename FormatContext>
    auto format(const BoomUnknown&, FormatContext& ctx) const -> decltype(ctx.out())
    {
        g_unknown_calls.fetch_add(1, std::memory_order_relaxed);
        throw 42;
        return ctx.out();
    }
};

template <>
struct std::formatter<GeneratedText, char> : std::formatter<std::string_view, char>
{
    template <typename FormatContext>
    auto format(const GeneratedText& value, FormatContext& ctx) const
    {
        g_generated_calls.fetch_add(1, std::memory_order_relaxed);
        const std::string text(value.len, value.ch);
        return std::format_to(ctx.out(), "{}", std::string_view {text});
    }
};

namespace
{

void behavior_snapshot_and_truncation(const PayloadSet& data)
{
    // 快照：string_view / std::string / const char* 在 poll 前被修改，输出必须是提交时内容。
    {
        std::string payload(64, 's');
        const std::string original = payload;
        std::string captured;
        auto logger = async_logger<"step05b_snap">() | ManualPump{} | MinimalPattern {} |
                      CaptureSink {captured};
        LOG_INFO(logger, "{}", std::string_view {payload});
        LOG_INFO(logger, "{}", payload);
        LOG_INFO(logger, "{}", payload.c_str());
        payload.assign(64, 'X');
        logger.flush();
        std::string expected;
        for (int i = 0; i < 3; ++i) { expected += expected_minimal_line(original); }
        const bool ok = captured == expected;
        std::printf("BEHAVIOR check=snapshot mode=%s bytes=%zu checksum=%016llx ok=%d\n",
                    mode_letter(),
                    captured.size(),
                    static_cast<unsigned long long>(fnv1a(captured)),
                    ok ? 1 : 0);
    }

    // 截断边界逐字节比对（含 1000/1017/1018 等实际可用空间边界）
    const std::string s1000(1000, 'm');
    const std::string s1017(1017, 'n');
    const std::string s1018(1018, 'n');
    const std::vector<std::string_view> lengths {
        data.s10, data.s64, data.s256, s1000, s1017, s1018, data.s1023, data.s1024,
        data.s1025, data.s2048, data.s8192};
    std::string captured;
    auto logger = async_logger<"step05b_trunc">() | ManualPump{} | MinimalPattern {} |
                  CaptureSink {captured};
    for (const auto sv : lengths) { LOG_INFO(logger, "{}", sv); }
    logger.flush();
    std::string expected;
    for (const auto sv : lengths) { expected += expected_minimal_line(sv); }
    const bool ok = captured == expected;
    std::printf("BEHAVIOR check=truncation mode=%s lengths=%zu bytes=%zu checksum=%016llx ok=%d\n",
                mode_letter(),
                lengths.size(),
                captured.size(),
                static_cast<unsigned long long>(fnv1a(captured)),
                ok ? 1 : 0);
}

void behavior_exception_and_formatter(const PayloadSet& data)
{
    // 异常：自定义 formatter 抛 std::runtime_error，不写半条消息，错误回调收到，之后可恢复。
    {
        std::string captured;
        std::string errors;
        auto logger = async_logger<"step05b_boom">() | ManualPump{} | MinimalPattern {} |
                      CaptureSink {captured};
        logger.set_error_handler([&](std::string_view msg) { errors.append(msg); });

        g_boom_calls.store(0, std::memory_order_relaxed);
        g_boom_throw.store(true, std::memory_order_relaxed);
        LOG_INFO(logger, "{}", BoomValue {1});
        logger.flush();
        const int calls_after_throw = g_boom_calls.load(std::memory_order_relaxed);
        const bool no_output = captured.empty();
        const bool got_error = errors.find("step05b formatter boom") != std::string::npos;

        g_boom_throw.store(false, std::memory_order_relaxed);
        LOG_INFO(logger, "{}", BoomValue {2});
        logger.flush();
        const int calls_after_recover = g_boom_calls.load(std::memory_order_relaxed);
        const bool recovered = captured == expected_minimal_line("boom");
        const bool ok = calls_after_throw == 1 && no_output && got_error &&
                        calls_after_recover == 2 && recovered;
        std::printf("BEHAVIOR check=exception mode=%s calls_after_throw=%d calls_after_recover=%d "
                    "errors=%zu output_bytes=%zu ok=%d\n",
                    mode_letter(),
                    calls_after_throw,
                    calls_after_recover,
                    errors.size(),
                    captured.size(),
                    ok ? 1 : 0);
    }

    // unknown exception 同样不能写半条消息
    {
        std::string captured;
        std::string errors;
        auto logger = async_logger<"step05b_unknown">() | ManualPump{} | MinimalPattern {} |
                      CaptureSink {captured};
        logger.set_error_handler([&](std::string_view msg) { errors.append(msg); });
        g_unknown_calls.store(0, std::memory_order_relaxed);
        LOG_INFO(logger, "{}", BoomUnknown {});
        logger.flush();
        const bool ok = g_unknown_calls.load(std::memory_order_relaxed) == 1 &&
                        captured.empty() && !errors.empty();
        std::printf("BEHAVIOR check=exception_unknown mode=%s calls=%d errors=%zu ok=%d\n",
                    mode_letter(),
                    g_unknown_calls.load(std::memory_order_relaxed),
                    errors.size(),
                    ok ? 1 : 0);
    }

    // formatter 调用次数：每个消息必须恰好调用一次 formatter，长输出也不能探测后重格式化。
    {
        bool ok = true;
        std::size_t total_bytes = 0;
        std::uint64_t hash = 1469598103934665603ull;
        const std::size_t lens[] = {10, 64, 256, 1024, 1025, 2048, 8192};
        for (const std::size_t len : lens)
        {
            std::string captured;
            auto logger = async_logger<"step05b_gen">() | ManualPump{} | MinimalPattern {} |
                          CaptureSink {captured};
            g_generated_calls.store(0, std::memory_order_relaxed);
            LOG_INFO(logger, "{}", GeneratedText {len, 'z'});
            logger.flush();
            const std::string expected =
                expected_minimal_line(std::string(len, 'z'));
            const bool match = captured == expected;
            const bool once = g_generated_calls.load(std::memory_order_relaxed) == 1;
            ok = ok && match && once;
            total_bytes += captured.size();
            hash = fnv1a(captured, hash);
            if (!match || !once)
            {
                std::printf("BEHAVIOR check=formatter_detail mode=%s len=%zu match=%d calls=%d\n",
                            mode_letter(),
                            len,
                            match ? 1 : 0,
                            g_generated_calls.load(std::memory_order_relaxed));
            }
        }
        std::printf("BEHAVIOR check=formatter_calls mode=%s cases=%zu bytes=%zu "
                    "checksum=%016llx ok=%d\n",
                    mode_letter(),
                    sizeof(lens) / sizeof(lens[0]),
                    total_bytes,
                    static_cast<unsigned long long>(hash),
                    ok ? 1 : 0);
    }

    // 格式化异常后的多消息交付不被污染（背景线程路径）
    {
        std::string captured;
        std::string errors;
        auto logger = async_logger<"step05b_bg_boom">() | MinimalPattern {} |
                      CaptureSink {captured};
        logger.set_error_handler([&](std::string_view msg) { errors.append(msg); });
        g_boom_throw.store(true, std::memory_order_relaxed);
        LOG_INFO(logger, "{}", BoomValue {3});
        logger.flush();
        g_boom_throw.store(false, std::memory_order_relaxed);
        LOG_INFO(logger, "{}", BoomValue {4});
        logger.flush();
        const bool ok = captured == expected_minimal_line("boom") && !errors.empty();
        std::printf("BEHAVIOR check=exception_background mode=%s output_bytes=%zu ok=%d\n",
                    mode_letter(),
                    captured.size(),
                    ok ? 1 : 0);
    }
}

void behavior_matrix(const PayloadSet& data, const char* dump_path)
{
    MatrixSummary summary;
    verify_pattern_matrix<MinimalPattern>(0, data, summary);
    verify_pattern_matrix<DefaultPattern>(1, data, summary);
    verify_pattern_matrix<FullPattern>(2, data, summary);
    std::printf("BEHAVIOR check=matrix mode=%s cases=%zu bytes=%zu checksum=%016llx ok=%d\n",
                mode_letter(),
                summary.cases,
                summary.bytes,
                static_cast<unsigned long long>(summary.checksum),
                summary.ok ? 1 : 0);

    behavior_snapshot_and_truncation(data);
    behavior_exception_and_formatter(data);

    if (dump_path != nullptr)
    {
        std::FILE* f = std::fopen(dump_path, "wb");
        if (f != nullptr)
        {
            std::string captured;
            auto logger = async_logger<"step05b_dump">() | ManualPump{} | MinimalPattern {} |
                          CaptureSink {captured};
            for (const auto p : kAllPayloads)
            {
                const std::string_view sv =
                    p == Payload::Int ? std::string_view {"value 7"}
                    : p == Payload::IntDouble ? std::string_view {"value 7 1.25"}
                                              : data.sv(p);
                LOG_INFO(logger, "{}", sv);
            }
            logger.flush();
            std::fwrite(captured.data(), 1, captured.size(), f);
            std::fclose(f);
        }
    }
}

// ============================================================
// 冷启动分配探测（ManualPump，单线程，隔离框架分配）
// ============================================================
void emit_cold_warm(auto& logger, Payload pl, const PayloadSet& data)
{
    (void)data;
    switch (pl)
    {
        case Payload::Int: LOG_INFO(logger, "value {}", 0); break;
        case Payload::IntDouble: LOG_INFO(logger, "value {} {}", 0, 1.0); break;
        default: LOG_INFO(logger, "{}", std::string_view {"a"}); break;
    }
}

void emit_cold_target(auto& logger, Payload pl, const PayloadSet& data)
{
    switch (pl)
    {
        case Payload::Int: LOG_INFO(logger, "value {}", 12345); break;
        case Payload::IntDouble: LOG_INFO(logger, "value {} {}", 12345, 1.25); break;
        default: LOG_INFO(logger, "{}", data.sv(pl)); break;
    }
}

void measure_cold_alloc_one(Payload p, const PayloadSet& data)
{
    std::atomic<std::uint64_t> count {0};
    auto logger = async_logger<"step05b_cold">() | ManualPump{} | MinimalPattern {} |
                  CountingSink {count};
    logger.ensure_materialized();

    // 第一条消息：含框架首次物化/线程上下文创建 + 格式化路径冷启动
    g_allocations.store(0, std::memory_order_relaxed);
    g_count_allocations.store(true, std::memory_order_release);
    emit_cold_warm(logger, p, data);
    logger.flush();
    g_count_allocations.store(false, std::memory_order_release);
    const auto warm_allocs =
        static_cast<std::uint64_t>(g_allocations.load(std::memory_order_relaxed));

    // 第二条消息：框架已热，只测目标 payload 的格式化容量增长
    g_allocations.store(0, std::memory_order_relaxed);
    g_count_allocations.store(true, std::memory_order_release);
    emit_cold_target(logger, p, data);
    logger.flush();
    g_count_allocations.store(false, std::memory_order_release);
    const auto target_allocs =
        static_cast<std::uint64_t>(g_allocations.load(std::memory_order_relaxed));

    const bool ok = count.load(std::memory_order_relaxed) == 2;
    std::printf("COLDALLOC mode=%s variant=%d payload=%s warm_allocs=%llu "
                "target_allocs=%llu delivered_ok=%d\n",
                mode_letter(),
                kMode,
                payload_name(p),
                static_cast<unsigned long long>(warm_allocs),
                static_cast<unsigned long long>(target_allocs),
                ok ? 1 : 0);
}

void run_cold_alloc_section(const PayloadSet& data)
{
    // 先在一个一次性线程里初始化进程级静态对象，避免把第一次全局初始化计入每个 payload。
    {
        std::thread warmup(
            [&]
            {
                std::atomic<std::uint64_t> count {0};
                auto logger = async_logger<"step05b_cold">() | ManualPump{} |
                              MinimalPattern {} | CountingSink {count};
                logger.ensure_materialized();
                emit_cold_warm(logger, Payload::Int, data);
                logger.flush();
            });
        warmup.join();
    }

    // 每个 payload 使用新线程：thread_local 格式化缓冲/增长缓冲从零创建，
    // 线程退出时析构，避免不同 payload 复用同一 TLS 容量。
    for (const auto p : kAllPayloads)
    {
        std::thread worker([&, p] { measure_cold_alloc_one(p, data); });
        worker.join();
    }
}

void run_multi_dispatch(int pid,
                        int threads,
                        Payload pl,
                        const PayloadSet& data,
                        int messages,
                        int rounds,
                        int e2e_rounds)
{
    switch (pid)
    {
        case 0:
            run_multi_pattern<MinimalPattern>(
                threads, pid, pl, data, messages, rounds, e2e_rounds);
            break;
        case 1:
            run_multi_pattern<DefaultPattern>(
                threads, pid, pl, data, messages, rounds, e2e_rounds);
            break;
        case 2:
            run_multi_pattern<FullPattern>(
                threads, pid, pl, data, messages, rounds, e2e_rounds);
            break;
    }
}

} // namespace

int main(int argc, char** argv)
{
    std::string section = "all";
    int messages = 10000;
    int rounds = 7;
    int e2e_rounds = 21;
    std::string file_path = "/tmp/ink_log_step05b_bench.log";
    std::string dump_path;

    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--section" && i + 1 < argc) { section = argv[++i]; }
        else if (arg == "--messages" && i + 1 < argc) { messages = std::atoi(argv[++i]); }
        else if (arg == "--rounds" && i + 1 < argc) { rounds = std::atoi(argv[++i]); }
        else if (arg == "--e2e-rounds" && i + 1 < argc) { e2e_rounds = std::atoi(argv[++i]); }
        else if (arg == "--file" && i + 1 < argc) { file_path = argv[++i]; }
        else if (arg == "--dump" && i + 1 < argc) { dump_path = argv[++i]; }
        else if (arg == "--pin-main" && i + 1 < argc) { g_pin_main = std::atoi(argv[++i]); }
        else if (arg == "--pin-backend" && i + 1 < argc) { g_pin_backend = std::atoi(argv[++i]); }
        else
        {
            std::fprintf(stderr, "unknown argument: %s\n", arg.c_str());
            return 2;
        }
    }

    std::printf("CONFIG tool=bench_async_format mode=%s variant=%d section=%s messages=%d "
                "rounds=%d e2e_rounds=%d chunk=%zu pin_main=%d pin_backend=%d cxx=%ld "
                "compiler=%s %s\n",
                mode_letter(),
                kMode,
                section.c_str(),
                messages,
                rounds,
                e2e_rounds,
                kChunk,
                g_pin_main,
                g_pin_backend,
                static_cast<long>(__cplusplus),
                __VERSION__,
                __DATE__);

#ifdef __linux__
    if ((g_pin_main >= 0 || g_pin_backend >= 0) &&
        ::sched_getaffinity(0, sizeof(g_initial_cpuset), &g_initial_cpuset) == 0)
    {
        g_have_initial_cpuset = true;
    }
#endif
    // 让被测核从 powersave 升频，降低首个场景的启动偏差（不计入输出）。
    if (section != "behavior" && section != "coldalloc")
    {
        warmup_cpu(g_pin_main, 300);
        if (g_pin_backend >= 0 && g_pin_backend != g_pin_main)
        {
            warmup_cpu(g_pin_backend, 300);
        }
    }

    PayloadSet data;
    SinkState state;
    const bool all = section == "all";
    constexpr std::size_t kSingleCapacity = 64 * 1024 * 1024;

    if (all || section == "null")
    {
        for (int pid = 0; pid < 3; ++pid)
        {
            for (const auto pl : kAllPayloads)
            {
                run_single_dispatch<SinkKind::Null, kSingleCapacity>(
                    pid,
                    pl,
                    data,
                    state,
                    nullptr,
                    messages,
                    rounds,
                    e2e_rounds,
                    true);
            }
        }
    }

    if (all || section == "devnull")
    {
        constexpr Payload kSubset[] = {Payload::Int,
                                       Payload::IntDouble,
                                       Payload::Str10,
                                       Payload::Str256,
                                       Payload::Str1024,
                                       Payload::Str8192};
        for (int pid = 0; pid < 3; ++pid)
        {
            for (const auto pl : kSubset)
            {
                run_single_dispatch<SinkKind::DevNull, kSingleCapacity>(
                    pid,
                    pl,
                    data,
                    state,
                    nullptr,
                    messages,
                    rounds,
                    e2e_rounds,
                    false);
            }
        }
    }

    if (all || section == "file")
    {
        constexpr Payload kSubset[] = {
            Payload::Int, Payload::IntDouble, Payload::Str256, Payload::Str1024};
        for (int pid = 0; pid < 3; ++pid)
        {
            for (const auto pl : kSubset)
            {
                run_single_dispatch<SinkKind::File, kSingleCapacity>(
                    pid,
                    pl,
                    data,
                    state,
                    file_path.c_str(),
                    messages,
                    rounds,
                    e2e_rounds,
                    false);
            }
        }
    }

    if (all || section == "multi")
    {
        constexpr Payload kSubset[] = {Payload::Int, Payload::Str256, Payload::Str1024};
        constexpr int kThreads[] = {1, 2, 4, 8};
        for (const int threads : kThreads)
        {
            for (int pid = 0; pid < 3; ++pid)
            {
                for (const auto pl : kSubset)
                {
                    run_multi_dispatch(
                        pid, threads, pl, data, messages, rounds, e2e_rounds);
                }
            }
        }
    }

    if (all || section == "behavior")
    {
        behavior_matrix(data, dump_path.empty() ? nullptr : dump_path.c_str());
    }

    if (all || section == "coldalloc") { run_cold_alloc_section(data); }

    return 0;
}
