#pragma once

#include "../log.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace step04
{

using Clock = std::chrono::steady_clock;

inline Clock::time_point now() noexcept { return Clock::now(); }

inline double elapsed_ns(Clock::time_point a, Clock::time_point b) noexcept
{
    return std::chrono::duration<double, std::nano>(b - a).count();
}

inline void cpu_relax() noexcept
{
#if defined(__x86_64__) || defined(__i386__)
    asm volatile("pause" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

struct Summary
{
    double min = 0;
    double p50 = 0;
    double p99 = 0;
    double p99_9 = 0;
    double max = 0;
    std::size_t samples = 0;
};

inline double percentile_of(const std::vector<double>& sorted, double p)
{
    if (sorted.empty()) { return 0; }
    if (p >= 1.0) { return sorted.back(); }
    const std::size_t idx = static_cast<std::size_t>(
        std::ceil(p * static_cast<double>(sorted.size()))) - 1;
    return sorted[std::min(idx, sorted.size() - 1)];
}

inline Summary summarize(std::vector<double> values)
{
    Summary out;
    out.samples = values.size();
    if (values.empty()) { return out; }
    std::ranges::sort(values);
    out.min = values.front();
    out.p50 = percentile_of(values, 0.50);
    out.p99 = percentile_of(values, 0.99);
    out.p99_9 = percentile_of(values, 0.999);
    out.max = values.back();
    return out;
}

enum class SinkKind
{
    Null,
    DevNull,
    File,
};

struct BenchSinkState
{
    std::atomic<std::uint64_t> delivered {0};
    std::atomic<std::uint64_t> flushes {0};

    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    std::atomic<bool> gate_pending {false};
    bool gate_release = false;
    bool gate_entered = false;

    void reset_counts() noexcept
    {
        delivered.store(0, std::memory_order_relaxed);
        flushes.store(0, std::memory_order_relaxed);
    }

    void prepare_gate()
    {
        std::scoped_lock lk(gate_mutex);
        gate_release = false;
        gate_entered = false;
        gate_pending.store(true, std::memory_order_release);
    }

    void release_gate()
    {
        {
            std::scoped_lock lk(gate_mutex);
            gate_release = true;
        }
        gate_cv.notify_all();
    }
};

template <SinkKind Kind>
class BenchSink
{
public:
    BenchSink() = default;

    explicit BenchSink(BenchSinkState* state, const char* file_path = nullptr) : state_(state)
    {
        if constexpr (Kind == SinkKind::DevNull)
        {
            file_ = std::fopen("/dev/null", "wb");
            if (file_ == nullptr) { throw std::runtime_error {"open /dev/null failed"}; }
        }
        else if constexpr (Kind == SinkKind::File)
        {
            if (file_path == nullptr) { throw std::runtime_error {"missing file path"}; }
            file_ = std::fopen(file_path, "wb");
            if (file_ == nullptr) { throw std::runtime_error {"open output file failed"}; }
        }
    }

    ~BenchSink()
    {
        if (file_ != nullptr) { std::fclose(file_); }
    }

    BenchSink(const BenchSink&) = delete;
    BenchSink& operator=(const BenchSink&) = delete;

    BenchSink(BenchSink&& other) noexcept
        : state_(std::exchange(other.state_, nullptr)), file_(std::exchange(other.file_, nullptr))
    {}

    BenchSink& operator=(BenchSink&& other) noexcept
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
        if (state_ == nullptr) { return; }
        if constexpr (Kind != SinkKind::Null)
        {
            write_stream_unlocked(msg.buf,
                                  1,
                                  static_cast<std::size_t>(msg.total_len),
                                  file_,
                                  handler);
        }
        state_->delivered.fetch_add(1, std::memory_order_relaxed);
    }

    BenchSinkState* state_ = nullptr;
    FILE* file_ = nullptr;
};

template <SinkKind Kind>
class GateBenchSink : public BenchSink<Kind>
{
public:
    GateBenchSink() = default;

    explicit GateBenchSink(BenchSinkState* state, const char* file_path = nullptr)
        : BenchSink<Kind>(state, file_path), state_(state)
    {}

    ~GateBenchSink()
    {
        if (state_ != nullptr)
        {
            {
                std::scoped_lock lk(state_->gate_mutex);
                state_->gate_pending.store(false, std::memory_order_release);
                state_->gate_release = true;
            }
            state_->gate_cv.notify_all();
        }
    }

    GateBenchSink(const GateBenchSink&) = delete;
    GateBenchSink& operator=(const GateBenchSink&) = delete;

    GateBenchSink(GateBenchSink&& other) noexcept
        : BenchSink<Kind>(std::move(other)), state_(std::exchange(other.state_, nullptr))
    {}

    GateBenchSink& operator=(GateBenchSink&& other) noexcept
    {
        if (this != &other)
        {
            BenchSink<Kind>::operator=(std::move(other));
            state_ = std::exchange(other.state_, nullptr);
        }
        return *this;
    }

    BenchSink<Kind>& base() noexcept { return *this; }

    void write(const FormattedMsg& msg, ErrorHandler const& handler) noexcept
    {
        if (state_ != nullptr && state_->gate_pending.load(std::memory_order_acquire))
        {
            std::unique_lock lk(state_->gate_mutex);
            if (state_->gate_pending.load(std::memory_order_relaxed))
            {
                state_->gate_entered = true;
                state_->gate_cv.notify_all();
                state_->gate_cv.wait(lk, [this] { return state_->gate_release; });
                state_->gate_pending.store(false, std::memory_order_release);
            }
        }
        BenchSink<Kind>::write(msg, handler);
    }

    template <LogLevel Level>
    void write(const FormattedMsg& msg, ErrorHandler const& handler) noexcept
    {
        write(msg, handler);
    }

private:
    BenchSinkState* state_ = nullptr;
};

inline bool wait_delivered(const BenchSinkState& state,
                           std::uint64_t expected,
                           std::chrono::seconds timeout = std::chrono::seconds(60))
{
#if defined(__x86_64__) || defined(__i386__)
    constexpr int kClockCheckMask = 0xFFFF;
#else
    constexpr int kClockCheckMask = 0x3;
#endif
    const auto deadline = now() + timeout;
    std::uint64_t spin = 0;
    while (state.delivered.load(std::memory_order_acquire) < expected)
    {
        cpu_relax();
        ++spin;
        if ((spin & kClockCheckMask) == 0 && now() > deadline) { break; }
    }
    return state.delivered.load(std::memory_order_acquire) == expected;
}

inline void print_sync_line(const char* scenario,
                            const char* sink,
                            const char* pattern,
                            int messages,
                            int rounds,
                            const Summary& cold,
                            const Summary& steady,
                            double init_ms,
                            const Summary& flush_ms,
                            double teardown_ms,
                            double allocs_per_msg,
                            bool delivered_ok)
{
    std::printf("SYNC scenario=%s sink=%s pattern=%s messages=%d rounds=%d init_ms=%.3f "
                "cold_ns=%.2f median_ns=%.2f p99_ns=%.2f max_ns=%.2f "
                "flush_p50_ms=%.4f teardown_ms=%.3f allocs_per_msg=%.4f delivered_ok=%d\n",
                scenario,
                sink,
                pattern,
                messages,
                rounds,
                init_ms,
                cold.p50,
                steady.p50,
                steady.p99,
                steady.max,
                flush_ms.p50,
                teardown_ms,
                allocs_per_msg,
                delivered_ok ? 1 : 0);
}

} // namespace step04
