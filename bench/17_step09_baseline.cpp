// Step 09：发布前最终性能基线。
// 覆盖 sync old/public、async old/public rendered/raw/mixed、ManualPump front/drain/flush、
// Null/Memory/FILE*/Json legacy/Json event/Rotating Sink、单/多 Sink、单 Runtime 多 Logger、
// 128B/1KiB/8KiB/64KiB、冷启动/稳态、分配、sync 与 stop/teardown、线程/Logger 创建成本。
// 输出语义不同的 Sink 分模块列示，不与 Null/Memory 直接当作同一输出工作量比较。

#include "step04_bench_common.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <new>
#include <string>
#include <string_view>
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

struct DeliveryState
{
    std::atomic<std::uint64_t> delivered {0};
    std::atomic<std::uint64_t> bytes {0};
    std::atomic<std::uint64_t> flushes {0};
    std::atomic<std::uint64_t> syncs {0};

    void reset()
    {
        delivered.store(0, std::memory_order_relaxed);
        bytes.store(0, std::memory_order_relaxed);
        flushes.store(0, std::memory_order_relaxed);
        syncs.store(0, std::memory_order_relaxed);
    }
};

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

template <typename Fn>
double measure_allocs_per_op(int ops, Fn&& fn)
{
    g_allocations.store(0, std::memory_order_relaxed);
    g_record_allocations.store(true, std::memory_order_release);
    fn();
    g_record_allocations.store(false, std::memory_order_release);
    return static_cast<double>(g_allocations.load(std::memory_order_relaxed)) / ops;
}

// ===== Sink 类型 =====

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

class NullRuntimeSink final : public ink_log::RuntimeSink
{
public:
    NullRuntimeSink(DeliveryState* state, SinkRequirements req) : state_(state), req_(req) {}

    [[nodiscard]] SinkRequirements requirements() const noexcept override { return req_; }

    void write_record(const LogRecordView& record, const ErrorHandler&) override
    {
        if (state_ == nullptr) { return; }
        state_->delivered.fetch_add(1, std::memory_order_release);
        state_->bytes.fetch_add(record.message.size(), std::memory_order_relaxed);
    }

    void write_line(const RenderedLine& line, const ErrorHandler&) override
    {
        if (state_ == nullptr) { return; }
        state_->delivered.fetch_add(1, std::memory_order_release);
        state_->bytes.fetch_add(line.size, std::memory_order_relaxed);
    }

    void flush(const ErrorHandler&) override
    {
        if (state_ != nullptr) { state_->flushes.fetch_add(1, std::memory_order_relaxed); }
    }

    void sync(const ErrorHandler&) override
    {
        if (state_ != nullptr) { state_->syncs.fetch_add(1, std::memory_order_relaxed); }
    }

private:
    DeliveryState* state_;
    SinkRequirements req_;
};

struct MemoryBuffer
{
    std::vector<char> data;
    std::size_t offset = 0;

    explicit MemoryBuffer(std::size_t capacity) : data(capacity) {}
};

class MemoryRuntimeSink final : public ink_log::RuntimeSink
{
public:
    MemoryRuntimeSink(DeliveryState* state, std::shared_ptr<MemoryBuffer> buffer)
        : state_(state), buffer_(std::move(buffer))
    {}

    [[nodiscard]] SinkRequirements requirements() const noexcept override { return rendered_req(); }

    void write_record(const LogRecordView& record, const ErrorHandler&) override
    { write_bytes(record.message); }

    void write_line(const RenderedLine& line, const ErrorHandler&) override
    { write_bytes(line.view()); }

    void flush(const ErrorHandler&) override
    {
        if (state_ != nullptr) { state_->flushes.fetch_add(1, std::memory_order_relaxed); }
    }

    void sync(const ErrorHandler&) override
    {
        if (state_ != nullptr) { state_->syncs.fetch_add(1, std::memory_order_relaxed); }
    }

private:
    void write_bytes(std::string_view text)
    {
        if (buffer_->data.empty()) { return; }
        const std::size_t cap = buffer_->data.size();
        std::size_t pos = buffer_->offset % cap;
        std::size_t remaining = text.size();
        const char* src = text.data();
        while (remaining > 0)
        {
            const std::size_t chunk = std::min(remaining, cap - pos);
            std::memcpy(buffer_->data.data() + pos, src, chunk);
            pos = (pos + chunk) % cap;
            src += chunk;
            remaining -= chunk;
        }
        buffer_->offset = pos;
        if (state_ != nullptr)
        {
            state_->delivered.fetch_add(1, std::memory_order_release);
            state_->bytes.fetch_add(text.size(), std::memory_order_relaxed);
        }
    }

    DeliveryState* state_;
    std::shared_ptr<MemoryBuffer> buffer_;
};

// 计数代理：delegate 实际 public 工厂创建的真实 RuntimeSink（FileSink/JsonSink/
// RotatingFileSink）；仅用于基准交付计数/字节统计，每次写出多一次轻量虚转发。
class CountingProxySink final : public ink_log::RuntimeSink
{
public:
    CountingProxySink(std::shared_ptr<ink_log::RuntimeSink> inner, DeliveryState* state)
        : inner_(std::move(inner)), state_(state)
    {}

    [[nodiscard]] SinkRequirements requirements() const noexcept override
    { return inner_->requirements(); }

    void write_record(const LogRecordView& record, const ErrorHandler& h) override
    {
        inner_->write_record(record, h);
        if (state_ != nullptr)
        {
            state_->delivered.fetch_add(1, std::memory_order_release);
            state_->bytes.fetch_add(record.message.size(), std::memory_order_relaxed);
        }
    }

    void write_line(const RenderedLine& line, const ErrorHandler& h) override
    {
        inner_->write_line(line, h);
        if (state_ != nullptr)
        {
            state_->delivered.fetch_add(1, std::memory_order_release);
            state_->bytes.fetch_add(line.size, std::memory_order_relaxed);
        }
    }

    void flush(const ErrorHandler& h) override
    {
        inner_->flush(h);
        if (state_ != nullptr) { state_->flushes.fetch_add(1, std::memory_order_relaxed); }
    }

    void sync(const ErrorHandler& h) override
    {
        inner_->sync(h);
        if (state_ != nullptr) { state_->syncs.fetch_add(1, std::memory_order_relaxed); }
    }

private:
    std::shared_ptr<ink_log::RuntimeSink> inner_;
    DeliveryState* state_;
};

class OldNullRenderedSink
{
public:
    explicit OldNullRenderedSink(DeliveryState* state = nullptr) : state_(state) {}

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

    void sync(const ErrorHandler&) noexcept
    {
        if (state_ != nullptr) { state_->syncs.fetch_add(1, std::memory_order_relaxed); }
    }

private:
    DeliveryState* state_;
};

class OldNullRawSink
{
public:
    explicit OldNullRawSink(DeliveryState* state = nullptr) : state_(state) {}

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
    void sync(const ErrorHandler&) noexcept
    {
        if (state_ != nullptr) { state_->syncs.fetch_add(1, std::memory_order_relaxed); }
    }

private:
    DeliveryState* state_;
};

} // namespace

template <>
struct SinkRequirementsTrait<OldNullRenderedSink>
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

template <>
struct SinkRequirementsTrait<OldNullRawSink>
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

namespace
{

struct AsyncResult
{
    double cold_front_ns = 0;
    double cold_drain_ns = 0;
    double cold_bg_e2e_ns = 0;
    Summary front;
    Summary manual_drain;
    Summary manual_flush;
    Summary bg_e2e;
    Summary bg_drain;
    Summary flush;
    double manual_sync_us = 0;
    double bg_sync_us = 0;
    double teardown_ms = 0;
    double allocs_manual = 0;
    double allocs_bg = 0;
    std::uint64_t sink_bytes = 0;
    bool ok = true;
};

template <typename LoggerT>
void log_n(LoggerT& logger, int n, const std::string_view payload)
{
    for (int i = 0; i < n; ++i) { LOG_INFO(logger, "{}", payload); }
}

// ==========================================
// 旧 API async（直接 AsyncLogger + NullSink，ManualPump/后台两阶段）
// ==========================================
template <typename SinkType>
AsyncResult run_old_async(const SizeSpec& spec, DeliveryState* state)
{
    const std::string payload(spec.bytes, 'a');
    const std::string_view payload_view {payload};
    using ManualLogger = AsyncLogger<MinimalPattern,
                                     SinkList<SinkType>,
                                     "s09_old_manual",
                                     kQueueCapacity,
                                     QueueFullPolicy::Block>;
    using BgLogger = AsyncLogger<MinimalPattern,
                                 SinkList<SinkType>,
                                 "s09_old_bg",
                                 kQueueCapacity,
                                 QueueFullPolicy::Block>;
    AsyncResult result;

    {
        std::unique_ptr<ManualLogger> logger;
        logger = std::make_unique<ManualLogger>(typename ManualLogger::ManualPumpTag {},
                                                SinkType {state});
        auto once = [&]() -> std::tuple<double, double, double>
        {
            state->reset();
            const auto t0 = Clock::now();
            log_n(*logger, spec.messages, payload_view);
            const auto t1 = Clock::now();
            const auto d0 = Clock::now();
            while (logger->poll()) {}
            const auto d1 = Clock::now();
            const auto f0 = Clock::now();
            logger->flush();
            const auto f1 = Clock::now();
            result.ok =
                result.ok && wait_delivered(*state, static_cast<std::uint64_t>(spec.messages));
            result.sink_bytes = state->bytes.load(std::memory_order_relaxed);
            return {elapsed_ns(t0, t1) / spec.messages,
                    elapsed_ns(d0, d1) / spec.messages,
                    elapsed_ns(f0, f1) / 1e3};
        };
        const auto cold = once();
        result.cold_front_ns = std::get<0>(cold);
        result.cold_drain_ns = std::get<1>(cold);
        std::vector<double> fronts;
        std::vector<double> drains;
        std::vector<double> manual_flush_us;
        for (int r = 0; r < kRounds; ++r)
        {
            const auto s = once();
            fronts.push_back(std::get<0>(s));
            drains.push_back(std::get<1>(s));
            manual_flush_us.push_back(std::get<2>(s));
        }
        result.front = summarize(fronts);
        result.manual_drain = summarize(drains);
        result.manual_flush = summarize(manual_flush_us);
        result.allocs_manual =
            measure_allocs_per_msg(spec.messages,
                                   [&]
                                   {
                                       state->reset();
                                       log_n(*logger, spec.messages, payload_view);
                                       while (logger->poll()) {}
                                       logger->flush();
                                   });
        state->reset();
        const auto s0 = Clock::now();
        logger->flush();
        result.manual_sync_us = elapsed_ns(s0, Clock::now()) / 1e3;
        const auto td0 = Clock::now();
        logger.reset();
        result.teardown_ms = elapsed_ns(td0, Clock::now()) / 1e6;
    }

    {
        std::unique_ptr<BgLogger> bg;
        bg = std::make_unique<BgLogger>(SinkType {state});
        auto once = [&]() -> std::tuple<double, double, double>
        {
            state->reset();
            const auto t0 = Clock::now();
            log_n(*bg, spec.messages, payload_view);
            const auto t1 = Clock::now();
            result.ok =
                result.ok && wait_delivered(*state, static_cast<std::uint64_t>(spec.messages));
            const auto d1 = Clock::now();
            const auto f0 = Clock::now();
            bg->flush();
            const auto f1 = Clock::now();
            result.sink_bytes = state->bytes.load(std::memory_order_relaxed);
            return {elapsed_ns(t0, d1) / spec.messages,
                    elapsed_ns(t1, d1) / 1e3,
                    elapsed_ns(f0, f1) / 1e3};
        };
        const auto cold = once();
        result.cold_bg_e2e_ns = std::get<0>(cold);
        std::vector<double> e2e;
        std::vector<double> drain_us;
        std::vector<double> flush_us;
        for (int r = 0; r < kRounds; ++r)
        {
            const auto s = once();
            e2e.push_back(std::get<0>(s));
            drain_us.push_back(std::get<1>(s));
            flush_us.push_back(std::get<2>(s));
        }
        result.bg_e2e = summarize(e2e);
        result.bg_drain = summarize(drain_us);
        result.flush = summarize(flush_us);
        result.allocs_bg = measure_allocs_per_msg(spec.messages,
                                                  [&]
                                                  {
                                                      state->reset();
                                                      log_n(*bg, spec.messages, payload_view);
                                                      bg->flush();
                                                  });
        state->reset();
        const auto s0 = Clock::now();
        bg->flush();
        result.bg_sync_us = elapsed_ns(s0, Clock::now()) / 1e3;
        const auto td0 = Clock::now();
        bg.reset();
        result.teardown_ms += elapsed_ns(td0, Clock::now()) / 1e6;
    }
    return result;
}

// ==========================================
// 公开 Runtime async（N=1/2 SinkConfig；ManualPump 与后台两阶段；真实 Sink 工厂）
// ==========================================
template <std::size_t N, typename Factory>
AsyncResult run_public_async(const SizeSpec& spec,
                             std::array<DeliveryState*, N> states,
                             Factory make_configs)
{
    static_assert(N == 1 || N == 2);
    const std::string payload(spec.bytes, 'a');
    const std::string_view payload_view {payload};
    AsyncResult result;

    auto make_logger =
        [&](bool manual) -> std::pair<std::unique_ptr<ink_log::Runtime>, ink_log::Logger>
    {
        ink_log::AsyncOptions opts;
        opts.queue_capacity = kQueueCapacity;
        opts.overflow = ink_log::Overflow::block;
        opts.pattern = ink_log::PatternPreset::minimal_pattern;
        opts.manual_pump = manual;
        auto configs = make_configs();
        std::unique_ptr<ink_log::Runtime> runtime;
        if constexpr (N == 1)
        {
            runtime = std::unique_ptr<ink_log::Runtime>(new ink_log::Runtime(opts, {configs[0]}));
        }
        else
        {
            runtime =
                std::unique_ptr<ink_log::Runtime>(new ink_log::Runtime(opts,
                                                                       {configs[0], configs[1]}));
        }
        auto logger = runtime->async_logger("step09");
        return {std::move(runtime), std::move(logger)};
    };
    auto reset_states = [&]()
    {
        for (auto* s : states) { s->reset(); }
    };
    auto wait_all = [&]() -> bool
    {
        const auto expected = static_cast<std::uint64_t>(spec.messages);
        for (auto* s : states)
        {
            if (!wait_delivered(*s, expected)) { return false; }
        }
        return true;
    };
    auto bytes_sum = [&]() -> std::uint64_t
    {
        std::uint64_t total = 0;
        for (auto* s : states) { total += s->bytes.load(std::memory_order_relaxed); }
        return total;
    };

    // ManualPump：front submit、后端 drain（poll+flush）与 flush/sync 区分。
    {
        auto [runtime, logger] = make_logger(true);
        auto once = [&]() -> std::tuple<double, double, double>
        {
            reset_states();
            const auto t0 = Clock::now();
            for (int i = 0; i < spec.messages; ++i) { LOG_INFO(logger, "{}", payload_view); }
            const auto t1 = Clock::now();
            const auto d0 = Clock::now();
            while (logger.poll()) {}
            const auto d1 = Clock::now();
            const auto f0 = Clock::now();
            logger.flush();
            const auto f1 = Clock::now();
            result.ok = result.ok && wait_all();
            result.sink_bytes = bytes_sum();
            return {elapsed_ns(t0, t1) / spec.messages,
                    elapsed_ns(d0, d1) / spec.messages,
                    elapsed_ns(f0, f1) / 1e3};
        };
        const auto cold = once();
        result.cold_front_ns = std::get<0>(cold);
        result.cold_drain_ns = std::get<1>(cold);
        std::vector<double> fronts;
        std::vector<double> drains;
        std::vector<double> manual_flush_us;
        for (int r = 0; r < kRounds; ++r)
        {
            const auto s = once();
            fronts.push_back(std::get<0>(s));
            drains.push_back(std::get<1>(s));
            manual_flush_us.push_back(std::get<2>(s));
        }
        result.front = summarize(fronts);
        result.manual_drain = summarize(drains);
        result.manual_flush = summarize(manual_flush_us);
        result.allocs_manual = measure_allocs_per_msg(spec.messages,
                                                      [&]
                                                      {
                                                          reset_states();
                                                          for (int i = 0; i < spec.messages; ++i)
                                                          {
                                                              LOG_INFO(logger, "{}", payload_view);
                                                          }
                                                          while (logger.poll()) {}
                                                          logger.flush();
                                                      });
        reset_states();
        const auto s0 = Clock::now();
        logger.sync();
        result.manual_sync_us = elapsed_ns(s0, Clock::now()) / 1e3;
        const auto td0 = Clock::now();
        logger = ink_log::Logger {};
        runtime.reset();
        result.teardown_ms = elapsed_ns(td0, Clock::now()) / 1e6;
    }

    // 后台 Runtime：front 提交 + 等待交付/flush（e2e）与 flush/sync/teardown。
    {
        auto [runtime, logger] = make_logger(false);
        auto once = [&]() -> std::tuple<double, double, double>
        {
            reset_states();
            const auto t0 = Clock::now();
            for (int i = 0; i < spec.messages; ++i) { LOG_INFO(logger, "{}", payload_view); }
            const auto t1 = Clock::now();
            result.ok = result.ok && wait_all();
            const auto d1 = Clock::now();
            const auto f0 = Clock::now();
            logger.flush();
            const auto f1 = Clock::now();
            result.sink_bytes = bytes_sum();
            return {elapsed_ns(t0, d1) / spec.messages,
                    elapsed_ns(t1, d1) / 1e3,
                    elapsed_ns(f0, f1) / 1e3};
        };
        const auto cold = once();
        result.cold_bg_e2e_ns = std::get<0>(cold);
        std::vector<double> e2e;
        std::vector<double> drain_us;
        std::vector<double> flush_us;
        for (int r = 0; r < kRounds; ++r)
        {
            const auto s = once();
            e2e.push_back(std::get<0>(s));
            drain_us.push_back(std::get<1>(s));
            flush_us.push_back(std::get<2>(s));
        }
        result.bg_e2e = summarize(e2e);
        result.bg_drain = summarize(drain_us);
        result.flush = summarize(flush_us);
        result.allocs_bg = measure_allocs_per_msg(spec.messages,
                                                  [&]
                                                  {
                                                      reset_states();
                                                      for (int i = 0; i < spec.messages; ++i)
                                                      {
                                                          LOG_INFO(logger, "{}", payload_view);
                                                      }
                                                      logger.flush();
                                                      wait_all();
                                                  });
        reset_states();
        const auto s0 = Clock::now();
        logger.sync();
        result.bg_sync_us = elapsed_ns(s0, Clock::now()) / 1e3;
        const auto td0 = Clock::now();
        logger = ink_log::Logger {};
        runtime.reset();
        result.teardown_ms += elapsed_ns(td0, Clock::now()) / 1e6;
    }
    return result;
}

struct SyncResult
{
    double cold_ns = 0;
    Summary total;
    Summary flush;
    double sync_us = 0;
    double teardown_ms = 0;
    double allocs = 0;
    std::uint64_t sink_bytes = 0;
    bool ok = true;
};

template <typename LoggerT>
SyncResult run_sync_impl(const SizeSpec& spec, DeliveryState* state, LoggerT& logger)
{
    const std::string payload(spec.bytes, 'a');
    const std::string_view payload_view {payload};
    SyncResult result;
    auto once = [&]() -> std::pair<double, double>
    {
        state->reset();
        const auto t0 = Clock::now();
        log_n(logger, spec.messages, payload_view);
        const auto t1 = Clock::now();
        const auto f0 = Clock::now();
        logger.flush();
        const auto f1 = Clock::now();
        result.ok = result.ok && wait_delivered(*state, static_cast<std::uint64_t>(spec.messages));
        result.sink_bytes = state->bytes.load(std::memory_order_relaxed);
        return {elapsed_ns(t0, t1) / spec.messages, elapsed_ns(f0, f1) / 1e3};
    };
    const auto cold = once();
    result.cold_ns = cold.first;
    std::vector<double> samples;
    std::vector<double> flush_us;
    for (int r = 0; r < kRounds; ++r)
    {
        const auto s = once();
        samples.push_back(s.first);
        flush_us.push_back(s.second);
    }
    result.total = summarize(samples);
    result.flush = summarize(flush_us);
    result.allocs = measure_allocs_per_msg(spec.messages,
                                           [&]
                                           {
                                               state->reset();
                                               log_n(logger, spec.messages, payload_view);
                                               logger.flush();
                                           });
    const auto s0 = Clock::now();
    logger.sync();
    result.sync_us = elapsed_ns(s0, Clock::now()) / 1e3;
    return result;
}

template <typename SinkType>
SyncResult run_old_sync(const SizeSpec& spec, DeliveryState* state)
{
    using LoggerT =
        SyncLogger<MinimalPattern, SinkList<SinkType>, ThreadSafe::True, "s09_sync_old">;
    auto logger = std::make_unique<LoggerT>(SinkType {state});
    auto result = run_sync_impl(spec, state, *logger);
    const auto td0 = Clock::now();
    logger.reset();
    result.teardown_ms = elapsed_ns(td0, Clock::now()) / 1e6;
    return result;
}

template <typename Factory>
SyncResult run_public_sync(const SizeSpec& spec, DeliveryState* state, Factory make_config)
{
    ink_log::SyncOptions opts;
    opts.pattern = ink_log::PatternPreset::minimal_pattern;
    auto logger =
        std::make_unique<ink_log::Logger>(ink_log::sync("step09_sync", {make_config()}, opts));
    auto result = run_sync_impl(spec, state, *logger);
    const auto td0 = Clock::now();
    logger.reset();
    result.teardown_ms = elapsed_ns(td0, Clock::now()) / 1e6;
    return result;
}

void print_async(const char* kind, const char* api, const SizeSpec& spec, const AsyncResult& r)
{
    std::printf("ASYNC kind=%s api=%s bytes=%zu messages=%d rounds=%d capacity=%zu "
                "cold_front_ns=%.2f cold_drain_ns=%.2f cold_bg_e2e_ns=%.2f "
                "front_p50=%.2f front_p99=%.2f manual_drain_p50=%.2f "
                "manual_flush_p50_us=%.2f bg_e2e_p50=%.2f bg_e2e_p99=%.2f "
                "bg_drain_p50_us=%.2f bg_flush_p50_us=%.2f "
                "manual_sync_us=%.2f bg_sync_us=%.2f teardown_ms=%.3f "
                "allocs_manual=%.4f allocs_bg=%.4f sink_input_bytes_per_msg=%.2f "
                "delivered_ok=%d\n",
                kind,
                api,
                spec.bytes,
                spec.messages,
                kRounds,
                kQueueCapacity,
                r.cold_front_ns,
                r.cold_drain_ns,
                r.cold_bg_e2e_ns,
                r.front.p50,
                r.front.p99,
                r.manual_drain.p50,
                r.manual_flush.p50,
                r.bg_e2e.p50,
                r.bg_e2e.p99,
                r.bg_drain.p50,
                r.flush.p50,
                r.manual_sync_us,
                r.bg_sync_us,
                r.teardown_ms,
                r.allocs_manual,
                r.allocs_bg,
                static_cast<double>(r.sink_bytes) / spec.messages,
                r.ok ? 1 : 0);
}

void print_sync(const char* kind, const char* api, const SizeSpec& spec, const SyncResult& r)
{
    std::printf("SYNC kind=%s api=%s bytes=%zu messages=%d rounds=%d capacity=%zu "
                "cold_ns=%.2f p50_ns=%.2f p99_ns=%.2f flush_p50_us=%.2f sync_us=%.2f "
                "teardown_ms=%.3f allocs_per_msg=%.4f sink_input_bytes_per_msg=%.2f "
                "delivered_ok=%d\n",
                kind,
                api,
                spec.bytes,
                spec.messages,
                kRounds,
                kQueueCapacity,
                r.cold_ns,
                r.total.p50,
                r.total.p99,
                r.flush.p50,
                r.sync_us,
                r.teardown_ms,
                r.allocs,
                static_cast<double>(r.sink_bytes) / spec.messages,
                r.ok ? 1 : 0);
}

std::string make_temp_root(int run_id)
{
#ifdef __unix__
    const long pid = static_cast<long>(::getpid());
#else
    const long pid = 0;
#endif
    return std::string {"/tmp/ink_log_step09_"} + std::to_string(pid) + "_run" +
           std::to_string(run_id);
}

ink_log::SinkConfig make_null_rendered_config(DeliveryState* state)
{ return ink_log::runtime_sink(std::make_shared<NullRuntimeSink>(state, rendered_req())); }

ink_log::SinkConfig make_null_raw_config(DeliveryState* state)
{ return ink_log::runtime_sink(std::make_shared<NullRuntimeSink>(state, raw_req())); }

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
    int run_id = 1;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--run" && i + 1 < argc) { run_id = std::atoi(argv[++i]); }
    }
    const std::string temp_root = make_temp_root(run_id);
    std::error_code ec;
    std::filesystem::remove_all(temp_root, ec);
    std::filesystem::create_directories(temp_root, ec);

    std::printf("CONFIG tool=bench_step09_baseline run=%d rounds=%d capacity=%zu "
                "level=info pattern=minimal policy=block cxx=%ld compiler=%s\n",
                run_id,
                kRounds,
                kQueueCapacity,
                static_cast<long>(__cplusplus),
                __VERSION__);

    const std::vector<SizeSpec> specs {
        {  128, 5000},
        { 1024, 1000},
        { 8192,  100},
        {65536,   20}
    };

    for (const auto& spec : specs)
    {
        // 1) Sync old/public null sink
        {
            DeliveryState state;
            print_sync("NULL", "old", spec, run_old_sync<OldNullRenderedSink>(spec, &state));
        }
        {
            DeliveryState state;
            print_sync("NULL",
                       "public",
                       spec,
                       run_public_sync(spec,
                                       &state,
                                       [&] { return make_null_rendered_config(&state); }));
        }

        // 2) Async old null raw/rendered
        {
            DeliveryState state;
            print_async("RAW_ONLY", "old", spec, run_old_async<OldNullRawSink>(spec, &state));
        }
        {
            DeliveryState state;
            print_async("RENDERED", "old", spec, run_old_async<OldNullRenderedSink>(spec, &state));
        }

        // 3) Async public null raw/rendered/mixed
        {
            DeliveryState state;
            print_async("RENDERED",
                        "public",
                        spec,
                        run_public_async<1>(spec,
                                            {&state},
                                            [&]
                                            {
                                                return std::array<ink_log::SinkConfig, 1> {
                                                    make_null_rendered_config(&state)};
                                            }));
        }
        {
            DeliveryState state;
            print_async("RAW_ONLY",
                        "public",
                        spec,
                        run_public_async<1>(spec,
                                            {&state},
                                            [&]
                                            {
                                                return std::array<ink_log::SinkConfig, 1> {
                                                    make_null_raw_config(&state)};
                                            }));
        }
        {
            DeliveryState raw;
            DeliveryState rendered;
            print_async("RAW_PLUS_RENDERED",
                        "public",
                        spec,
                        run_public_async<2>(spec,
                                            {&raw, &rendered},
                                            [&]
                                            {
                                                return std::array<ink_log::SinkConfig, 2> {
                                                    make_null_raw_config(&raw),
                                                    make_null_rendered_config(&rendered)};
                                            }));
        }

        // 4) Public Sink matrix (Memory, FILE*, Json legacy/event, Rotating)
        {
            DeliveryState state;
            auto buffer = std::make_shared<MemoryBuffer>(4 * 1024 * 1024);
            print_async("MEMORY",
                        "public",
                        spec,
                        run_public_async<1>(
                            spec,
                            {&state},
                            [&]
                            {
                                return std::array<ink_log::SinkConfig, 1> {ink_log::runtime_sink(
                                    std::make_shared<MemoryRuntimeSink>(&state, buffer))};
                            }));
        }

        // 每个文件类场景独立临时子目录，config 工厂每阶段创建新的真实 Sink。
        const auto file_scenarios =
            std::vector<std::string> {"file", "json_legacy", "json_event", "rotating"};
        for (const auto& scenario : file_scenarios)
        {
            const auto dir = temp_root + "/" + scenario + "_" + std::to_string(spec.bytes);
            std::filesystem::remove_all(dir, ec);
            std::filesystem::create_directories(dir, ec);
            int phase = 0;
            DeliveryState state;
            auto make_proxied = [&](ink_log::SinkConfig cfg)
            {
                auto inner = cfg.sink();
                return ink_log::runtime_sink(std::make_shared<CountingProxySink>(std::move(inner),
                                                                                 &state));
            };
            auto factory = [&]()
            {
                const std::string path = dir + "/" + scenario + "_" + std::to_string(phase++);
                if (scenario == "file")
                {
                    return std::array<ink_log::SinkConfig, 1> {
                        make_proxied(ink_log::file(path.c_str(), FileSink::Mode::Trunc))};
                }
                if (scenario == "json_legacy")
                {
                    return std::array<ink_log::SinkConfig, 1> {
                        make_proxied(ink_log::json(path.c_str(), JsonSink::Mode::Trunc))};
                }
                if (scenario == "json_event")
                {
                    return std::array<ink_log::SinkConfig, 1> {
                        make_proxied(ink_log::json_event(path.c_str(),
                                                         JsonEventSink::Mode::Trunc))};
                }
                RotatingFileSink::Config cfg;
                cfg.max_file_size = 0;
                cfg.max_backup_files = 0;
                cfg.flush_interval = std::chrono::hours(1);
                return std::array<ink_log::SinkConfig, 1> {
                    make_proxied(ink_log::rotating_file(path.c_str(), cfg))};
            };
            const char* kind = scenario == "file"
                                   ? "FILE"
                                   : (scenario == "json_legacy"
                                          ? "JSON_LEGACY"
                                          : (scenario == "json_event" ? "JSON_EVENT" : "ROTATING"));
            print_async(kind, "public", spec, run_public_async<1>(spec, {&state}, factory));
            std::filesystem::remove_all(dir, ec);
        }
    }

    // 5) 单 Runtime 多 Sink / 多 Logger（128B 拓扑场景，独立 Sink 实例）
    {
        const SizeSpec spec {128, 5000};
        DeliveryState a;
        DeliveryState b;
        print_async("MULTI_SINK_2X_RENDERED",
                    "public",
                    spec,
                    run_public_async<2>(spec,
                                        {&a, &b},
                                        [&]
                                        {
                                            return std::array<ink_log::SinkConfig, 2> {
                                                make_null_rendered_config(&a),
                                                make_null_rendered_config(&b)};
                                        }));
    }
    {
        const SizeSpec spec {128, 5000};
        const std::string payload(spec.bytes, 'a');
        const std::string_view payload_view {payload};
        DeliveryState state;
        ink_log::AsyncOptions opts;
        opts.queue_capacity = kQueueCapacity;
        opts.overflow = ink_log::Overflow::block;
        opts.pattern = ink_log::PatternPreset::minimal_pattern;
        ink_log::Runtime runtime(opts, {make_null_rendered_config(&state)});
        std::array<ink_log::Logger, 4> logs {runtime.async_logger("l0"),
                                             runtime.async_logger("l1"),
                                             runtime.async_logger("l2"),
                                             runtime.async_logger("l3")};
        auto once = [&]() -> std::tuple<double, double, double>
        {
            state.reset();
            const auto t0 = Clock::now();
            for (int i = 0; i < spec.messages; ++i)
            {
                LOG_INFO(logs[static_cast<std::size_t>(i) & 3u], "{}", payload_view);
            }
            const auto t1 = Clock::now();
            const bool delivered = wait_delivered(state, static_cast<std::uint64_t>(spec.messages));
            const auto d1 = Clock::now();
            const auto f0 = Clock::now();
            runtime.flush();
            const auto f1 = Clock::now();
            return {elapsed_ns(t0, t1) / spec.messages,
                    elapsed_ns(t0, d1) / spec.messages,
                    delivered ? elapsed_ns(f0, f1) / 1e3 : -1.0};
        };
        const auto cold = once();
        std::vector<double> e2e;
        std::vector<double> flush_us;
        bool ok = true;
        for (int r = 0; r < kRounds; ++r)
        {
            const auto s = once();
            e2e.push_back(std::get<1>(s));
            if (std::get<2>(s) < 0) { ok = false; }
            else
            {
                flush_us.push_back(std::get<2>(s));
            }
        }
        const auto e2e_sum = summarize(e2e);
        const auto flush_sum = summarize(flush_us);
        const double allocs = measure_allocs_per_msg(spec.messages,
                                                     [&]
                                                     {
                                                         state.reset();
                                                         once();
                                                     });
        ok = ok && state.delivered.load(std::memory_order_acquire) ==
                       static_cast<std::uint64_t>(spec.messages);
        std::printf("TOPO kind=MULTI_LOGGER api=public bytes=%zu messages=%d cold_front_ns=%.2f "
                    "cold_e2e_ns=%.2f bg_e2e_p50=%.2f bg_e2e_p99=%.2f flush_p50_us=%.2f "
                    "allocs_per_msg=%.4f delivered_ok=%d\n",
                    spec.bytes,
                    spec.messages,
                    std::get<0>(cold),
                    std::get<1>(cold),
                    e2e_sum.p50,
                    e2e_sum.p99,
                    flush_sum.p50,
                    allocs,
                    ok ? 1 : 0);
    }

    // 6) 线程 / Runtime / Logger 句柄创建与销毁成本
    auto measure_create = [&](const char* kind, int iterations, auto&& op) -> double
    {
        std::vector<double> samples;
        samples.reserve(static_cast<std::size_t>(iterations));
        double cold = 0;
        for (int i = 0; i < iterations; ++i)
        {
            const auto t0 = Clock::now();
            op();
            const auto t1 = Clock::now();
            const double v = elapsed_ns(t0, t1);
            if (i == 0) { cold = v; }
            else
            {
                samples.push_back(v);
            }
        }
        const auto sum = summarize(samples);
        const double allocs = measure_allocs_per_op(iterations,
                                                    [&]
                                                    {
                                                        for (int i = 0; i < iterations; ++i)
                                                        {
                                                            op();
                                                        }
                                                    });
        std::printf("CREATE kind=%s iterations=%d cold_ns=%.2f p50_ns=%.2f p99_ns=%.2f "
                    "allocs_per_op=%.2f\n",
                    kind,
                    iterations,
                    cold,
                    sum.p50,
                    sum.p99,
                    allocs);
        return sum.p50;
    };
    (void)measure_create("STD_THREAD",
                         64,
                         []
                         {
                             std::thread t([] {});
                             t.join();
                         });
    (void)measure_create(
        "OLD_ASYNC_LOGGER_DEFAULT",
        64,
        []
        {
            AsyncLogger<MinimalPattern, SinkList<OldNullRenderedSink>, "s09_create_old"> logger;
            (void)logger;
        });
    (void)measure_create("PUBLIC_RUNTIME_NULL",
                         64,
                         []
                         {
                             DeliveryState state;
                             ink_log::AsyncOptions opts;
                             opts.queue_capacity = 64 * 1024;
                             opts.pattern = ink_log::PatternPreset::minimal_pattern;
                             ink_log::Runtime runtime(opts, {make_null_rendered_config(&state)});
                             (void)runtime;
                         });
    {
        DeliveryState state;
        ink_log::AsyncOptions opts;
        opts.queue_capacity = 64 * 1024;
        opts.pattern = ink_log::PatternPreset::minimal_pattern;
        ink_log::Runtime runtime(opts, {make_null_rendered_config(&state)});
        (void)measure_create("PUBLIC_LOGGER_HANDLE",
                             1000,
                             [&]
                             {
                                 auto l = runtime.async_logger("l");
                                 (void)l;
                             });
    }

    std::filesystem::remove_all(temp_root, ec);
    return 0;
}
