#pragma once

// ==========================================
// Step 06C-2：统一的记录分发计划、虚拟 Sink 边界与 OutputGroup
//
// - 编译期 SinkList 路径：在 Logger/Core 配置阶段使用 constexpr 计划，
//   热路径只按类型折叠分发，不遍历 Sink 查询需求、不查字符串、不分配。
// - 可选运行时 Sink 边界：RuntimeSink::requirements() 只在构建 DispatchPlan
//   时调用一次；热路径读取不可变计划并通过 write_record / write_line 写出。
// - 旧 Sink（Console/File/Rotating/legacy Json/未知自定义 Sink）通过
//   RuntimeSinkAdapter 或编译期兼容分支保留原 FormattedMsg 行为。
// ==========================================

#include "common.hpp"
#include "format.hpp"
#include "multiline.hpp"
#include "raw_pattern.hpp"
#include "record_metadata.hpp"
#include "sink_list.hpp"
#include "sink_requirements.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

// 共享的已渲染行视图（非拥有）。旧 Sink 通过 formatted 兼容句柄读取同一
// FormattedMsg；新 rendered-text Sink 只接收 RenderedLine，不需要再次运行 Pattern。
struct RenderedLine
{
    const char* data = nullptr;
    std::size_t size = 0;
    int header_len = 0;
    LogLevel level = LogLevel::trace;
    bool multiline = false;
    const FormattedMsg* formatted = nullptr;

    [[nodiscard]] std::string_view view() const noexcept
    { return data != nullptr ? std::string_view {data, size} : std::string_view {}; }

    [[nodiscard]] std::string_view header_view() const noexcept
    {
        const auto n = header_len > 0 ? (static_cast<std::size_t>(header_len) < size
                                             ? static_cast<std::size_t>(header_len)
                                             : size)
                                      : 0;
        return view().substr(0, n);
    }

    [[nodiscard]] std::string_view body_view() const noexcept
    {
        const auto h = header_len > 0 ? static_cast<std::size_t>(header_len) : 0;
        if (h >= size) { return {}; }
        return view().substr(h);
    }
};

[[nodiscard]] inline std::string_view rendered_body_without_trailing_newline(
    const FormattedMsg& msg) noexcept
{
    if (msg.total_len <= 0 || msg.header_len < 0 || msg.header_len > msg.total_len) { return {}; }
    auto body = msg.body_view();
    if (!body.empty() && body.back() == '\n') { body.remove_suffix(1); }
    return body;
}

[[nodiscard]] inline RenderedLine make_rendered_line(const FormattedMsg& msg) noexcept
{
    RenderedLine line {};
    line.data = msg.buf;
    line.size = msg.total_len > 0 ? static_cast<std::size_t>(msg.total_len) : 0;
    line.header_len = msg.header_len;
    line.level = msg.level;
    line.formatted = &msg;
    line.multiline = detail::body_has_replayable_newline(msg);
    return line;
}

// ==========================================
// 可选虚拟 Sink 边界
//
// 接口约束：
// - requirements() 只在配置阶段调用一次；
// - write_record / write_line 只在当前分发调用期间借用视图，不得保存或放入队列；
// - raw-record Sink 不必接收完整文本，rendered-text Sink 不必解码原始参数。
// ==========================================
class RuntimeSink
{
public:
    virtual ~RuntimeSink() = default;

    [[nodiscard]] virtual SinkRequirements requirements() const noexcept = 0;
    // 回调异常由分发/刷新边界捕获并交给 ErrorHandler；派生实现可自行标记 noexcept。
    virtual void write_record(const LogRecordView& record, const ErrorHandler& error_handler) = 0;
    virtual void write_line(const RenderedLine& line, const ErrorHandler& error_handler) = 0;
    virtual void flush(const ErrorHandler& error_handler) = 0;
    // 默认 sync 退化为 flush；文件类 Sink/适配器可覆盖为 flush + fsync。
    virtual void sync(const ErrorHandler& error_handler) { flush(error_handler); }

    // Step 07B：每个 RuntimeSink 实例在配置阶段至多绑定一个 RuntimeState。
    // 仅配置/析构路径使用（单次 atomic CAS），不在日志热路径查询或加锁。
    [[nodiscard]] bool claim_owner(const void* owner) noexcept
    {
        const void* expected = nullptr;
        return binding_owner_.compare_exchange_strong(expected,
                                                      owner,
                                                      std::memory_order_acq_rel,
                                                      std::memory_order_acquire);
    }

    void release_owner(const void* owner) noexcept
    {
        const void* expected = owner;
        binding_owner_.compare_exchange_strong(expected,
                                               nullptr,
                                               std::memory_order_acq_rel,
                                               std::memory_order_acquire);
    }

    [[nodiscard]] bool owned_by(const void* owner) const noexcept
    { return binding_owner_.load(std::memory_order_acquire) == owner; }

    [[nodiscard]] bool is_bound() const noexcept
    { return binding_owner_.load(std::memory_order_acquire) != nullptr; }

private:
    std::atomic<const void*> binding_owner_ {nullptr};
};

// 编译期分发概念（SinkList 路径不需要虚调用）
template <typename SinkType>
concept RawRecordSink =
    requires (SinkType& sink, const LogRecordView& record, const ErrorHandler& handler) {
        { sink.write_record(record, handler) } -> std::same_as<void>;
    };

template <typename SinkType>
concept RenderedLineSink =
    requires (SinkType& sink, const RenderedLine& line, const ErrorHandler& handler) {
        { sink.write_line(line, handler) } -> std::same_as<void>;
    };

template <typename SinkType>
inline constexpr bool sink_uses_raw_record_v =
    SinkRequirementsTrait<SinkType>::value.mode == SinkMode::raw_record && RawRecordSink<SinkType>;

template <typename SinkListType>
struct SinkListUsesRawRecord;

template <typename... SinkTypes>
struct SinkListUsesRawRecord<SinkList<SinkTypes...>>
{
    static constexpr bool value = (sink_uses_raw_record_v<SinkTypes> || ... || false);
};

template <typename SinkListType>
inline constexpr bool sink_list_uses_raw_record_v = SinkListUsesRawRecord<SinkListType>::value;

template <typename SinkType>
inline constexpr bool sink_uses_rendered_line_v =
    SinkRequirementsTrait<SinkType>::value.mode == SinkMode::rendered_text &&
    RenderedLineSink<SinkType>;

template <typename SinkListType>
struct SinkListUsesRenderedLine;

template <typename... SinkTypes>
struct SinkListUsesRenderedLine<SinkList<SinkTypes...>>
{
    static constexpr bool value = (sink_uses_rendered_line_v<SinkTypes> || ... || false);
};

template <typename SinkListType>
inline constexpr bool sink_list_uses_rendered_line_v =
    SinkListUsesRenderedLine<SinkListType>::value;

inline void report_runtime_sink_error(const ErrorHandler& handler, std::string_view text) noexcept
{
    try
    {
        if (handler) { handler(text); }
        else
        {
            default_error_handler(text);
        }
    }
    catch (...)
    {}
}

// 旧 Sink / 新 Sink 的统一保守适配器：
// - 优先调用 write_record / write_line（新接口）；
// - 旧 Sink 只实现 write(FormattedMsg, handler) 时，优先使用 RenderedLine 中携带的
//   原始 FormattedMsg（零拷贝）；没有兼容句柄时在栈上物化 FormattedMsg 再调用；
// - 写出异常在 noexcept 虚拟边界内捕获并交给 ErrorHandler，绝不越过 noexcept。
template <typename SinkType>
class RuntimeSinkAdapter final : public RuntimeSink
{
public:
    explicit RuntimeSinkAdapter(SinkType& sink) noexcept : sink_(&sink) {}

    [[nodiscard]] SinkRequirements requirements() const noexcept override
    {
        SinkRequirements req = SinkRequirementsTrait<SinkType>::value;
        req.known = SinkRequirementsTrait<SinkType>::known && req.known;
        return req;
    }

    void write_record(const LogRecordView& record,
                      const ErrorHandler& error_handler) noexcept override
    {
        try
        {
            if constexpr (RawRecordSink<SinkType>)
            {
                if (record.valid) { sink_->write_record(record, error_handler); }
            }
            else
            {
                // 旧 Sink 不接收原始记录：保留保守行为并报告配置错误。
                report(error_handler, "runtime sink adapter: sink has no write_record");
            }
        }
        catch (const std::exception& e)
        {
            report(error_handler, e.what());
        }
        catch (...)
        {
            report(error_handler, "runtime sink adapter: unknown raw exception");
        }
    }

    void write_line(const RenderedLine& line, const ErrorHandler& error_handler) noexcept override
    {
        try
        {
            if constexpr (RenderedLineSink<SinkType>) { sink_->write_line(line, error_handler); }
            else if constexpr (
                requires { sink_->write(*line.formatted, error_handler); } ||
                requires { sink_->write(FormattedMsg {}, error_handler); })
            {
                if (line.formatted != nullptr)
                {
                    // 直接复用同一 FormattedMsg，不复制共享文本。
                    call_legacy(*line.formatted, error_handler);
                }
                else
                {
                    // 独立 RenderedLine（运行时 Sink 路径）：栈上物化旧 FormattedMsg。
                    FormattedMsg materialized {};
                    materialized.level = line.level;
                    materialized.header_len =
                        line.header_len > 0 && static_cast<std::size_t>(line.header_len) <=
                                                   FormattedMsg::BUFFER_SIZE - 1
                            ? line.header_len
                            : 0;
                    const auto n = line.size < FormattedMsg::BUFFER_SIZE - 1
                                       ? line.size
                                       : FormattedMsg::BUFFER_SIZE - 1;
                    if (n > 0 && line.data != nullptr)
                    {
                        std::memcpy(materialized.buf, line.data, n);
                    }
                    materialized.total_len = static_cast<int>(n);
                    call_legacy(materialized, error_handler);
                }
            }
            else
            {
                report(error_handler, "runtime sink adapter: sink has no write_line");
            }
        }
        catch (const std::exception& e)
        {
            report(error_handler, e.what());
        }
        catch (...)
        {
            report(error_handler, "runtime sink adapter: unknown line exception");
        }
    }

    void flush(const ErrorHandler& error_handler) noexcept override
    {
        try
        {
            sink_->flush(error_handler);
        }
        catch (const std::exception& e)
        {
            report(error_handler, e.what());
        }
        catch (...)
        {
            report(error_handler, "runtime sink adapter: unknown flush exception");
        }
    }

    void sync(const ErrorHandler& error_handler) noexcept override
    {
        try
        {
            if constexpr (requires { sink_->sync(error_handler); }) { sink_->sync(error_handler); }
            else
            {
                sink_->flush(error_handler);
            }
        }
        catch (const std::exception& e)
        {
            report(error_handler, e.what());
        }
        catch (...)
        {
            report(error_handler, "runtime sink adapter: unknown sync exception");
        }
    }

private:
    SinkType* sink_;

    void call_legacy(const FormattedMsg& msg, const ErrorHandler& handler)
    {
        if constexpr (requires { sink_->write(msg, handler); }) { sink_->write(msg, handler); }
    }

    static void report(const ErrorHandler& handler, std::string_view text) noexcept
    { report_runtime_sink_error(handler, text); }
};

// ==========================================
// OutputGroup 与 DispatchPlan（运行时 Sink 配置阶段构建）
//
// 首版同一 Logger 只有一个 Pattern/Formatter，文本 Sink 按相同的字段需求、
// 时间语义、多行策略与级别阈值归入同一默认组；adds_color 不参与分组，
// 颜色只在 ConsoleSink 自身写出阶段添加，不进入共享文本。
// ==========================================
struct OutputGroup
{
    FieldMask fields = 0;
    TimeSource time_source = TimeSource::none;
    bool needs_multiline_metadata = false;
    bool adds_color = false;
    LogLevel min_level = LogLevel::trace;
    std::vector<RuntimeSink*> sinks;
};

// 配置阶段一次性计算、热路径只读的不可变计划标志。
// 用于 Universal Public Bridge：日志热路径据这些标志选择 raw-only skip、
// 是否构造 RenderedLine、是否派发 raw/rendered 桥接，避免逐条遍历/查询需求。
struct RuntimeDispatchFlags
{
    bool has_raw_sinks = false;
    bool has_rendered_sinks = false;
    bool needs_raw_record = false;
    bool needs_rendered_line = false;
    bool allow_legacy_raw_only_skip = false;
};

struct DispatchPlan
{
    RecordRequirements requirements {};
    bool needs_event_metadata = false;
    bool needs_producer_thread = false;
    bool needs_rendered_line = false;
    bool needs_raw_record = false;
    RuntimeDispatchFlags runtime_flags {};
    std::vector<RuntimeSink*> raw_sinks;
    std::vector<OutputGroup> groups;
    std::vector<RuntimeSink*> all_sinks;
};

template <typename PatternType>
DispatchPlan make_dispatch_plan(std::span<RuntimeSink* const> sinks)
{
    DispatchPlan plan {};
    plan.requirements.fields = pattern_fields_v<PatternType>;
    plan.requirements.all_fields_known = pattern_fields_known_v<PatternType>;
    plan.requirements.needs_event_time = pattern_needs_shared_time_v<PatternType>;
    plan.requirements.min_level = LogLevel::error;

    for (RuntimeSink* sink : sinks)
    {
        if (sink == nullptr) { continue; }
        const SinkRequirements req = sink->requirements(); // 配置阶段仅此一次
        plan.requirements = merge_sink_requirements(plan.requirements, req);
        plan.requirements.all_fields_known = plan.requirements.all_fields_known && req.known;
        plan.requirements.has_unknown_sink = plan.requirements.has_unknown_sink || !req.known;
        plan.all_sinks.push_back(sink);

        if (req.mode == SinkMode::raw_record)
        {
            plan.raw_sinks.push_back(sink);
            continue;
        }

        OutputGroup* target = nullptr;
        for (auto& group : plan.groups)
        {
            if (group.fields == req.fields && group.time_source == req.time_source &&
                group.needs_multiline_metadata == req.needs_multiline_metadata &&
                group.min_level == req.min_level)
            {
                target = &group;
                break;
            }
        }
        if (target == nullptr)
        {
            plan.groups.push_back(OutputGroup {
                .fields = req.fields,
                .time_source = req.time_source,
                .needs_multiline_metadata = req.needs_multiline_metadata,
                .adds_color = req.adds_color,
                .min_level = req.min_level,
                .sinks = {},
            });
            target = &plan.groups.back();
        }
        target->adds_color = target->adds_color || req.adds_color;
        if (static_cast<unsigned char>(req.min_level) <
            static_cast<unsigned char>(target->min_level))
        {
            target->min_level = req.min_level;
        }
        target->sinks.push_back(sink);
    }

    if (sinks.empty()) { plan.requirements.min_level = LogLevel::trace; }
    plan.needs_event_metadata = plan.requirements.needs_producer_event_time;
    plan.needs_producer_thread = plan.requirements.needs_producer_thread;
    plan.needs_rendered_line = plan.requirements.needs_rendered_text;
    plan.needs_raw_record = plan.requirements.needs_raw_record;
    plan.runtime_flags = RuntimeDispatchFlags {
        .has_raw_sinks = !plan.raw_sinks.empty(),
        .has_rendered_sinks = !plan.groups.empty(),
        .needs_raw_record = plan.requirements.needs_raw_record,
        .needs_rendered_line = plan.requirements.needs_rendered_text,
        .allow_legacy_raw_only_skip =
            ink_log_detail::kRawSkipOptimizationEnabled &&
            ink_log_detail::raw_pattern_legacy_skip_safe_v<PatternType> &&
            !plan.raw_sinks.empty() && plan.groups.empty(),
    };
    return plan;
}

// 默认（旧路径）不认识运行时桥接计划标志；Universal Public Bridge 在
// public_api.hpp 中为 MixedPlain/MixedMetaRuntimeSinks 特化并从不可变计划取值。
template <typename SinkListType>
struct SinkListRuntimePlanAware : std::false_type
{
    static RuntimeDispatchFlags flags_from_sinks(const SinkTuple_t<SinkListType>&) noexcept
    { return RuntimeDispatchFlags {}; }
};

template <typename SinkListType>
inline constexpr bool sink_list_runtime_plan_aware_v =
    SinkListRuntimePlanAware<SinkListType>::value;

inline void dispatch_runtime_plan_raw(const DispatchPlan& plan,
                                      const LogRecordView& record,
                                      const ErrorHandler& handler) noexcept
{
    if (!record.valid) { return; }
    for (RuntimeSink* sink : plan.raw_sinks)
    {
        try
        {
            sink->write_record(record, handler);
        }
        catch (const std::exception& e)
        {
            report_runtime_sink_error(handler, e.what());
        }
        catch (...)
        {
            report_runtime_sink_error(handler,
                                      "RuntimeSink: unknown exception during write_record");
        }
    }
}

inline void dispatch_runtime_plan_rendered(const DispatchPlan& plan,
                                           const RenderedLine& line,
                                           const ErrorHandler& handler) noexcept
{
    for (const auto& group : plan.groups)
    {
        if (static_cast<unsigned char>(line.level) < static_cast<unsigned char>(group.min_level))
        {
            continue;
        }
        for (RuntimeSink* sink : group.sinks)
        {
            try
            {
                sink->write_line(line, handler);
            }
            catch (const std::exception& e)
            {
                report_runtime_sink_error(handler, e.what());
            }
            catch (...)
            {
                report_runtime_sink_error(handler,
                                          "RuntimeSink: unknown exception during write_line");
            }
        }
    }
}

// 运行时计划分发：热路径不调用 requirements()、不查类型、不分配。
inline void dispatch_runtime_plan(const DispatchPlan& plan,
                                  const LogRecordView& record,
                                  const RenderedLine& line,
                                  const ErrorHandler& handler) noexcept
{
    dispatch_runtime_plan_raw(plan, record, handler);
    dispatch_runtime_plan_rendered(plan, line, handler);
}

inline void flush_runtime_plan(const DispatchPlan& plan, const ErrorHandler& handler) noexcept
{
    for (RuntimeSink* sink : plan.all_sinks)
    {
        try
        {
            sink->flush(handler);
        }
        catch (const std::exception& e)
        {
            report_runtime_sink_error(handler, e.what());
        }
        catch (...)
        {
            report_runtime_sink_error(handler, "RuntimeSink: unknown exception during flush");
        }
    }
}

inline void sync_runtime_plan(const DispatchPlan& plan, const ErrorHandler& handler) noexcept
{
    for (RuntimeSink* sink : plan.all_sinks)
    {
        try
        {
            sink->sync(handler);
        }
        catch (const std::exception& e)
        {
            report_runtime_sink_error(handler, e.what());
        }
        catch (...)
        {
            report_runtime_sink_error(handler, "RuntimeSink: unknown exception during sync");
        }
    }
}

// ==========================================
// 编译期 SinkList 分发（AsyncLogger/SyncLogger 使用）
// ==========================================
template <typename SinkType>
inline void dispatch_one_sink_async(SinkType& sink,
                                    const FormattedMsg& msg,
                                    const RenderedLine& line,
                                    const LogRecordView& view,
                                    const RecordMetadataView& meta,
                                    const ErrorHandler& handler)
{
    constexpr SinkRequirements req = SinkRequirementsTrait<SinkType>::value;
    if constexpr (req.mode == SinkMode::raw_record && RawRecordSink<SinkType>)
    {
        if (view.valid) { sink.write_record(view, handler); }
    }
    else if constexpr (RecordMetadataSink<SinkType>) { sink.write(meta, msg, handler); }
    else if constexpr (RenderedLineSink<SinkType>) { sink.write_line(line, handler); }
    else
    {
        sink.write(msg, handler);
    }
}

template <typename Tuple, typename ReportError>
void dispatch_all_sinks_async(Tuple& sinks,
                              const FormattedMsg& msg,
                              const RenderedLine& line,
                              const LogRecordView& view,
                              const RecordMetadataView& meta,
                              const ErrorHandler& handler,
                              ReportError&& report_error) noexcept
{
    auto call_one = [&](auto& sink) noexcept
    {
        try
        {
            dispatch_one_sink_async(sink, msg, line, view, meta, handler);
        }
        catch (const std::exception& e)
        {
            report_error(e.what());
        }
        catch (...)
        {
            report_error("AsyncLoggerCore: unknown exception during sink write");
        }
    };
    std::apply([&](auto&... s) { (call_one(s), ...); }, sinks);
}

template <LogLevel Level, typename SinkType>
inline void dispatch_one_sink_sync(SinkType& sink,
                                   const FormattedMsg& msg,
                                   const RenderedLine& line,
                                   const LogRecordView& view,
                                   const RecordMetadataView* meta,
                                   const ErrorHandler& handler)
{
    constexpr SinkRequirements req = SinkRequirementsTrait<SinkType>::value;
    if constexpr (req.mode == SinkMode::raw_record && RawRecordSink<SinkType>)
    {
        if (view.valid) { sink.write_record(view, handler); }
    }
    else if constexpr (RecordMetadataSink<SinkType>)
    {
        if (meta != nullptr) { sink.write(*meta, msg, handler); }
        else
        {
            sink_write<Level>(sink, msg, handler);
        }
    }
    else if constexpr (RenderedLineSink<SinkType>) { sink.write_line(line, handler); }
    else
    {
        sink_write<Level>(sink, msg, handler);
    }
}

template <LogLevel Level, typename Tuple>
void dispatch_all_sinks_sync(Tuple& sinks,
                             const FormattedMsg& msg,
                             const RenderedLine& line,
                             const LogRecordView& view,
                             const RecordMetadataView* meta,
                             const ErrorHandler& handler)
{
    std::apply([&](auto&... s)
               { (dispatch_one_sink_sync<Level>(s, msg, line, view, meta, handler), ...); },
               sinks);
}
