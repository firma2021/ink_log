#pragma once

#include "common.hpp"
#include "source_location.hpp"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

// Step 06C-1：可选异步帧元数据（事件时间 + 生产者线程快照）与消费端视图。
// 仅在编译期 Sinks 需求启用时写入帧；未启用路径帧布局与旧布局逐字节一致。
struct RecordMetadataView
{
    std::chrono::system_clock::time_point event_time {};
    bool has_event_time = false;
    std::uint64_t producer_thread_id = 0;
    std::string_view producer_thread_name {};
};

// Step 06B/06C-2：非拥有的单条已消费消息视图。
// - message / logger_name / producer_thread_name 是不拥有内存的 string_view；
// - source 含 source_location 或指向静态文本的 preformatted view；
// - event_time 指向当前消息元数据中的事件时间（若记录计划不需要则可为 nullptr）；
// - valid=false 表示格式化异常，raw-record Sink 不得写出半条/空壳记录；
// - 只在当前消息分发期间有效，禁止放入 SPSC / Sink 成员 / 跨消息保存。
struct LogRecordView
{
    LogLevel level = LogLevel::trace;
    std::string_view message {};
    SourceLocData source {std::string_view {}};
    std::string_view logger_name {};
    std::chrono::system_clock::time_point const* event_time = nullptr;
    std::string_view producer_thread_name {};
    std::uint64_t producer_thread_id = 0;
    bool valid = true;
};

// 生产者线程名快照容量与 ink_log::kThreadNameCapacity 一致（32B，含 NUL）。
inline constexpr std::size_t kRecordProducerThreadNameCapacity = 32;

template <bool WithEventTime, bool WithProducerThread>
struct FrameMetadataLayout
{
    static constexpr std::size_t event_time_bytes =
        WithEventTime ? sizeof(std::chrono::system_clock::time_point) : 0;
    static_assert(!WithEventTime ||
                  (sizeof(std::chrono::system_clock::time_point) <= 8 &&
                   std::is_trivially_copyable_v<std::chrono::system_clock::time_point>));
    static constexpr std::size_t producer_thread_id_bytes =
        WithProducerThread ? sizeof(std::uint64_t) : 0;
    static constexpr std::size_t producer_thread_name_bytes =
        WithProducerThread ? kRecordProducerThreadNameCapacity : 0;
    static constexpr std::size_t producer_thread_id_offset = event_time_bytes;
    static constexpr std::size_t producer_thread_name_offset =
        event_time_bytes + producer_thread_id_bytes;
    static constexpr std::size_t size =
        event_time_bytes + producer_thread_id_bytes + producer_thread_name_bytes;
};
