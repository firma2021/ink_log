#pragma once

#include "async_core.hpp"
#include "async_format.hpp"
#include "common.hpp"
#include "dispatch_plan.hpp"
#include "format.hpp"
#include "logger_base.hpp"
#include "raw_pattern.hpp"
#include "serialize.hpp"
#include "sink_requirements.hpp"
#include "source_location.hpp"
#include "trampoline.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

// ==========================================
// AsyncLogger：异步日志器
// 镜像SPSC环形缓冲区 + 投机写入 + 每线程队列（借鉴 Quill）
// 多线程安全：每个线程写入自己的 SPSC 队列，后端线程轮询消费
// ==========================================
template <typename PatternType,
          typename SinksType = DefaultSinks,
          StringLiteral Name = "default",
          std::size_t BufferCapacity = 256 * 1024,
          QueueFullPolicy FullPolicy = QueueFullPolicy::Drop,
          bool RuntimeConfigurable = false>
class AsyncLogger : public Logger
{
    using Core = AsyncLoggerCore<SinksType>;
    using ThreadContextAlias = ThreadContext;
    using DispatchFunctionAlias = DispatchFunction<SinksType>;

public:
    static constexpr bool is_async_engine = true;
    static constexpr bool runtime_configurable = RuntimeConfigurable;
    static constexpr RecordRequirements kDispatchRequirements =
        SinkRequirementsForList<PatternType, SinksType>::value;
    static constexpr bool kWithEventTime = kDispatchRequirements.needs_producer_event_time;
    static constexpr bool kWithProducerThread = kDispatchRequirements.needs_producer_thread;
    static_assert(kRecordProducerThreadNameCapacity == ink_log::kThreadNameCapacity);

    // 默认构造：Sinks 默认初始化，后台线程模式
    AsyncLogger() : core(std::make_shared<Core>())
    {
        core->set_shared_time_required(pattern_needs_shared_time_v<PatternType>);
        core->start();
    }

    // 手动驱动模式：不创建后台线程，由调用方周期调用 poll()
    struct ManualPumpTag
    {};

    explicit AsyncLogger(ManualPumpTag) : core(std::make_shared<Core>())
    {
        core->set_shared_time_required(pattern_needs_shared_time_v<PatternType>);
        core->start(typename Core::BackendConfig {.manual_pump = true});
    }

    // 带 Sink 参数 + 手动驱动
    template <typename... Args>
    requires (sizeof...(Args) > 0) && (sizeof...(Args) == std::tuple_size_v<SinkTuple_t<SinksType>>)
    AsyncLogger(ManualPumpTag, Args&&... args)
        : core(std::make_shared<Core>(std::forward<Args>(args)...))
    {
        core->set_shared_time_required(pattern_needs_shared_time_v<PatternType>);
        core->start(typename Core::BackendConfig {.manual_pump = true});
    }

    // 传入 Sink 值初始化 Core 中的 tuple
    template <typename... Args>
    requires (sizeof...(Args) > 0) && (sizeof...(Args) == std::tuple_size_v<SinkTuple_t<SinksType>>)
    explicit AsyncLogger(Args&&... args) : core(std::make_shared<Core>(std::forward<Args>(args)...))
    {
        core->set_shared_time_required(pattern_needs_shared_time_v<PatternType>);
        core->start();
    }

    // 共享后端：注入已启动的 Core。本实例不拥有线程，也不负责停止/排空，
    // 生命周期由 SharedBackend 保证（它持有同一 shared_ptr 的更强引用语义）。
    explicit AsyncLogger(std::shared_ptr<Core> shared_core)
        : core(std::move(shared_core)), owns_core(false)
    {
        if (core != nullptr)
        {
            core->require_shared_time_if_needed(pattern_needs_shared_time_v<PatternType>);
        }
    }


    // Core 由本实例独占：Sink 可能引用调用方的缓冲区，Core 不得长于 Sink。
    // 析构顺序必须是「先排空、再停线程」：stop() 之后后端不再消费，
    // 此时队列里的消息会丢失；而先 flush 能保证已提交的消息全部写入。
    ~AsyncLogger()
    {
        if (core != nullptr && owns_core)
        {
            try
            {
                core->flush_async();
            }
            catch (...)
            {}
        }
    }

    AsyncLogger(const AsyncLogger&) = delete;
    AsyncLogger& operator=(const AsyncLogger&) = delete;

    // 移动：转移 Core 所有权，源对象不再持有 Core
    AsyncLogger(AsyncLogger&& other) noexcept
        : core(std::move(other.core)),
          owns_core(std::exchange(other.owns_core, false)),
          min_level(other.min_level.load(std::memory_order_relaxed)),
          filters(std::move(other.filters)),
          runtime_buffer_capacity_(other.runtime_buffer_capacity_),
          runtime_full_policy_(other.runtime_full_policy_)
    {}

    AsyncLogger& operator=(AsyncLogger&& other) noexcept
    {
        if (this != &other)
        {
            core = std::move(other.core);
            owns_core = std::exchange(other.owns_core, false);
            min_level.store(other.min_level.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
            filters = std::move(other.filters);
            runtime_buffer_capacity_ = other.runtime_buffer_capacity_;
            runtime_full_policy_ = other.runtime_full_policy_;
        }
        return *this;
    }

    /// 设置过滤链（应在开始日志输出前配置；过滤谓词在生产者侧、格式化之前执行）
    void set_filters(std::vector<FilterFn> new_filters) { filters = std::move(new_filters); }

    /// 级别 + 过滤链检查（格式化前、入队前）
    template <LogLevel Level>
    bool should_log(std::string_view fmt, SourceLocData loc_data) const
    {
        if (static_cast<unsigned>(Level) <
            static_cast<unsigned>(min_level.load(std::memory_order_relaxed)))
        {
            return false;
        }
        for (const FilterFn& f : filters)
        {
            if (!f(RecordInfo {Level, loc_data, fmt})) { return false; }
        }
        return true;
    }

    /// 阻塞等待后端线程消费完当前积压消息并刷新所有 Sink
    /// 保证调用线程此前的消息（含其他线程已发布的数据）已写入
    void flush()
    {
        if (core == nullptr || core->is_stopped()) { return; }
        if (!core->is_manual_pump())
        {
            core->flush_async();
            return;
        }
        // 手动驱动没有后台线程：当前线程排空并刷新 Sink
        while (core->poll()) {}
        core->flush_sinks_now();
    }

    /// 手动驱动模式：消费当前可见消息，返回是否有数据被消费。
    /// 后台线程模式下返回 false。
    bool poll()
    {
        if (core == nullptr) { return false; }
        return core->poll();
    }

    /// Step 07A：同步等待此前消息被消费、刷新用户态 Sink 缓冲并执行 Sink::sync()。
    void sync()
    {
        if (core != nullptr) { core->sync_sinks(); }
    }

    /// Step 07A：幂等停止后端线程并排空/刷新；Core::stop 本身处理并发调用。
    void stop() noexcept
    {
        if (core != nullptr)
        {
            try
            {
                core->stop();
            }
            catch (...)
            {}
        }
    }

    /// Step 07A：公开 Runtime 工厂在开始提交前配置运行时队列容量/满队列策略。
    void set_runtime_queue_config(std::size_t capacity, QueueFullPolicy policy) noexcept
    {
        if constexpr (RuntimeConfigurable)
        {
            runtime_buffer_capacity_ = capacity;
            runtime_full_policy_ = policy;
        }
        else
        {
            (void)capacity;
            (void)policy;
        }
    }

    // ==========================================
    // 无宏接口：后台格式化（与宏接口一样延迟格式化）
    // source_location 直接传递给后端线程，逐段格式化，零 heap allocation
    // 格式串和参数延迟到后端线程 vformat
    // ==========================================

    // 带格式化参数
    template <LogLevel Level, typename... Args>
    void log_impl(std::source_location loc, std::string_view fmt, Args&&... args)
    {
        if (!should_log<Level>(fmt, SourceLocData(loc))) { return; }
        // source_location 直接传递，后端逐段格式化，不再生成 std::string
        post<Level>(SourceLocData(loc), fmt, std::forward<Args>(args)...);
    }

    // 纯文本（无格式化参数）
    template <LogLevel Level>
    void log_impl(std::source_location loc, std::string_view msg)
    {
        if (!should_log<Level>(msg, SourceLocData(loc))) { return; }
        // source_location 直接传递，后端逐段格式化
        post_formatted<Level>(SourceLocData(loc), std::string(msg));
    }

    // ==========================================
    // 宏接口入口：延迟格式化
    // loc_data 来自 static constexpr LocText<N>，预格式化 string_view
    // 统一宏 log_dispatch 对异步引擎直接转发原始 fmt+args，检查在此完成
    // ==========================================
    template <LogLevel Level, typename... Args>
    void impl(SourceLocData loc_data, std::string_view fmt_str, Args&&... args)
    {
        if (!should_log<Level>(fmt_str, loc_data)) { return; }
        post<Level>(loc_data, fmt_str, std::forward<Args>(args)...);
    }

    void set_level(LogLevel lvl) noexcept { min_level.store(lvl, std::memory_order_relaxed); }

    /// 设置自动刷新阈值：>= threshold 的日志写入后立即 flush（在后端线程执行）。
    /// std::nullopt 表示关闭。
    void set_flush_on(std::optional<LogLevel> threshold) noexcept { core->set_flush_on(threshold); }

    /// 设置按条数刷新：每消费满 count 条 flush 一次。0 表示关闭。
    void set_flush_every(std::size_t count) noexcept { core->set_flush_every(count); }

    /// 设置错误处理回调（转发到 Core 的后端线程）
    void set_error_handler(ErrorHandler handler) { core->set_error_handler(std::move(handler)); }

    // Step 06C-1：生产者事件元数据仅在编译期需求计划启用时采集/写入。
    static std::chrono::system_clock::time_point capture_producer_event_time() noexcept
    {
#ifdef INK_LOG_ASYNC_TEST_HOOKS
        ink_log_test_hook::invoke(ink_log_test_hook::on_producer_event_time_collect);
#endif
        return std::chrono::system_clock::now();
    }

    static void snapshot_producer_thread_name(
        char (&buffer)[kRecordProducerThreadNameCapacity]) noexcept
    {
        std::memset(buffer, 0, kRecordProducerThreadNameCapacity);
        const auto name = ink_log::thread_name();
        const auto n =
            std::min(name.size(), static_cast<std::size_t>(kRecordProducerThreadNameCapacity - 1));
        if (n > 0) { std::memcpy(buffer, name.data(), n); }
    }

private:
    // 变长参数的 (数据指针, 长度)。提前扫描一次（const char* 只调用一次 strlen），
    // 同时用于帧大小计算与变长区写入，避免双重扫描。
    struct StringSpan
    {
        const char* data = nullptr;
        std::uint32_t size = 0;
    };

    ThreadContextAlias* get_thread_ctx()
    {
        if constexpr (RuntimeConfigurable)
        {
            return core->get_local_context(runtime_buffer_capacity_);
        }
        else
        {
            return core->get_local_context(BufferCapacity);
        }
    }

    // 统一处理永远无法提交的帧：Block 抛出明确长度异常，Drop 计入可观察丢弃。
    void reject_frame(ThreadContextAlias* ctx, std::string_view reason) const
    {
        if constexpr (RuntimeConfigurable)
        {
            if (runtime_full_policy_ == QueueFullPolicy::Block)
            {
                throw std::length_error {std::format("AsyncLogger: {}", reason)};
            }
            ctx->dropped_count.fetch_add(1, std::memory_order_relaxed);
        }
        else if constexpr (FullPolicy == QueueFullPolicy::Block)
        {
            throw std::length_error {std::format("AsyncLogger: {}", reason)};
        }
        else
        {
            ctx->dropped_count.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // 获取至少 total_size 字节的连续写入区间；回绕阻塞重试与 Drop 丢弃策略统一在此处理。
    std::span<std::byte> acquire_write_span(ThreadContextAlias* ctx, std::size_t total_size)
    {
        auto& buf = ctx->ring_buf;
        for (;;)
        {
            auto span = buf.write_span_spec(total_size);
            if (span.size() >= total_size) { return span; }

            span = buf.write_span(total_size);
            if (span.size() >= total_size) { return span; }

            if constexpr (RuntimeConfigurable)
            {
                if (runtime_full_policy_ == QueueFullPolicy::Block)
                {
                    buf.wait_for_space(total_size);
                    continue;
                }
                ctx->dropped_count.fetch_add(1, std::memory_order_relaxed);
                return {};
            }
            else if constexpr (FullPolicy == QueueFullPolicy::Block)
            {
                buf.wait_for_space(total_size);
                continue;
            }
            else
            {
                ctx->dropped_count.fetch_add(1, std::memory_order_relaxed);
                return {};
            }
        }
    }

    // 统一热路径：将日志记录序列化写入 SPSC 环形缓冲区
    // 宏路径：loc_data.is_preformatted() → 直接 memcpy 编译期常量
    // 无宏路径：loc_data 含 source_location → 后端逐段格式化，零 heap allocation
    // 1. 构造 lambda 捕获格式化参数（非字符串直接拷贝，字符串写入变长区）
    // 2. 投机获取可写 span（先估算空间，不足则精确计算）
    // 3. 按帧布局写入: [DispatchFunction][frame_size][padding][lambda][variable_length_data]
    // 4. commit 发布写入，通知消费者
    template <LogLevel Level, typename... Args>
    void post(SourceLocData loc_data, std::string_view fmt_str, Args&&... args)
    {
        using MetadataLayout = FrameMetadataLayout<kWithEventTime, kWithProducerThread>;
        constexpr bool has_metadata = kWithEventTime || kWithProducerThread;
        std::chrono::system_clock::time_point producer_event_time {};
        std::uint64_t producer_thread_id = 0;
        char producer_thread_name[kRecordProducerThreadNameCapacity] {};
        if constexpr (kWithEventTime) { producer_event_time = capture_producer_event_time(); }
        if constexpr (kWithProducerThread)
        {
            producer_thread_id = thread_numeric_id();
            snapshot_producer_thread_name(producer_thread_name);
        }

        // 捕获策略：字符串类参数只捕获占位（内容已写入变长区），
        // 其余类型按值捕获。这样 std::string 左值不会触发堆分配。
        auto lambda = [loc_data, fmt_str, ... caps = capture_arg<Args>(std::forward<Args>(args))](
                          char* out,
                          const std::byte* variable_length_data,
                          std::string_view logger_name,
                          PatternType,
                          int& header_len,
                          const std::chrono::system_clock::time_point* shared_time,
                          SourceLocData& source_out,
                          const RuntimeDispatchFlags& runtime_flags) mutable -> char*
        {
            if constexpr (sink_list_uses_raw_record_v<SinksType>) { source_out = loc_data; }
            [[maybe_unused]] const std::byte* variable_length_position = variable_length_data;
            // 花括号初始化列表保证从左到右求值 [dcl.init.list]，
            // 确保 variable_length_position 按写入顺序推进
            std::tuple all_args {restore_arg<Args>(variable_length_position, caps)...};

            return std::apply(
                [&](auto&... a) -> char*
                {
                    constexpr bool kCompileRawOnlyPatternSkip =
                        ink_log_detail::raw_pattern_legacy_skip_available_v<PatternType, Level> &&
                        !SinkListRequirementsTrait<SinksType>::value.needs_rendered_text &&
                        sink_list_uses_raw_record_v<SinksType>;
                    constexpr bool kRuntimeRawOnlySkipCandidate =
                        SinkListRuntimePlanAware<SinksType>::value &&
                        ink_log_detail::raw_pattern_legacy_skip_available_v<PatternType, Level> &&
                        sink_list_uses_raw_record_v<SinksType>;
                    auto write_legacy_raw_skip = [&]() -> char*
                    {
                        // Step 08B-1：legacy-safe raw-only 跳过 format_pattern；
                        // 直接写入消费端 FormattedMsg 缓冲，消息视图在 dispatch 期间有效。
                        ink_log_detail::BoundedCharOutput skip_out {out, FormattedMsg::BUFFER_SIZE};
                        const auto skip_result =
                            std::vformat_to(skip_out, fmt_str, std::make_format_args(a...));
                        const auto body = ink_log_detail::legacy_raw_message_in_place(
                            out,
                            FormattedMsg::BUFFER_SIZE,
                            static_cast<std::size_t>(skip_result.total),
                            ink_log_detail::raw_pattern_header_len<PatternType>(Level));
                        return out + body.size;
                    };
                    if constexpr (kCompileRawOnlyPatternSkip) { return write_legacy_raw_skip(); }
                    else
                    {
                        if constexpr (kRuntimeRawOnlySkipCandidate)
                        {
                            if (runtime_flags.allow_legacy_raw_only_skip)
                            {
                                return write_legacy_raw_skip();
                            }
                        }
#if INK_LOG_ASYNC_FORMAT_MODE == 0
                        // 复用 thread_local 缓冲：格式化到 string 再整体拷贝进 Pattern。
                        // Step 05B 审计基线（保留为对照）。
                        thread_local std::string msg_buf;
                        msg_buf.clear();
                        std::vformat_to(std::back_inserter(msg_buf),
                                        fmt_str,
                                        std::make_format_args(a...));
                        FormatContext ctx {out,
                                           out + FormattedMsg::BUFFER_SIZE - 1,
                                           Level,
                                           level_name(Level),
                                           msg_buf,
                                           loc_data,
                                           logger_name,
                                           header_len,
                                           shared_time};
                        return format_pattern(out, ctx, PatternType {});
#elif INK_LOG_ASYNC_FORMAT_MODE == 1
                        // 实验 B：复用 thread_local std::string，并预留初始容量。
                        thread_local std::string msg_buf;
                        if (msg_buf.capacity() < 4096) { msg_buf.reserve(4096); }
                        msg_buf.clear();
                        std::vformat_to(std::back_inserter(msg_buf),
                                        fmt_str,
                                        std::make_format_args(a...));
                        FormatContext ctx {out,
                                           out + FormattedMsg::BUFFER_SIZE - 1,
                                           Level,
                                           level_name(Level),
                                           msg_buf,
                                           loc_data,
                                           logger_name,
                                           header_len,
                                           shared_time};
                        return format_pattern(out, ctx, PatternType {});
#elif INK_LOG_ASYNC_FORMAT_MODE == 2
                        // 实验 C：有界连续输出迭代器，直接写入栈上 1024B 缓冲；
                        // 超出部分只计数不写入，视图按 min(total, 1024) 截取。
                        // 仅内置 Pattern 字段安全；自定义 Field 可能读取 ctx.msg，回退到完整路径。
                        if constexpr (ink_log_detail::bounded_pattern_safe_v<PatternType>)
                        {
                            char msg_buf[FormattedMsg::BUFFER_SIZE];
                            ink_log_detail::BoundedCharOutput msg_out {msg_buf, sizeof(msg_buf)};
                            const auto msg_result =
                                std::vformat_to(msg_out, fmt_str, std::make_format_args(a...));
                            const auto stored = msg_result.total < sizeof(msg_buf)
                                                    ? msg_result.total
                                                    : sizeof(msg_buf);
                            FormatContext ctx {out,
                                               out + FormattedMsg::BUFFER_SIZE - 1,
                                               Level,
                                               level_name(Level),
                                               std::string_view(msg_buf, stored),
                                               loc_data,
                                               logger_name,
                                               header_len,
                                               shared_time};
                            return format_pattern(out, ctx, PatternType {});
                        }
                        else
                        {
                            thread_local std::string msg_buf;
                            msg_buf.clear();
                            std::vformat_to(std::back_inserter(msg_buf),
                                            fmt_str,
                                            std::make_format_args(a...));
                            FormatContext ctx {out,
                                               out + FormattedMsg::BUFFER_SIZE - 1,
                                               Level,
                                               level_name(Level),
                                               msg_buf,
                                               loc_data,
                                               logger_name,
                                               header_len,
                                               shared_time};
                            return format_pattern(out, ctx, PatternType {});
                        }
#elif INK_LOG_ASYNC_FORMAT_MODE == 3
                        // 实验 D：单次格式化增长缓冲（1024B 起步，2 倍增长，上限 1 MiB）。
                        thread_local ink_log_detail::GrowingTlsBuffer msg_buf;
                        msg_buf.reset();
                        std::vformat_to(ink_log_detail::GrowingOutputIterator {&msg_buf},
                                        fmt_str,
                                        std::make_format_args(a...));
                        FormatContext ctx {out,
                                           out + FormattedMsg::BUFFER_SIZE - 1,
                                           Level,
                                           level_name(Level),
                                           msg_buf.view(),
                                           loc_data,
                                           logger_name,
                                           header_len,
                                           shared_time};
                        return format_pattern(out, ctx, PatternType {});
#elif INK_LOG_ASYNC_FORMAT_MODE == 4
                        // 实验 E：直接写入最终 FormattedMsg 缓冲；仅适用于
                        // Message 唯一且位于末尾的内置 Pattern，其余回退到有界缓冲。
                        if constexpr (ink_log_detail::direct_pattern_compatible_v<PatternType>)
                        {
                            FormatContext ctx {out,
                                               out + FormattedMsg::BUFFER_SIZE - 1,
                                               Level,
                                               level_name(Level),
                                               std::string_view {},
                                               loc_data,
                                               logger_name,
                                               header_len,
                                               shared_time};
                            return ink_log_detail::DirectPatternFormatter<PatternType>::format(
                                out,
                                ctx,
                                fmt_str,
                                std::make_format_args(a...));
                        }
                        else
                        {
                            char msg_buf[FormattedMsg::BUFFER_SIZE];
                            ink_log_detail::BoundedCharOutput msg_out {msg_buf, sizeof(msg_buf)};
                            const auto msg_result =
                                std::vformat_to(msg_out, fmt_str, std::make_format_args(a...));
                            const auto stored = msg_result.total < sizeof(msg_buf)
                                                    ? msg_result.total
                                                    : sizeof(msg_buf);
                            FormatContext ctx {out,
                                               out + FormattedMsg::BUFFER_SIZE - 1,
                                               Level,
                                               level_name(Level),
                                               std::string_view(msg_buf, stored),
                                               loc_data,
                                               logger_name,
                                               header_len,
                                               shared_time};
                            return format_pattern(out, ctx, PatternType {});
                        }
#else
    #error "unknown INK_LOG_ASYNC_FORMAT_MODE"
#endif
                    }
                },
                all_args);
        };

        using FormatterFunc = decltype(lambda);

        constexpr std::size_t dispatch_fn_size = sizeof(DispatchFunctionAlias);
        constexpr std::size_t header_size = dispatch_fn_size + sizeof(std::uint32_t);
        constexpr std::size_t metadata_offset = align_up(header_size, alignof(std::uint64_t));
        constexpr std::size_t func_offset =
            has_metadata ? align_up(metadata_offset + MetadataLayout::size, alignof(FormatterFunc))
                         : align_up(header_size, alignof(FormatterFunc));
        constexpr std::size_t fixed_end = func_offset + sizeof(FormatterFunc);

        // 字符串参数只扫描一次长度（const char* 的 strlen），随后同时用于
        // 帧大小计算与变长区写入，避免重复扫描；span 不拥有数据，仅在本次
        // post 调用内有效。
        std::array<StringSpan, sizeof...(Args)> string_spans {to_string_span(args)...};
        std::size_t variable_length_size = 0;
        const bool length_ok =
            calc_variable_length_size<Args...>(variable_length_size, string_spans);
        std::size_t total_size = 0;
        const bool frame_ok =
            length_ok && compute_frame_size(fixed_end, variable_length_size, total_size);

        ThreadContextAlias* ctx = get_thread_ctx();
        if (!frame_ok) [[unlikely]]
        {
            reject_frame(ctx, "frame size overflow or exceeds uint32_t range");
            return;
        }
        if (total_size > ctx->ring_buf.capacity()) [[unlikely]]
        {
            reject_frame(ctx, "frame size exceeds buffer capacity");
            return;
        }

        auto frame_size = static_cast<std::uint32_t>(total_size);

        auto span = acquire_write_span(ctx, total_size);
        if (span.size() < total_size) [[unlikely]] { return; }

        DispatchFunctionAlias fptr = &trampoline<SinksType,
                                                 PatternType,
                                                 Level,
                                                 Name,
                                                 FormatterFunc,
                                                 kWithEventTime,
                                                 kWithProducerThread>;
        std::memcpy(span.data(), &fptr, dispatch_fn_size);

        std::memcpy(span.data() + dispatch_fn_size, &frame_size, sizeof(frame_size));
        if constexpr (has_metadata)
        {
            if constexpr (kWithEventTime)
            {
                std::memcpy(span.data() + metadata_offset,
                            &producer_event_time,
                            sizeof(producer_event_time));
            }
            if constexpr (kWithProducerThread)
            {
                std::memcpy(span.data() + metadata_offset +
                                MetadataLayout::producer_thread_id_offset,
                            &producer_thread_id,
                            sizeof(producer_thread_id));
                std::memcpy(span.data() + metadata_offset +
                                MetadataLayout::producer_thread_name_offset,
                            producer_thread_name,
                            kRecordProducerThreadNameCapacity);
            }
        }

        new (span.data() + func_offset) FormatterFunc(std::move(lambda));

        if constexpr ((needs_variable_length_storage<Args>() || ...))
        {
            std::byte* variable_length_cursor = span.data() + fixed_end;
            write_variable_length<Args...>(variable_length_cursor, string_spans);
        }

        ctx->ring_buf.commit(total_size);
        core->notify();
    }

    // 无宏接口专用：投递已格式化纯文本消息
    // lambda 直接使用已格式化的 msg，后端无需再次 vformat；
    // loc_data 仅用于 source_location 等记录来源信息（该入口本身持有 msg 字符串）
    template <LogLevel Level>
    void post_formatted(SourceLocData loc_data, std::string msg)
    {
        using MetadataLayout = FrameMetadataLayout<kWithEventTime, kWithProducerThread>;
        constexpr bool has_metadata = kWithEventTime || kWithProducerThread;
        std::chrono::system_clock::time_point producer_event_time {};
        std::uint64_t producer_thread_id = 0;
        char producer_thread_name[kRecordProducerThreadNameCapacity] {};
        if constexpr (kWithEventTime) { producer_event_time = capture_producer_event_time(); }
        if constexpr (kWithProducerThread)
        {
            producer_thread_id = thread_numeric_id();
            snapshot_producer_thread_name(producer_thread_name);
        }

        auto lambda = [loc_data,
                       msg =
                           std::move(msg)](char* out,
                                           [[maybe_unused]] const std::byte* variable_length_data,
                                           std::string_view logger_name,
                                           PatternType,
                                           int& header_len,
                                           const std::chrono::system_clock::time_point* shared_time,
                                           SourceLocData& source_out,
                                           [[maybe_unused]] const RuntimeDispatchFlags& runtime_flags)
            -> char*
        {
            if constexpr (sink_list_uses_raw_record_v<SinksType>) { source_out = loc_data; }
            FormatContext ctx {out,
                               out + FormattedMsg::BUFFER_SIZE - 1,
                               Level,
                               level_name(Level),
                               msg,
                               loc_data,
                               logger_name,
                               header_len,
                               shared_time};
            return format_pattern(out, ctx, PatternType {});
        };

        using FormatterFunc = decltype(lambda);

        constexpr std::size_t dispatch_fn_size = sizeof(DispatchFunctionAlias);
        constexpr std::size_t header_size = dispatch_fn_size + sizeof(std::uint32_t);
        constexpr std::size_t metadata_offset = align_up(header_size, alignof(std::uint64_t));
        constexpr std::size_t func_offset =
            has_metadata ? align_up(metadata_offset + MetadataLayout::size, alignof(FormatterFunc))
                         : align_up(header_size, alignof(FormatterFunc));
        constexpr std::size_t fixed_end = func_offset + sizeof(FormatterFunc);

        std::size_t total_size = 0;
        const bool frame_ok = compute_frame_size(fixed_end, 0, total_size);

        ThreadContextAlias* ctx = get_thread_ctx();
        if (!frame_ok) [[unlikely]]
        {
            reject_frame(ctx, "frame size overflow or exceeds uint32_t range");
            return;
        }
        if (total_size > ctx->ring_buf.capacity()) [[unlikely]]
        {
            reject_frame(ctx, "frame size exceeds buffer capacity");
            return;
        }

        auto frame_size = static_cast<std::uint32_t>(total_size);

        auto span = acquire_write_span(ctx, total_size);
        if (span.size() < total_size) [[unlikely]] { return; }

        DispatchFunctionAlias fptr = &trampoline<SinksType,
                                                 PatternType,
                                                 Level,
                                                 Name,
                                                 FormatterFunc,
                                                 kWithEventTime,
                                                 kWithProducerThread>;
        std::memcpy(span.data(), &fptr, dispatch_fn_size);
        std::memcpy(span.data() + dispatch_fn_size, &frame_size, sizeof(frame_size));
        if constexpr (has_metadata)
        {
            if constexpr (kWithEventTime)
            {
                std::memcpy(span.data() + metadata_offset,
                            &producer_event_time,
                            sizeof(producer_event_time));
            }
            if constexpr (kWithProducerThread)
            {
                std::memcpy(span.data() + metadata_offset +
                                MetadataLayout::producer_thread_id_offset,
                            &producer_thread_id,
                            sizeof(producer_thread_id));
                std::memcpy(span.data() + metadata_offset +
                                MetadataLayout::producer_thread_name_offset,
                            producer_thread_name,
                            kRecordProducerThreadNameCapacity);
            }
        }
        new (span.data() + func_offset) FormatterFunc(std::move(lambda));

        ctx->ring_buf.commit(total_size);
        core->notify();
    }
    // const char* / string_view / string：从变长区读取字符串内容，返回 string_view
    // 非字符串类型：直接返回 lambda 捕获的副本
    // 注意：返回 string_view 是安全的，因为 trampoline 在 consume 之前完成格式化
    // 变长区数据在 consume 之前始终有效（借鉴 quill 的设计）
    //
    // 三类字符串参数在变长区里的编码完全相同（[uint32_t len][char data...]），
    // 所以恢复逻辑合并为一个分支，避免三段重复的 if constexpr。
    template <typename T>
    static constexpr bool uses_variable_length_storage_v =
        std::is_same_v<std::decay_t<T>, const char*> || std::is_same_v<std::decay_t<T>, char*> ||
        std::is_same_v<std::decay_t<T>, std::string_view> ||
        std::is_same_v<std::decay_t<T>, std::string>;

    template <typename OrigType, typename CapturedType>
    static auto restore_arg(const std::byte*& variable_length_position, CapturedType& captured)
    {
        if constexpr (uses_variable_length_storage_v<OrigType>)
        {
            const auto len = load_scalar<std::uint32_t>(variable_length_position);
            variable_length_position += sizeof(len);
            std::string_view sv(reinterpret_cast<const char*>(variable_length_position), len);
            variable_length_position += len;
            return sv; // string_view 安全：格式化在 consume 之前完成
        }
        else
        {
            (void)variable_length_position;
            return captured;
        }
    }

    // 计算变长数据大小；任何累加溢出都返回 false，避免回绕成小尺寸。
    // 注意：const char* / char* / string_view / std::string 的内容都写入变长区，
    // 捕获里只保留 StringPlaceholder，避免 std::string 左值捕获产生额外堆分配。
    template <typename... Args>
    static bool calc_variable_length_size(
        std::size_t& total,
        const std::array<StringSpan, sizeof...(Args)>& spans) noexcept
    {
        total = 0;
        bool ok = true;
        [&]<std::size_t... I>(std::index_sequence<I...>)
        {
            ((ok = ok && (needs_variable_length_storage<Args>()
                              ? add_checked_length(total, sizeof(std::uint32_t) + spans[I].size)
                              : true)),
             ...);
        }(std::index_sequence_for<Args...> {});
        return ok;
    }

    static bool add_checked_length(std::size_t& total, std::size_t part) noexcept
    {
        if (part > std::numeric_limits<std::size_t>::max() - total) { return false; }
        total += part;
        return true;
    }

    // 计算对齐后的帧大小，并确保可窄化为 uint32_t 帧长字段。
    static bool compute_frame_size(std::size_t fixed_end,
                                   std::size_t variable_size,
                                   std::size_t& total_size) noexcept
    {
        constexpr std::size_t frame_alignment = alignof(std::max_align_t);
        if (variable_size > std::numeric_limits<std::size_t>::max() - fixed_end) { return false; }
        const std::size_t unaligned = fixed_end + variable_size;
        if (unaligned > std::numeric_limits<std::size_t>::max() - (frame_alignment - 1))
        {
            return false;
        }
        total_size = align_up(unaligned, frame_alignment);
        return total_size <= std::numeric_limits<std::uint32_t>::max();
    }

    // 判断类型是否需要写入变长区
    //
    // 三种字符串都写入变长区：
    //   - const char* / string_view：内容本来就在外部，必须拷贝
    //   - std::string：若捕获进 lambda，左值参数会被拷贝构造一次（堆分配），
    //     开销约为写入变长区的 2.5 倍；统一走变长区可消除这次分配。
    template <typename T>
    static constexpr bool needs_variable_length_storage()
    { return uses_variable_length_storage_v<T>; }

    // 字符串类参数只捕获占位符：真实内容在变长区，捕获副本纯属浪费。
    struct StringPlaceholder
    {};

    template <typename T>
    static auto capture_arg(T&& value)
    {
        if constexpr (needs_variable_length_storage<T>()) { return StringPlaceholder {}; }
        else
        {
            return std::decay_t<T>(std::forward<T>(value));
        }
    }

    template <typename T>
    static StringSpan to_string_span(T&& value) noexcept
    {
        using DecayedType = std::decay_t<T>;
        if constexpr (std::is_same_v<DecayedType, std::string_view>)
        {
            return {value.data(), clamp_length(value.size())};
        }
        else if constexpr (std::is_same_v<DecayedType, const char*> ||
                           std::is_same_v<DecayedType, char*>)
        {
            if (value == nullptr) { return {}; }
            return {value, clamp_length(std::strlen(value))};
        }
        else if constexpr (std::is_same_v<DecayedType, std::string>)
        {
            return {value.data(), clamp_length(value.size())};
        }
        else
        {
            return {};
        }
    }

    static constexpr std::uint32_t clamp_length(std::size_t len) noexcept
    {
        return static_cast<std::uint32_t>(
            std::min(len, static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max() - 1)));
    }

    template <bool Stored>
    static void write_string_span(std::byte*& cur, const StringSpan& span) noexcept
    {
        if constexpr (Stored)
        {
            std::memcpy(cur, &span.size, sizeof(span.size));
            cur += sizeof(span.size);
            if (span.size != 0) { std::memcpy(cur, span.data, span.size); }
            cur += span.size;
        }
    }

    // 写入变长数据（复用预扫描的 StringSpan，不再重复 strlen）
    template <typename... Args>
    static void write_variable_length(std::byte*& cur,
                                      const std::array<StringSpan, sizeof...(Args)>& spans) noexcept
    {
        [&]<std::size_t... I>(std::index_sequence<I...>)
        {
            (write_string_span<needs_variable_length_storage<Args>()>(cur, spans[I]), ...);
        }(std::index_sequence_for<Args...> {});
    }

    std::shared_ptr<Core> core;
    // true = 本实例独占 Core，析构时负责排空并停止；false = 共享，由 SharedBackend 负责
    bool owns_core = true;
    std::atomic<LogLevel> min_level {LogLevel::info};
    std::vector<FilterFn> filters;
    std::size_t runtime_buffer_capacity_ = BufferCapacity;
    QueueFullPolicy runtime_full_policy_ = FullPolicy;
};
