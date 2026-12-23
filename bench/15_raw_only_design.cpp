// Step 08A：raw-only 消息解码语义与性能设计验证基准。
// 说明：
// - 所有成本矩阵场景使用 LogLevel::info、MinimalPattern、相同队列容量（16MiB）、
//   相同 Block 策略、相同 flush 语义和 no-op atomic Sink（每记录一次回调、计数字节）。
// - raw-only current 与 proto_legacy_skip 使用相同的 legacy-compatible message 语义
//   （MinimalPattern header_len=6，长消息截断逐字节一致），可直接比较成本；
//   rendered-only 与 raw+rendered 的 Sink 输出字节语义不同，仅分别报告，不混为结论。
// - 64KiB 等长消息在 rendered/raw current 的同步宏路径可能触发旧 std::format 回退，
//   分配计数会如实体现（原型 bounded 路径无堆分配且保持相同截断字节）。
// - 冷启动轮与稳态 P50/P99 分开记录。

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
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../test/raw_only_prototype.hpp"

namespace
{

using namespace step04;

std::atomic<long long> g_allocations {0};
std::atomic<bool> g_record_allocations {false};
std::atomic<int> g_pattern_field_calls {0};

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

struct CountingField
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        g_pattern_field_calls.fetch_add(1, std::memory_order_relaxed);
        if (pos < ctx.buf_end) { *pos++ = '#'; }
        return pos;
    }
};

using CountingPattern = Pattern<CountingField, Literal<": ">, Message>;

// 旧 Sink concept 的 raw / rendered no-op 观测 Sink。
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
    {
        const auto line = make_rendered_line(msg);
        write_line(line, default_error_handler);
    }

    void flush(const ErrorHandler&) noexcept
    {
        if (state_ != nullptr) { state_->flushes.fetch_add(1, std::memory_order_relaxed); }
    }

private:
    DeliveryState* state_;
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

bool wait_all_delivered(std::initializer_list<DeliveryState*> states, std::uint64_t expected)
{
    for (auto* state : states)
    {
        if (!wait_delivered(*state, expected)) { return false; }
    }
    return true;
}

std::uint64_t all_bytes(std::initializer_list<DeliveryState*> states)
{
    std::uint64_t total = 0;
    for (auto* state : states) { total += state->bytes.load(std::memory_order_relaxed); }
    return total;
}

void reset_all(std::initializer_list<DeliveryState*> states)
{
    for (auto* state : states) { state->reset(); }
}

struct SizeSpec
{
    std::size_t bytes = 0;
    int messages = 0;
};

constexpr std::size_t kQueueCapacity = 16 * 1024 * 1024;
constexpr int kRounds = 7;

double elapsed_ns(Clock::time_point a, Clock::time_point b)
{ return step04::elapsed_ns(a, b); }

template <typename Fn>
double measure_allocs_per_msg(int messages, Fn&& fn)
{
    g_allocations.store(0, std::memory_order_relaxed);
    g_record_allocations.store(true, std::memory_order_release);
    fn();
    g_record_allocations.store(false, std::memory_order_release);
    return static_cast<double>(g_allocations.load(std::memory_order_relaxed)) / messages;
}

// ==========================================
// 设计原型：使用现有 AsyncLoggerCore/SPSC，但 trampoline 不做 Pattern 渲染；
// legacy-safe MinimalPattern 时从 message scratch 直接构造兼容 message（header_len 预算）。
// ==========================================
template <LogLevel Level, typename PatternType, bool NativeRaw>
struct ProtoFormatter
{
    std::string_view fmt;
    SourceLocData loc;

    std::size_t operator()(char* out, std::size_t capacity, const std::byte* var_data) const
    {
        const auto len = load_scalar<std::uint32_t>(var_data);
        const auto* data = reinterpret_cast<const char*>(var_data + sizeof(std::uint32_t));
        const std::string_view payload {data, len};
        if constexpr (NativeRaw)
        {
            (void)loc;
            return raw_only_proto::format_native_message(out, capacity, fmt, payload)
                .message.size();
        }
        else
        {
            (void)loc;
            return raw_only_proto::format_legacy_message(
                       out,
                       capacity,
                       fmt,
                       raw_only_proto::pattern_header_len<PatternType>(Level),
                       payload)
                .message.size();
        }
    }
};

template <typename SinksType, LogLevel Level, typename FormatterFunc>
std::byte* proto_raw_trampoline(FormattedMsg& msg,
                                std::byte* record,
                                AsyncLoggerCore<SinksType>& core,
                                const std::chrono::system_clock::time_point*,
                                RecordMetadataView*,
                                LogRecordView* record_view) noexcept
{
    constexpr std::size_t dispatch_fn_size = sizeof(DispatchFunction<SinksType>);
    const auto frame_size = load_scalar<std::uint32_t>(record + dispatch_fn_size);
    constexpr std::size_t base_header_size = dispatch_fn_size + sizeof(std::uint32_t);
    constexpr std::size_t formatter_offset = align_up(base_header_size, alignof(FormatterFunc));
    auto* fp = record + formatter_offset;
    auto& func = *std::launder(reinterpret_cast<FormatterFunc*>(fp));

    struct Guard
    {
        FormatterFunc* target;
        ~Guard()
        {
            if (target != nullptr) { std::destroy_at(target); }
        }
    } guard {&func};

    if (record_view != nullptr)
    {
        *record_view = LogRecordView {};
        record_view->level = Level;
        record_view->logger_name = "raw_proto";
        record_view->source = SourceLocData {std::string_view {"raw_only_design.cpp"}};
        record_view->valid = false;
    }

    try
    {
        char* out = msg.buf;
        msg.header_len = 0;
        const std::size_t body_len = func(out, sizeof(msg.buf), fp + sizeof(FormatterFunc));
        msg.total_len = static_cast<int>(body_len);
        if (record_view != nullptr)
        {
            record_view->message = std::string_view {out, body_len};
            record_view->valid = true;
        }
    }
    catch (const std::exception& e)
    {
        core.report_error(e.what());
        msg.total_len = 0;
        if (record_view != nullptr) { record_view->valid = false; }
    }
    catch (...)
    {
        core.report_error("ProtoRawLogger: unknown exception during raw formatting");
        msg.total_len = 0;
        if (record_view != nullptr) { record_view->valid = false; }
    }
    return record + frame_size;
}

template <typename PatternType = MinimalPattern, bool NativeRaw = false>
class ProtoAsyncRawLogger
{
public:
    using Sinks = SinkList<BenchRawSink>;
    using Core = AsyncLoggerCore<Sinks>;
    using DispatchFn = DispatchFunction<Sinks>;

    ProtoAsyncRawLogger(bool manual_pump, std::size_t capacity, DeliveryState* delivery)
        : core_(std::make_shared<Core>(BenchRawSink {delivery})),
          capacity_(capacity),
          manual_(manual_pump)
    {
        core_->set_shared_time_required(false);
        core_->start(typename Core::BackendConfig {.manual_pump = manual_pump});
    }

    ~ProtoAsyncRawLogger()
    {
        if (core_ != nullptr) { core_->stop(); }
    }

    ProtoAsyncRawLogger(const ProtoAsyncRawLogger&) = delete;
    ProtoAsyncRawLogger& operator=(const ProtoAsyncRawLogger&) = delete;

    template <LogLevel Level>
    void log(std::string_view fmt, std::string_view payload)
    {
        using Formatter = ProtoFormatter<Level, PatternType, NativeRaw>;
        constexpr std::size_t dispatch_fn_size = sizeof(DispatchFn);
        constexpr std::size_t header_size = dispatch_fn_size + sizeof(std::uint32_t);
        constexpr std::size_t formatter_offset = align_up(header_size, alignof(Formatter));
        constexpr std::size_t fixed_end = formatter_offset + sizeof(Formatter);
        const std::size_t variable_size = sizeof(std::uint32_t) + payload.size();
        const std::size_t total_size =
            align_up(fixed_end + variable_size, alignof(std::max_align_t));

        auto* ctx = core_->get_local_context(capacity_);
        auto& buf = ctx->ring_buf;
        std::span<std::byte> span;
        for (;;)
        {
            span = buf.write_span_spec(total_size);
            if (span.size() >= total_size) { break; }
            span = buf.write_span(total_size);
            if (span.size() >= total_size) { break; }
            buf.wait_for_space(total_size);
        }

        const auto frame_size = static_cast<std::uint32_t>(total_size);
        DispatchFn fptr = &proto_raw_trampoline<Sinks, Level, Formatter>;
        std::memcpy(span.data(), &fptr, dispatch_fn_size);
        std::memcpy(span.data() + dispatch_fn_size, &frame_size, sizeof(frame_size));
        new (span.data() + formatter_offset)
            Formatter {fmt, SourceLocData {std::string_view {"raw_only_design.cpp"}}};

        std::byte* variable_cursor = span.data() + fixed_end;
        const auto len = static_cast<std::uint32_t>(payload.size());
        std::memcpy(variable_cursor, &len, sizeof(len));
        variable_cursor += sizeof(len);
        if (len > 0) { std::memcpy(variable_cursor, payload.data(), len); }

        buf.commit(total_size);
        core_->notify();
    }

    void flush()
    {
        if (manual_)
        {
            while (core_->poll()) {}
            core_->flush_sinks_now();
        }
        else if (core_ != nullptr) { core_->flush_async(); }
    }

private:
    std::shared_ptr<Core> core_;
    std::size_t capacity_ = kQueueCapacity;
    bool manual_ = true;
};

// ==========================================
// 设计原型：同步 raw-only 跳过 Pattern（调用线程互斥区，bounded stack）。
// ==========================================
template <typename PatternType = MinimalPattern>
class ProtoSyncRawLogger
{
public:
    explicit ProtoSyncRawLogger(DeliveryState* delivery) : delivery_(delivery) {}

    template <LogLevel Level, typename... Args>
    void log(std::format_string<Args...> fmt, Args&&... args)
    {
        const std::lock_guard lk {mutex_};
        char scratch[FormattedMsg::BUFFER_SIZE];
        const auto result = raw_only_proto::format_legacy_message_format(
            scratch,
            sizeof(scratch),
            fmt,
            raw_only_proto::pattern_header_len<PatternType>(Level),
            std::forward<Args>(args)...);
        LogRecordView view {};
        view.level = Level;
        view.message = result.message;
        view.logger_name = "raw_proto_sync";
        view.source = SourceLocData {std::string_view {"raw_only_design.cpp"}};
        view.valid = true;
        static const ErrorHandler empty_handler {};
        sink_.write_record(view, empty_handler);
    }

    void flush()
    {
        const std::lock_guard lk {mutex_};
        static const ErrorHandler empty_handler {};
        sink_.flush(empty_handler);
    }

private:
    std::mutex mutex_;
    DeliveryState* delivery_;
    BenchRawSink sink_ {delivery_};
};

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
    {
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
    }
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
        const bool delivered =
            wait_all_delivered(states, static_cast<std::uint64_t>(spec.messages));
        if (!delivered) { result.ok = false; }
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

template <typename PatternType = MinimalPattern, bool NativeRaw = false>
AsyncResult run_async_proto(const SizeSpec& spec,
                            std::initializer_list<DeliveryState*> states,
                            DeliveryState* delivery)
{
    const std::string payload(spec.bytes, 'a');
    const std::string_view payload_view {payload};
    AsyncResult result;

    {
        ProtoAsyncRawLogger<PatternType, NativeRaw> manual {true, kQueueCapacity, delivery};
        auto once = [&]() -> std::pair<double, double>
        {
            reset_all(states);
            const auto t0 = Clock::now();
            for (int i = 0; i < spec.messages; ++i)
            {
                manual.template log<LogLevel::info>("{}", payload_view);
            }
            const auto t1 = Clock::now();
            const auto f0 = Clock::now();
            manual.flush();
            const auto f1 = Clock::now();
            result.ok =
                result.ok && wait_all_delivered(states, static_cast<std::uint64_t>(spec.messages));
            return {elapsed_ns(t0, t1) / spec.messages, elapsed_ns(f0, f1) / spec.messages};
        };
        const auto cold = once();
        result.cold_front_ns = cold.first;
        result.cold_drain_ns = cold.second;
        std::vector<double> fronts;
        std::vector<double> drains;
        fronts.reserve(kRounds);
        drains.reserve(kRounds);
        for (int r = 0; r < kRounds; ++r)
        {
            const auto sample = once();
            fronts.push_back(sample.first);
            drains.push_back(sample.second);
        }
        result.front = summarize(fronts);
        result.drain = summarize(drains);
        result.allocs_manual =
            measure_allocs_per_msg(spec.messages,
                                   [&]
                                   {
                                       reset_all(states);
                                       for (int i = 0; i < spec.messages; ++i)
                                       {
                                           manual.template log<LogLevel::info>("{}", payload_view);
                                       }
                                       manual.flush();
                                   });
        result.sink_bytes = all_bytes(states);
    }

    {
        ProtoAsyncRawLogger<PatternType, NativeRaw> bg {false, kQueueCapacity, delivery};
        auto once_bg = [&]() -> double
        {
            reset_all(states);
            const auto t0 = Clock::now();
            for (int i = 0; i < spec.messages; ++i)
            {
                bg.template log<LogLevel::info>("{}", payload_view);
            }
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
                for (int i = 0; i < spec.messages; ++i)
                {
                    bg.template log<LogLevel::info>("{}", payload_view);
                }
                if (!wait_all_delivered(states, static_cast<std::uint64_t>(spec.messages)))
                {
                    result.ok = false;
                }
                bg.flush();
            });
    }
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

template <typename PatternType = MinimalPattern>
SyncResult run_sync_proto(const SizeSpec& spec,
                          std::initializer_list<DeliveryState*> states,
                          DeliveryState* delivery)
{
    const std::string payload(spec.bytes, 'a');
    const std::string_view payload_view {payload};
    SyncResult result;
    ProtoSyncRawLogger<PatternType> logger {delivery};
    auto once = [&]() -> double
    {
        reset_all(states);
        const auto t0 = Clock::now();
        for (int i = 0; i < spec.messages; ++i)
        {
            logger.template log<LogLevel::info>("{}", payload_view);
        }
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
    result.allocs =
        measure_allocs_per_msg(spec.messages,
                               [&]
                               {
                                   reset_all(states);
                                   for (int i = 0; i < spec.messages; ++i)
                                   {
                                       logger.template log<LogLevel::info>("{}", payload_view);
                                   }
                                   logger.flush();
                               });
    result.sink_bytes = all_bytes(states);
    return result;
}

void print_async(const char* kind, const char* api, const SizeSpec& spec, const AsyncResult& r)
{
    std::printf("%s api=%s bytes=%zu messages=%d rounds=%d capacity=%zu "
                "cold_front_ns=%.2f cold_drain_ns=%.2f cold_e2e_ns=%.2f "
                "front_p50_ns=%.2f front_p99_ns=%.2f "
                "drain_p50_ns=%.2f drain_p99_ns=%.2f "
                "e2e_p50_ns=%.2f e2e_p99_ns=%.2f "
                "allocs_manual=%.4f allocs_e2e=%.4f sink_bytes_per_msg=%.2f "
                "delivered_ok=%d\n",
                kind,
                api,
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

void print_sync(const char* kind, const char* api, const SizeSpec& spec, const SyncResult& r)
{
    std::printf("SYNC kind=%s api=%s bytes=%zu messages=%d rounds=%d capacity=%zu "
                "cold_ns=%.2f p50_ns=%.2f p99_ns=%.2f allocs_per_msg=%.4f "
                "sink_bytes_per_msg=%.2f delivered_ok=%d\n",
                kind,
                api,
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
    std::string sizes_filter;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--run" && i + 1 < argc) { run_id = std::atoi(argv[++i]); }
        else if (arg == "--sizes" && i + 1 < argc) { sizes_filter = argv[++i]; }
    }
    std::printf("CONFIG tool=bench_raw_only_design run=%d rounds=%d capacity=%zu "
                "level=info pattern=minimal policy=block flush=manual_or_ticket "
                "cxx=%ld compiler=%s\n",
                run_id,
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
        // 1) async rendered-only（当前生产路径）
        {
            DeliveryState rendered;
            const auto r =
                run_async_current<MinimalPattern,
                                  SinkList<BenchRenderedSink>,
                                  "raw_design_rendered_m",
                                  "raw_design_rendered_b">(spec,
                                                           {&rendered},
                                                           BenchRenderedSink {&rendered});
            print_async("ASYNC kind=RENDERED", "current", spec, r);
        }
        // 2) async raw-only（当前生产路径：仍执行完整 Pattern）
        {
            DeliveryState raw;
            const auto r = run_async_current<MinimalPattern,
                                             SinkList<BenchRawSink>,
                                             "raw_design_raw_m",
                                             "raw_design_raw_b">(spec, {&raw}, BenchRawSink {&raw});
            print_async("ASYNC kind=RAW_ONLY", "current", spec, r);
        }
        // 3) async raw-only（设计原型：跳过 Pattern，legacy-compatible message）
        {
            DeliveryState raw;
            const auto r = run_async_proto<MinimalPattern, false>(spec, {&raw}, &raw);
            print_async("ASYNC kind=RAW_ONLY", "proto_legacy_skip", spec, r);
        }
        // 4) async raw + rendered 混合（当前生产路径：一次解码 + 一次 Pattern）
        {
            DeliveryState raw;
            DeliveryState rendered;
            const auto r = run_async_current<MinimalPattern,
                                             SinkList<BenchRawSink, BenchRenderedSink>,
                                             "raw_design_mixed_m",
                                             "raw_design_mixed_b">(spec,
                                                                   {&raw, &rendered},
                                                                   BenchRawSink {&raw},
                                                                   BenchRenderedSink {&rendered});
            print_async("ASYNC kind=RAW_PLUS_RENDERED", "current", spec, r);
        }
        // 5) sync rendered-only（当前生产路径）
        {
            DeliveryState rendered;
            const auto r =
                run_sync_current<MinimalPattern,
                                 SinkList<BenchRenderedSink>,
                                 "raw_design_sync_rendered">(spec,
                                                             {&rendered},
                                                             BenchRenderedSink {&rendered});
            print_sync("RENDERED", "current", spec, r);
        }
        // 6) sync raw-only（当前生产路径：仍执行完整 Pattern）
        {
            DeliveryState raw;
            const auto r =
                run_sync_current<MinimalPattern, SinkList<BenchRawSink>, "raw_design_sync_raw">(
                    spec,
                    {&raw},
                    BenchRawSink {&raw});
            print_sync("RAW_ONLY", "current", spec, r);
        }
        // 7) sync raw-only（设计原型：跳过 Pattern，legacy-compatible message）
        {
            DeliveryState raw;
            const auto r = run_sync_proto<MinimalPattern>(spec, {&raw}, &raw);
            print_sync("RAW_ONLY", "proto_legacy_skip", spec, r);
        }
    }

    // Pattern 调用次数/场记：当前路径每次消息执行 Pattern（自定义 Field 每次调用）；
    // 原型的 legacy-safe/native skip 路径不调用 format_pattern（0 次）。
    {
        constexpr int N = 100;
        const std::string payload(128, 'p');
        const std::string_view view {payload};
        DeliveryState state;
        g_pattern_field_calls.store(0, std::memory_order_relaxed);
        {
            auto logger = async_logger<"raw_design_count_raw">() | ManualPump {} |
                          CountingPattern {} | BenchRawSink {&state};
            for (int i = 0; i < N; ++i) { LOG_INFO(logger, "{}", view); }
            logger.flush();
        }
        const auto current_raw_calls = g_pattern_field_calls.load(std::memory_order_relaxed);
        g_pattern_field_calls.store(0, std::memory_order_relaxed);
        {
            ProtoAsyncRawLogger<CountingPattern, true> proto {true, kQueueCapacity, &state};
            for (int i = 0; i < N; ++i) { proto.log<LogLevel::info>("{}", view); }
            proto.flush();
        }
        const auto proto_native_calls = g_pattern_field_calls.load(std::memory_order_relaxed);
        g_pattern_field_calls.store(0, std::memory_order_relaxed);
        {
            auto logger = async_logger<"raw_design_count_mixed">() | ManualPump {} |
                          CountingPattern {} | BenchRawSink {&state} | BenchRenderedSink {&state};
            for (int i = 0; i < N; ++i) { LOG_INFO(logger, "{}", view); }
            logger.flush();
        }
        const auto mixed_calls = g_pattern_field_calls.load(std::memory_order_relaxed);
        std::printf("PATTERN_COUNT messages=%d scenario=raw_current field_calls=%llu "
                    "scenario=raw_proto_native_skip field_calls=%llu "
                    "scenario=raw_plus_rendered_current field_calls=%llu "
                    "(proto_legacy_skip MinimalPattern structural_pattern_calls=0)\n",
                    N,
                    static_cast<unsigned long long>(current_raw_calls),
                    static_cast<unsigned long long>(proto_native_calls),
                    static_cast<unsigned long long>(mixed_calls));
    }
    return 0;
}
