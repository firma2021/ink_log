#pragma once

#include "common.hpp"
#include "format.hpp"
#include "record_metadata.hpp"
#include <tuple>
#include <type_traits>
// ==========================================
// SinkList：编译期 Sink 类型列表
// 用法: SinkList<ConsoleSink>, SinkList<ConsoleSink, FileSink>
// ==========================================
template <typename... SinkTypes>
struct SinkList
{};

// 从 SinkList 提取 std::tuple 类型
template <typename SinkListType>
struct SinkTupleOf;

template <typename... SinkTypes>
struct SinkTupleOf<SinkList<SinkTypes...>>
{
    using type = std::tuple<SinkTypes...>;
};

template <typename SinkListType>
using SinkTuple_t = typename SinkTupleOf<SinkListType>::type;

// 编译期写单个 Sink：优先匹配 write<Level>(msg, handler) 模板，否则退化为 write(msg, handler)
template <LogLevel Level, typename Sink>
void sink_write(Sink& sink, const FormattedMsg& msg, ErrorHandler const& handler)
{
    if constexpr (requires { sink.template write<Level>(msg, handler); })
    {
        sink.template write<Level>(msg, handler);
    }
    else
    {
        sink.write(msg, handler);
    }
}

template <LogLevel Level, typename Tuple>
void write_all_sinks(Tuple& sinks, const FormattedMsg& msg, ErrorHandler const& handler)
{
    std::apply([&](auto&... s) { (sink_write<Level>(s, msg, handler), ...); }, sinks);
}

template <typename Tuple>
void write_all_sinks_runtime(Tuple& sinks, const FormattedMsg& msg, ErrorHandler const& handler)
{
    std::apply([&](auto&... s) { (s.write(msg, handler), ...); }, sinks);
}

// Step 06C-1：事件元数据感知的 Sink（显式提供 write(meta, msg, handler)）优先接收
// RecordMetadataView；其他 Sink 保持旧 write(FormattedMsg, handler) 调用方式。
template <typename SinkType>
concept RecordMetadataSink = requires (SinkType& sink,
                                      const RecordMetadataView& meta,
                                      const FormattedMsg& msg,
                                      ErrorHandler const& handler) {
    { sink.write(meta, msg, handler) } -> std::same_as<void>;
};

template <typename Tuple>
struct TupleHasRecordMetadataSink;

template <typename... SinkTypes>
struct TupleHasRecordMetadataSink<std::tuple<SinkTypes...>>
    : std::bool_constant<(RecordMetadataSink<SinkTypes> || ...)>
{};

template <typename Tuple>
inline constexpr bool tuple_has_record_metadata_sink_v =
    TupleHasRecordMetadataSink<Tuple>::value;

template <typename SinkType>
void sink_write_runtime_meta(SinkType& sink,
                             const FormattedMsg& msg,
                             const RecordMetadataView& meta,
                             ErrorHandler const& handler)
{
    if constexpr (RecordMetadataSink<SinkType>) { sink.write(meta, msg, handler); }
    else { sink.write(msg, handler); }
}

template <typename Tuple>
void write_all_sinks_runtime(Tuple& sinks,
                             const FormattedMsg& msg,
                             const RecordMetadataView& meta,
                             ErrorHandler const& handler)
{
    std::apply([&](auto&... s) { (sink_write_runtime_meta(s, msg, meta, handler), ...); },
               sinks);
}

template <typename Tuple>
void flush_all_sinks(Tuple& sinks, ErrorHandler const& handler)
{
    std::apply([&](auto&... s) { (s.flush(handler), ...); }, sinks);
}

// Step 07A：sync 优先调用 Sink::sync(handler)，旧 Sink 仅实现 flush 时退化为 flush。
template <typename SinkType>
void sink_sync(SinkType& sink, ErrorHandler const& handler)
{
    if constexpr (requires { sink.sync(handler); })
    {
        sink.sync(handler);
    }
    else
    {
        sink.flush(handler);
    }
}

template <typename Tuple>
void sync_all_sinks(Tuple& sinks, ErrorHandler const& handler)
{
    std::apply([&](auto&... s) { (sink_sync(s, handler), ...); }, sinks);
}

// 前向声明
class ConsoleSink;
class FileSink;

// 默认 Sink 列表：仅 ConsoleSink
using DefaultSinks = SinkList<ConsoleSink>;

// ==========================================
// Sink concept：任何具有 write(msg) / flush() 的类型都是 Sink
// ==========================================
// Sink concept：任何具有 write(msg, handler) / flush(handler) 的类型都是 Sink
// ==========================================
template <typename SinkType>
concept Sink = requires (SinkType sink, const FormattedMsg& msg, ErrorHandler const& handler) {
    { sink.write(msg, handler) } -> std::same_as<void>;
    { sink.flush(handler) } -> std::same_as<void>;
};
