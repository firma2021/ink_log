#pragma once

#include "common.hpp"
#include "dispatch_plan.hpp"
#include "format.hpp"
#include "logger_base.hpp"
#include "raw_pattern.hpp"
#include "sink_list.hpp"
#include "source_location.hpp"
#include <atomic>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
// ==========================================
// SyncLogger：同步日志器
// SinksType = SinkList<S1, S2, ...>，编译期确定 Sink 类型
// ==========================================

template <typename PatternType,
          typename SinksType = DefaultSinks,
          ThreadSafe ThreadSafety = ThreadSafe::True,
          StringLiteral Name = "default">
class SyncLogger : public Logger
{
    using SinksTuple = SinkTuple_t<SinksType>;
    using mutex_t =
        std::conditional_t<ThreadSafety == ThreadSafe::True, std::mutex, std::monostate>;
    [[no_unique_address]] mutex_t mutex;
    static constexpr bool kUniversalRuntimeBridge = sink_list_runtime_plan_aware_v<SinksType>;
    struct NoRuntimeDispatchFlags
    {};
    using RuntimeFlagsStorage = std::conditional_t<kUniversalRuntimeBridge,
                                                   RuntimeDispatchFlags,
                                                   NoRuntimeDispatchFlags>;

public:
    static constexpr bool is_async_engine = false;
    static constexpr RecordRequirements kDispatchRequirements =
        SinkRequirementsForList<PatternType, SinksType>::value;
    static constexpr bool kNeedsEventTime = kDispatchRequirements.needs_producer_event_time;
    static constexpr bool kNeedsProducerThread = kDispatchRequirements.needs_producer_thread;

    // 默认构造：所有 Sink 默认初始化
    SyncLogger() = default;

    // 传入 Sink 值初始化 tuple
    template <typename... Args>
    requires (sizeof...(Args) > 0) && (sizeof...(Args) == std::tuple_size_v<SinksTuple>)
    explicit SyncLogger(Args&&... args) : sink_tuple(std::forward<Args>(args)...)
    {
        if constexpr (kUniversalRuntimeBridge)
        {
            runtime_flags_ =
                SinkListRuntimePlanAware<SinksType>::flags_from_sinks(sink_tuple);
        }
    }

    SyncLogger(const SyncLogger&) = delete;
    SyncLogger& operator=(const SyncLogger&) = delete;

    // 移动构造：mutex 不可移动，重新默认构造（锁语义不变）
    SyncLogger(SyncLogger&& other) noexcept
        : sink_tuple(std::move(other.sink_tuple)),
          runtime_flags_(other.runtime_flags_),
          error_handler(std::move(other.error_handler)),
          min_level(other.min_level.load(std::memory_order_relaxed)),
          flush_on(other.flush_on.load(std::memory_order_relaxed)),
          filters(std::move(other.filters))
    {}

    SyncLogger& operator=(SyncLogger&& other) noexcept
    {
        if (this != &other)
        {
            sink_tuple = std::move(other.sink_tuple);
            runtime_flags_ = other.runtime_flags_;
            error_handler = std::move(other.error_handler);
            min_level.store(other.min_level.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
            flush_on.store(other.flush_on.load(std::memory_order_relaxed),
                           std::memory_order_relaxed);
            filters = std::move(other.filters);
        }
        return *this;
    }

    /// 设置错误处理回调（Sink I/O 错误、格式化错误等）
    void set_error_handler(ErrorHandler handler) { error_handler = std::move(handler); }

    /// 设置最低日志级别（格式化前检查，原子操作）
    void set_level(LogLevel lvl) noexcept { min_level.store(lvl, std::memory_order_relaxed); }

    /// 设置自动刷新阈值：>= threshold 的日志写入后立即 flush。
    /// std::nullopt 表示关闭（默认只手动/定时 flush）。
    void set_flush_on(std::optional<LogLevel> threshold) noexcept
    { flush_on.store(threshold, std::memory_order_relaxed); }

    /// 设置按条数刷新：每写满 count 条 flush 一次。0 表示关闭。
    void set_flush_every(std::size_t count) noexcept
    { flush_every.store(count, std::memory_order_relaxed); }

    /// 设置过滤链（应在开始日志输出前配置；过滤谓词在格式化之前执行）
    void set_filters(std::vector<FilterFn> new_filters) { filters = std::move(new_filters); }

    /// 级别 + 过滤链检查（格式化前）；供统一宏 log_dispatch 在调用点格式化前调用
    template <LogLevel Level>
    bool should_log(std::string_view fmt, SourceLocData loc_data) const
    {
        if (static_cast<unsigned char>(Level) <
            static_cast<unsigned char>(min_level.load(std::memory_order_relaxed)))
        {
            return false;
        }
        for (const FilterFn& f : filters)
        {
            if (!f(RecordInfo {Level, loc_data, fmt})) { return false; }
        }
        return true;
    }

    /// 刷新所有 Sink 的底层缓冲
    void flush()
    {
        const ErrorHandler& handler = current_error_handler();
        if constexpr (ThreadSafety == ThreadSafe::True)
        {
            std::scoped_lock lk {mutex};
            flush_all_sinks(sink_tuple, handler);
        }
        else
        {
            flush_all_sinks(sink_tuple, handler);
        }
    }

    /// Step 07A：在互斥区内执行 Sink::sync()（文件 Sink 为 flush + fsync）。
    void sync()
    {
        const ErrorHandler& handler = current_error_handler();
        if constexpr (ThreadSafety == ThreadSafe::True)
        {
            std::scoped_lock lk {mutex};
            sync_all_sinks(sink_tuple, handler);
        }
        else
        {
            sync_all_sinks(sink_tuple, handler);
        }
    }

    /// Step 07A：同步引擎没有后台线程；幂等停止等价于刷新已有用户态缓冲。
    void stop() noexcept
    {
        try
        {
            flush();
        }
        catch (...)
        {}
    }

    // ==========================================
    // 无宏接口：前台格式化（同步日志本身就是阻塞的）
    // source_location 直接传递给 FormatContext，逐段格式化，零 heap allocation
    // ==========================================

    // 带格式化参数
    template <LogLevel Level, typename... Args>
    void log_impl(std::source_location loc, std::string_view fmt, Args&&... args)
    {
        if (!should_log<Level>(fmt, SourceLocData(loc))) { return; }
        impl<Level>(SourceLocData(loc), std::vformat(fmt, std::make_format_args(args...)));
    }

    // 纯文本（无格式化参数）
    template <LogLevel Level>
    void log_impl(std::source_location loc, std::string_view msg)
    {
        if (!should_log<Level>(msg, SourceLocData(loc))) { return; }
        // 同步引擎在返回前即把 msg 复制进 FormattedMsg；直接传视图可避免
        // 为超过 SSO 的纯文本构造临时 std::string。
        impl_view<Level>(SourceLocData(loc), msg);
    }

    // ==========================================
    // 宏接口入口：接受编译期 LocText<N> 的预格式化串和已格式化消息
    // 级别/过滤检查由统一宏 log_dispatch 在调用点格式化之前完成（impl 不再重复执行过滤，
    // 保证谓词每条日志恰好执行一次）
    //
    // impl_view 接收非拥有消息视图：调用路径必须保证视图在 impl_view 返回前有效。
    // 同步路径在锁内完成 Pattern 渲染并复制进栈上 FormattedMsg，随后才写 Sink，
    // 不保存该视图；因此调用方的临时格式化缓冲/字符串在调用期间保持有效即可。
    // ==========================================
    template <LogLevel Level>
    void impl_view(SourceLocData loc_data, std::string_view msg)
    {
        FormattedMsg fmt_msg;
        fmt_msg.level = Level;
        fmt_msg.header_len = 0;

        const ErrorHandler& handler = current_error_handler();
        const auto flush_threshold = flush_on.load(std::memory_order_relaxed);
        const auto flush_period = flush_every.load(std::memory_order_relaxed);
        const bool level_flush = flush_threshold.has_value() && Level >= *flush_threshold;

        // 格式化与写入必须在同一临界区，否则多线程下 FormattedMsg 会交错。
        // 单线程模式用 monostate 让编译器完全消除锁。
        constexpr bool kCompileRawOnlyPatternSkip =
            ink_log_detail::raw_pattern_legacy_skip_available_v<PatternType, Level> &&
            !SinkListRequirementsTrait<SinksType>::value.needs_rendered_text &&
            sink_list_uses_raw_record_v<SinksType>;
        constexpr bool kRuntimeRawOnlySkipCandidate =
            SinkListRuntimePlanAware<SinksType>::value &&
            ink_log_detail::raw_pattern_legacy_skip_available_v<PatternType, Level> &&
            sink_list_uses_raw_record_v<SinksType>;

        auto emit = [&]()
        {
            RenderedLine rendered_line {};
            LogRecordView record_view {};
            std::chrono::system_clock::time_point sync_event_time {};

            auto fill_raw_record_view = [&](std::string_view message, bool valid)
            {
                record_view.level = Level;
                record_view.source = loc_data;
                record_view.logger_name = Name.view();
                record_view.message = message;
                if constexpr (kNeedsEventTime)
                {
                    sync_event_time = std::chrono::system_clock::now();
                    record_view.event_time = &sync_event_time;
                }
                if constexpr (kNeedsProducerThread)
                {
                    record_view.producer_thread_name = ink_log::thread_name();
                    record_view.producer_thread_id = thread_numeric_id();
                }
                record_view.valid = valid;
            };

            auto write_legacy_raw_skip = [&]()
            {
                // Step 08B-1：legacy-safe raw-only 跳过 format_pattern，直接按
                // 当前 Message 截断/尾部换行规则写入栈上 FormattedMsg 缓冲。
                const auto body = ink_log_detail::legacy_raw_message_from_view(
                    fmt_msg.buf,
                    FormattedMsg::BUFFER_SIZE,
                    msg,
                    ink_log_detail::raw_pattern_header_len<PatternType>(Level));
                fmt_msg.total_len = static_cast<int>(body.size);
                fill_raw_record_view(std::string_view {fmt_msg.buf, body.size}, true);
                dispatch_all_sinks_sync<Level>(sink_tuple,
                                               fmt_msg,
                                               rendered_line,
                                               record_view,
                                               nullptr,
                                               handler);
            };

            auto write_full_pattern = [&]()
            {
                FormatContext ctx {fmt_msg.buf,
                                   fmt_msg.buf + FormattedMsg::BUFFER_SIZE - 1,
                                   Level,
                                   level_name(Level),
                                   msg,
                                   loc_data,
                                   Name.view(),
                                   fmt_msg.header_len};
                char* end = format_pattern(fmt_msg.buf, ctx, PatternType {});
                fmt_msg.total_len = static_cast<int>(end - fmt_msg.buf);
                if (fmt_msg.total_len < static_cast<int>(FormattedMsg::BUFFER_SIZE) - 1)
                {
                    fmt_msg.buf[fmt_msg.total_len] = '\n';
                    fmt_msg.total_len++;
                }
                if constexpr (sink_list_uses_rendered_line_v<SinksType>)
                {
                    if constexpr (kUniversalRuntimeBridge)
                    {
                        if (runtime_flags_.needs_rendered_line)
                        {
                            rendered_line = make_rendered_line(fmt_msg);
                        }
                    }
                    else
                    {
                        rendered_line = make_rendered_line(fmt_msg);
                    }
                }
                if constexpr (sink_list_uses_raw_record_v<SinksType>)
                {
                    if constexpr (kUniversalRuntimeBridge)
                    {
                        if (runtime_flags_.needs_raw_record)
                        {
                            fill_raw_record_view(rendered_body_without_trailing_newline(fmt_msg),
                                                 fmt_msg.total_len != 0);
                        }
                    }
                    else
                    {
                        fill_raw_record_view(rendered_body_without_trailing_newline(fmt_msg),
                                             fmt_msg.total_len != 0);
                    }
                }
                dispatch_all_sinks_sync<Level>(sink_tuple,
                                               fmt_msg,
                                               rendered_line,
                                               record_view,
                                               nullptr,
                                               handler);
            };

            if constexpr (kCompileRawOnlyPatternSkip) { write_legacy_raw_skip(); }
            else if constexpr (kRuntimeRawOnlySkipCandidate)
            {
                if (runtime_flags_.allow_legacy_raw_only_skip) { write_legacy_raw_skip(); }
                else { write_full_pattern(); }
            }
            else
            {
                write_full_pattern();
            }

            const bool count_flush = flush_period != 0 && ++written_since_flush >= flush_period;
            if (count_flush) { written_since_flush = 0; }
            if (level_flush || count_flush) { flush_all_sinks(sink_tuple, handler); }
        };

        if constexpr (ThreadSafety == ThreadSafe::True)
        {
            std::scoped_lock lk {mutex};
            emit();
        }
        else
        {
            emit();
        }
    }

    // 拥有型消息入口：保留原有签名，委托给 impl_view。
    template <LogLevel Level>
    void impl(SourceLocData loc_data, std::string msg)
    { impl_view<Level>(loc_data, msg); }

private:
    // 返回当前错误处理器的引用，不拷贝 std::function。
    // 未设置时返回静态的默认实例：default_error_handler 是函数，直接写
    // `auto handler = error_handler ? error_handler : default_error_handler;`
    // 会为每条日志构造一个 std::function 临时对象（捕获较大时还要堆分配），
    // 实测每条 6~15 ns。异步路径已用同样的写法（empty_error_handler），这里对齐。
    [[nodiscard]] const ErrorHandler& current_error_handler() const noexcept
    {
        if (error_handler) { return error_handler; }
        static const ErrorHandler default_handler {default_error_handler};
        return default_handler;
    }

    SinksTuple sink_tuple;
    [[no_unique_address]] RuntimeFlagsStorage runtime_flags_ {};
    ErrorHandler error_handler;
    std::atomic<LogLevel> min_level {LogLevel::info};
    std::atomic<std::optional<LogLevel>> flush_on {std::nullopt};
    std::atomic<std::size_t> flush_every {0};
    // 仅在被写线程访问：同步引擎本身就在锁内（或单线程）
    std::size_t written_since_flush = 0;
    std::vector<FilterFn> filters;
};
