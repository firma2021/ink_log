#pragma once

// ==========================================
// Step 06C-2：统一的 Sink 需求与 DispatchPlan 数据来源
//
// 所有内置/自定义 Sink 只通过 SinkRequirementsTrait 声明一次需求；
// SinkProducerMetadataTrait 等辅助 trait 从同一来源派生，避免两套配置矛盾。
// ==========================================

#include "common.hpp"
#include "format.hpp"
#include "sink_list.hpp"
#include "source_location.hpp"
#include "multiline.hpp"
#include "console_sink.hpp"
#include "file_sink.hpp"
#include "rotating_file_sink.hpp"
#include "json_sink.hpp"
#include "record_metadata.hpp"
#include <chrono>
#include <cstdint>
#include <string_view>
#include <type_traits>

// 每种 Sink 的需求描述；fields 与 Pattern 字段掩码使用同一套 LogField 位。
// time_source 区分事件时间（日志发生时刻）与 Sink 本地操作时间（轮转/flush 维护）。
enum class SinkMode
{
    rendered_text,
    raw_record,
};

enum class TimeSource
{
    none,
    event_time,
    sink_local_time,
};

struct SinkRequirements
{
    FieldMask fields = 0;
    SinkMode mode = SinkMode::rendered_text;
    TimeSource time_source = TimeSource::none;
    // 是否必须由生产者帧携带事件时间/线程快照（仅真正消费 raw-record/event 元数据的
    // Sink 置位；未知 legacy Sink 保守字段需求不强行增加帧大小或生产者时钟调用）。
    bool needs_producer_event_time = false;
    bool needs_producer_thread = false;
    bool needs_multiline_metadata = false;
    bool adds_color = false;
    LogLevel min_level = LogLevel::trace;
    bool known = true;
};

// 配置阶段对 Pattern + 全部 Sink 求并集后的记录计划。
// 同时保留 rendered_text / raw_record 两个模式标志：两种 Sink 可同时存在。
struct RecordRequirements
{
    FieldMask fields = 0;
    bool needs_rendered_text = false;
    bool needs_raw_record = false;
    bool needs_event_time = false;
    bool needs_producer_event_time = false;
    bool needs_producer_thread = false;
    bool needs_sink_local_time = false;
    bool needs_multiline_metadata = false;
    bool adds_color = false;
    LogLevel min_level = LogLevel::trace;
    bool has_unknown_sink = false;
    bool all_fields_known = true;
};

// 默认未知 Sink：保守声明全部字段与事件时间语义，保留旧 rendered_text 路径；
// 不启用生产者帧元数据（未知旧 Sink 只接收 FormattedMsg，不额外增加帧大小）。
template <typename SinkType>
struct SinkRequirementsTrait
{
    static constexpr bool known = false;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = all_fields_mask,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::event_time,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = true,
        .adds_color = true,
        .min_level = LogLevel::trace,
        .known = false,
    };
};

template <>
struct SinkRequirementsTrait<ConsoleSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = true,
        .adds_color = true,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

template <>
struct SinkRequirementsTrait<FileSink>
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
struct SinkRequirementsTrait<RotatingFileSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        // 轮转/周期 flush 使用 Sink 维护时间，不是日志事件时间。
        .time_source = TimeSource::sink_local_time,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

template <>
struct SinkRequirementsTrait<JsonSink>
{
    static constexpr bool known = true;
    // legacy JsonSink：保持旧 FormattedMsg 写路径、消费者时间与消费者线程名语义；
    // 不参与 raw-record 分发，也不要求生产者帧事件元数据。
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = field_bit(LogField::time) | field_bit(LogField::message) |
                  field_bit(LogField::thread_name),
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::sink_local_time,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

template <>
struct SinkRequirementsTrait<JsonEventSink>
{
    static constexpr bool known = true;
    // 显式 event 模式：真实 raw-record 分发；事件时间/生产者线程由帧元数据提供。
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = field_bit(LogField::time) | field_bit(LogField::message) |
                  field_bit(LogField::thread_name) | field_bit(LogField::thread_id),
        .mode = SinkMode::raw_record,
        .time_source = TimeSource::event_time,
        .needs_producer_event_time = true,
        .needs_producer_thread = true,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

// 把单个 SinkRequirements 合并进配置阶段计划。
constexpr RecordRequirements merge_sink_requirements(RecordRequirements plan,
                                                       const SinkRequirements& req) noexcept
{
    plan.fields = plan.fields | req.fields;
    plan.needs_rendered_text = plan.needs_rendered_text ||
                               (req.mode == SinkMode::rendered_text);
    plan.needs_raw_record = plan.needs_raw_record || (req.mode == SinkMode::raw_record);
    plan.needs_event_time = plan.needs_event_time || (req.time_source == TimeSource::event_time);
    plan.needs_producer_event_time =
        plan.needs_producer_event_time || req.needs_producer_event_time;
    plan.needs_producer_thread = plan.needs_producer_thread || req.needs_producer_thread;
    plan.needs_sink_local_time =
        plan.needs_sink_local_time || (req.time_source == TimeSource::sink_local_time);
    plan.needs_multiline_metadata = plan.needs_multiline_metadata || req.needs_multiline_metadata;
    plan.adds_color = plan.adds_color || req.adds_color;
    if (static_cast<unsigned char>(req.min_level) <
        static_cast<unsigned char>(plan.min_level))
    {
        plan.min_level = req.min_level;
    }
    if (plan.needs_event_time) { plan.fields = plan.fields | field_bit(LogField::time); }
    return plan;
}

template <typename... SinkTypes>
constexpr RecordRequirements collect_sink_requirements_from(RecordRequirements plan) noexcept
{
    plan.min_level = LogLevel::error; // 临时取最大枚举，再与各 Sink min_level 取较小值
    ((plan = merge_sink_requirements(plan, SinkRequirementsTrait<SinkTypes>::value),
      plan.all_fields_known =
          plan.all_fields_known && SinkRequirementsTrait<SinkTypes>::known &&
          SinkRequirementsTrait<SinkTypes>::value.known,
      plan.has_unknown_sink = plan.has_unknown_sink ||
                              !SinkRequirementsTrait<SinkTypes>::known ||
                              !SinkRequirementsTrait<SinkTypes>::value.known),
     ...);
    if constexpr (sizeof...(SinkTypes) == 0) { plan.min_level = LogLevel::trace; }
    return plan;
}

// 配置阶段一次性求并集：Pattern 字段需求 + 全部 Sink 需求。
template <typename PatternType, typename... SinkTypes>
constexpr RecordRequirements collect_sink_requirements() noexcept
{
    RecordRequirements plan {};
    plan.fields = pattern_fields_v<PatternType>;
    plan.all_fields_known = pattern_fields_known_v<PatternType>;
    plan.needs_event_time = pattern_needs_shared_time_v<PatternType>;
    return collect_sink_requirements_from<SinkTypes...>(plan);
}

// 仅按 Sink 类型集合求并集（AsyncLoggerCore 不知道 PatternType 时使用）。
template <typename SinkListType>
struct SinkListRequirementsTrait;

template <typename... SinkTypes>
struct SinkListRequirementsTrait<SinkList<SinkTypes...>>
{
    static constexpr RecordRequirements value =
        collect_sink_requirements_from<SinkTypes...>(RecordRequirements {});
};

template <typename PatternType, typename SinkListType>
struct SinkRequirementsForList;

template <typename PatternType, typename... SinkTypes>
struct SinkRequirementsForList<PatternType, SinkList<SinkTypes...>>
{
    static constexpr RecordRequirements value =
        collect_sink_requirements<PatternType, SinkTypes...>();
};

// Step 06C-2：单一来源派生生产者帧元数据需求（保留旧名称作为兼容视图，不再独立特化）。
template <typename SinkType>
struct SinkProducerMetadataTrait
{
    static constexpr bool needs_event_time =
        SinkRequirementsTrait<SinkType>::value.needs_producer_event_time;
    static constexpr bool needs_producer_thread =
        SinkRequirementsTrait<SinkType>::value.needs_producer_thread;
};

template <typename SinkListType>
struct SinkListProducerMetadataTrait;

template <typename... SinkTypes>
struct SinkListProducerMetadataTrait<SinkList<SinkTypes...>>
{
    static constexpr bool needs_event_time =
        (SinkProducerMetadataTrait<SinkTypes>::needs_event_time || ... || false);
    static constexpr bool needs_producer_thread =
        (SinkProducerMetadataTrait<SinkTypes>::needs_producer_thread || ... || false);
    static constexpr bool needs_any_metadata = needs_event_time || needs_producer_thread;
};
