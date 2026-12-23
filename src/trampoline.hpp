#pragma once

#include "async_core.hpp"
#include "common.hpp"
#include "format.hpp"
#include "serialize.hpp"
#include "source_location.hpp"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
// ==========================================
// trampoline：消费端格式化入口
//
// 环形缓冲区帧布局:
//   [DispatchFunction fptr         ] — 指向 trampoline 的函数指针，消费端据此分发到正确格式化逻辑
//   [uint32_t frame_size     ] — 整帧字节数（含自身），异常时可跳过当前帧继续消费
//   [padding                 ] — 对齐到 alignof(FormatterFunc) 的填充字节
//   [FormatterFunc lambda             ] — 捕获了格式化参数的闭包对象
//   [variable_length_data...] — const char*/string_view 的字符串内容
//
//   const char*/char*/string_view/std::string 内容写入变长区，lambda 仅捕获占位符，
//   避免 std::string 左值捕获产生额外堆分配；其他类型按值捕获在闭包中。
// ==========================================

template <typename SinksType,
          typename PatternType,
          LogLevel Level,
          StringLiteral Name,
          typename FormatterFunc,
          bool WithEventTime = false,
          bool WithProducerThread = false>
std::byte* trampoline(FormattedMsg& msg,
                      std::byte* record,
                      AsyncLoggerCore<SinksType>& core,
                      const std::chrono::system_clock::time_point* shared_time,
                      RecordMetadataView* metadata,
                      LogRecordView* record_view) noexcept
{
    constexpr std::size_t dispatch_fn_size = sizeof(DispatchFunction<SinksType>);
    constexpr std::size_t frame_size_offset = dispatch_fn_size; // 紧跟 DispatchFunction
    constexpr bool has_metadata = WithEventTime || WithProducerThread;

    // 读取帧大小
    const auto frame_size = load_scalar<std::uint32_t>(record + frame_size_offset);

    // lambda 位置（对齐到 alignof(FormatterFunc)，与 AsyncLogger::post 一致）；
    // 启用元数据时在 header 与 lambda 之间插入可选元数据块。
    constexpr std::size_t base_header_size = dispatch_fn_size + sizeof(std::uint32_t);
    constexpr std::size_t metadata_offset = align_up(base_header_size, alignof(std::uint64_t));
    using Layout = FrameMetadataLayout<WithEventTime, WithProducerThread>;
    constexpr std::size_t formatter_offset =
        has_metadata ? align_up(metadata_offset + Layout::size, alignof(FormatterFunc))
                     : align_up(base_header_size, alignof(FormatterFunc));
    auto* formatter_position = record + formatter_offset;
    auto& func = *std::launder(reinterpret_cast<FormatterFunc*>(formatter_position));
    constexpr bool kFillsRecordView = sink_list_uses_raw_record_v<SinksType>;

    if constexpr (kFillsRecordView)
    {
        if (record_view != nullptr)
        {
            *record_view = LogRecordView {};
            record_view->level = Level;
            record_view->logger_name = Name.view();
            record_view->valid = false;
        }
    }

    if (metadata != nullptr)
    {
        metadata->has_event_time = false;
        metadata->producer_thread_id = 0;
        metadata->producer_thread_name = {};
        if constexpr (WithEventTime)
        {
            std::chrono::system_clock::time_point tp {};
            std::memcpy(&tp, record + metadata_offset, sizeof(tp));
            metadata->event_time = tp;
            metadata->has_event_time = true;
        }
        if constexpr (WithProducerThread)
        {
            std::uint64_t id = 0;
            std::memcpy(&id,
                        record + metadata_offset + Layout::producer_thread_id_offset,
                        sizeof(id));
            metadata->producer_thread_id = id;
            const char* name_ptr =
                reinterpret_cast<const char*>(record + metadata_offset +
                                              Layout::producer_thread_name_offset);
            std::size_t len = 0;
            while (len < kRecordProducerThreadNameCapacity && name_ptr[len] != '\0') { ++len; }
            metadata->producer_thread_name = {name_ptr, len};
        }
    }

    if constexpr (kFillsRecordView)
    {
        if (record_view != nullptr && metadata != nullptr)
        {
            record_view->event_time = metadata->has_event_time ? &metadata->event_time : nullptr;
            record_view->producer_thread_id = metadata->producer_thread_id;
            record_view->producer_thread_name = metadata->producer_thread_name;
        }
    }

    SourceLocData source_out {std::string_view {}};
    // 无论格式化是否抛异常，闭包都必须析构（避免捕获的字符串等资源泄漏）。
    struct ClosureGuard
    {
        FormatterFunc* target;
        ~ClosureGuard()
        {
            if (target != nullptr) { std::destroy_at(target); }
        }
    } guard {&func};

    // 格式化错误（例如运行时格式串非法）不能传播：本函数是 noexcept，
    // 异常越过这里会直接 std::terminate。这里捕获后交给 Core 的错误回调，
    // 返回下一帧继续消费。
    try
    {
        msg.level = Level;
        msg.header_len = 0;
        char* out = msg.buf;
        auto end = func(out,
                        formatter_position + sizeof(FormatterFunc),
                        Name.view(),
                        PatternType {},
                        msg.header_len,
                        shared_time,
                        source_out,
                        core.runtime_dispatch_flags());
        msg.total_len = static_cast<int>(end - msg.buf);
        if (msg.total_len < static_cast<int>(FormattedMsg::BUFFER_SIZE) - 1)
        {
            msg.buf[msg.total_len] = '\n';
            msg.total_len++;
        }
        if constexpr (kFillsRecordView)
        {
            if (record_view != nullptr)
            {
                record_view->source = source_out;
                if (msg.total_len > 0 && msg.header_len >= 0 && msg.header_len <= msg.total_len)
                {
                    auto body = msg.body_view();
                    if (!body.empty() && body.back() == '\n') { body.remove_suffix(1); }
                    record_view->message = body;
                }
                record_view->valid = true;
            }
        }
    }
    catch (const std::exception& e)
    {
        core.report_error(e.what());
        msg.total_len = 0;
        if constexpr (kFillsRecordView)
        {
            if (record_view != nullptr)
            {
                record_view->source = source_out;
                record_view->message = {};
                record_view->valid = false;
            }
        }
    }
    catch (...)
    {
        core.report_error("AsyncLoggerCore: unknown exception during formatting");
        msg.total_len = 0;
        if constexpr (kFillsRecordView)
        {
            if (record_view != nullptr)
            {
                record_view->source = source_out;
                record_view->message = {};
                record_view->valid = false;
            }
        }
    }

    return record + frame_size;
}
