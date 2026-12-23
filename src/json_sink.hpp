#pragma once

#include "common.hpp"
#include "format.hpp"
#include "record_metadata.hpp"
#include "stream_io.hpp"
#include "time.hpp"
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
// ==========================================
// JsonSink：JSON Lines 输出（每行一条记录）
//
// 定位：给日志采集器（filebeat / vector / Loki）消费的结构化输出。
// 它只改变 sink 层的表示，不触碰格式化管线与热路径。
//
//   auto logger = async_logger<"app">() | MinimalPattern {} |
//                 JsonSink {"/var/log/app.jsonl"};
//
// 两种模式：
//   - JsonSink（legacy_consumer_metadata）：保持旧 FormattedMsg 兼容路径，
//     时间戳在写出时获取，线程名为写出线程名；输出格式/转义逐字节不变。
//   - JsonEventSink（event_metadata）：真实 raw-record 分发，通过
//     write_record(LogRecordView) 读取生产者事件时间、生产者线程名与消息正文。
//
// 消息里的换行、引号、控制字符会被转义，保证一条日志正好一行。
// ==========================================
enum class JsonMetadataMode
{
    legacy_consumer_metadata,
    event_metadata,
};

template <JsonMetadataMode MetadataMode = JsonMetadataMode::legacy_consumer_metadata>
class JsonSinkT
{
public:
    static constexpr JsonMetadataMode metadata_mode = MetadataMode;

    enum class Mode
    {
        Append,
        Trunc
    };

    explicit JsonSinkT(const char* path, Mode mode = Mode::Append)
        : file(std::fopen(path, mode == Mode::Append ? "ab" : "wb"))
    {
        if (!file)
        {
            throw LogError {std::string {"JsonSink: failed to open file '"} + path + "' errno: " +
                            std::to_string(errno) + " error: " + std::strerror(errno)};
        }
    }

    ~JsonSinkT()
    {
        if (file) { std::fclose(file); }
    }

    JsonSinkT(const JsonSinkT&) = delete;
    JsonSinkT& operator=(const JsonSinkT&) = delete;
    JsonSinkT(JsonSinkT&& other) noexcept : file(std::exchange(other.file, nullptr)) {}
    JsonSinkT& operator=(JsonSinkT&& other) noexcept
    {
        if (this != &other)
        {
            if (file) { std::fclose(file); }
            file = std::exchange(other.file, nullptr);
        }
        return *this;
    }

    template <LogLevel Level>
    void write(const FormattedMsg& msg, ErrorHandler const& error_handler)
    { write_entry(msg, error_handler); }

    // 保留旧 Sink concept 兼容入口；legacy 路径输出不变，event 模式内部委托 raw-record。
    void write(const FormattedMsg& msg, ErrorHandler const& error_handler)
    { write_entry(msg, error_handler); }

    // Step 06C-2：只有显式 event_metadata 模式实现 raw-record 接口。
    template <JsonMetadataMode M = MetadataMode>
    requires (M == JsonMetadataMode::event_metadata)
    void write_record(const LogRecordView& record, ErrorHandler const& error_handler)
    { write_record_impl(record, error_handler); }

    void flush(ErrorHandler const& error_handler) noexcept { flush_stream_unlocked(file, error_handler); }

    void sync(ErrorHandler const& error_handler) noexcept
    {
        flush_stream_unlocked(file, error_handler);
        sync_file_stream(file, error_handler);
    }

private:
    // 复用线程本地缓冲区：稳定后不再分配内存。
    static std::string& buffer()
    {
        static thread_local std::string instance;
        return instance;
    }

    static void append_escaped(std::string& out, std::string_view text)
    {
        out.push_back('"');
        for (char c : text)
        {
            switch (c)
            {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (static_cast<unsigned char>(c) < 0x20)
                {
                    // 其余控制字符用 \u00XX，保证 JSON 合法
                    constexpr char hex[] = "0123456789abcdef";
                    out += "\\u00";
                    out.push_back(hex[(static_cast<unsigned char>(c) >> 4) & 0xF]);
                    out.push_back(hex[static_cast<unsigned char>(c) & 0xF]);
                }
                else
                {
                    // 0x20 以上（含 UTF-8 字节）原样保留
                    out.push_back(c);
                }
            }
        }
        out.push_back('"');
    }

    void write_entry(const FormattedMsg& msg, ErrorHandler const& error_handler)
    {
        if constexpr (MetadataMode == JsonMetadataMode::legacy_consumer_metadata)
        {
            // legacy JsonSink：保持写出时 now()/thread_name() 与 body_view 语义逐字节不变。
            if (msg.total_len == 0) { return; }
            auto body = msg.body_view();
            if (!body.empty() && body.back() == '\n') { body.remove_suffix(1); }
            write_json_impl(std::chrono::system_clock::now(),
                            msg.level,
                            ink_log::thread_name(),
                            body,
                            error_handler);
        }
        else
        {
            // 同步/直接调用 Sink 时无异步帧元数据：当前调用线程即生产者线程，
            // 当前时刻即事件发生时刻；通过同一 raw-record 实现写出。
            LogRecordView record {};
            record.level = msg.level;
            auto body = msg.body_view();
            if (!body.empty() && body.back() == '\n') { body.remove_suffix(1); }
            record.message = body;
            record.producer_thread_name = ink_log::thread_name();
            record.producer_thread_id = thread_numeric_id();
            record.event_time = nullptr; // 无帧元数据时由 write_record_impl 取当前时刻
            record.valid = msg.total_len != 0;
            write_record_impl(record, error_handler);
        }
    }

    void write_record_impl(const LogRecordView& record, ErrorHandler const& error_handler)
    {
        // 格式化异常路径视图 valid=false：不写出空壳/半条 JSON 记录。
        if (!record.valid) { return; }
        const auto time_point =
            record.event_time != nullptr ? *record.event_time
                                         : std::chrono::system_clock::now();
        write_json_impl(time_point,
                        record.level,
                        record.producer_thread_name,
                        record.message,
                        error_handler);
    }

    void write_json_impl(std::chrono::system_clock::time_point time_point,
                         LogLevel level,
                         std::string_view thread_name_value,
                         std::string_view message,
                         ErrorHandler const& error_handler)
    {
        auto& line = buffer();
        line.clear();
        line.reserve(message.size() + 128);

        line += R"({"time":")";
        char time_buf[24];
        auto* time_end = TimeFormatter::format_to(time_buf, time_point);
        line.append(time_buf, static_cast<std::size_t>(time_end - time_buf));

        line += R"(","level":")";
        line += level_name(level);

        line += R"(","thread":)";
        append_escaped(line, thread_name_value);

        line += R"(,"msg":)";
        append_escaped(line, message);
        line += "}\n";

        write_stream_unlocked(line.data(), 1, line.size(), file, error_handler);
    }

    FILE* file = nullptr;
};

using JsonSink = JsonSinkT<JsonMetadataMode::legacy_consumer_metadata>;
using JsonEventSink = JsonSinkT<JsonMetadataMode::event_metadata>;
