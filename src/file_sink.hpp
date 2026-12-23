#pragma once

#include "common.hpp"
#include "format.hpp"
#include "multiline.hpp"
#include "stream_io.hpp"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>
// ==========================================
// FileSink：文件输出，永远不加颜色
//
// 构造失败语义：打不开文件时抛 LogError（含 errno 与 strerror）。
// 注意管道是惰性物化的——Sink 在首次日志调用时才构造，
// 因此异常会从那条 LOG_* 语句抛出。需要在启动时尽早发现配置错误的话，
// 请在初始化阶段显式构造一次 FileSink，或把首次日志调用放到 try 中。
// ==========================================
class FileSink
{
public:
    enum class Mode
    {
        Append, // 追加（默认）
        Trunc   // 截断（清空文件后写入）
    };

    explicit FileSink(const char* path, Mode mode = Mode::Append)
        : file(std::fopen(path, mode == Mode::Append ? "ab" : "wb"))
    {
        if (!file)
        {
            throw LogError {std::string {"FileSink: failed to open file '"} + path + "' errno: " +
                            std::to_string(errno) + " error: " + std::strerror(errno)};
        }
    }

    explicit FileSink(const std::filesystem::path& path, Mode mode = Mode::Append)
        : file(std::fopen(path.string().c_str(), mode == Mode::Append ? "ab" : "wb"))
    {
        if (!file)
        {
            throw LogError {std::string {"FileSink: failed to open file '"} + path.string() +
                            "' errno: " + std::to_string(errno) +
                            " error: " + std::strerror(errno)};
        }
    }

    ~FileSink()
    {
        if (file) { std::fclose(file); }
    }

    FileSink(const FileSink&) = delete;
    FileSink& operator=(const FileSink&) = delete;

    FileSink(FileSink&& other) noexcept : file(std::exchange(other.file, nullptr)) {}

    FileSink& operator=(FileSink&& other) noexcept
    {
        if (this != &other)
        {
            if (file) { std::fclose(file); }
            file = std::exchange(other.file, nullptr);
        }
        return *this;
    }

    // 编译期版本（FileSink 所有级别写入同一文件，无需 if constexpr 分支）
    template <LogLevel Level>
    void write(const FormattedMsg& msg, const ErrorHandler& error_handler)
    { write_impl(msg, error_handler); }

    // 异步消费端重载（编译期 Level 对 FileSink 无额外优化，实现相同）
    void write(const FormattedMsg& msg, const ErrorHandler& error_handler)
    { write_impl(msg, error_handler); }

    void flush(const ErrorHandler& error_handler) noexcept
    { flush_stream_unlocked(file, error_handler); }

    void sync(const ErrorHandler& error_handler) noexcept
    {
        flush_stream_unlocked(file, error_handler);
        sync_file_stream(file, error_handler);
    }

private:
    void write_impl(const FormattedMsg& msg, const ErrorHandler& error_handler) const
    {
        // FileSink 独占 FILE*，使用无锁写入跳过 FILE* 内部锁（来自 Chronicle）
        if (detail::body_has_replayable_newline(msg))
        {
            // 首行：header + body 的第一行，其余行由 replay_body_lines 重放
            const auto header = msg.header_view();
            const auto first_body = detail::first_body_line(msg);
            write_stream_unlocked(header.data(), 1, header.size(), file, error_handler);
            write_stream_unlocked(first_body.data(), 1, first_body.size(), file, error_handler);

            // 后续行：header 前缀 + 行内容。行拆分逻辑与 ConsoleSink 共用。
            detail::replay_body_lines(
                msg,
                [&](std::string_view header, std::string_view line)
                {
                    write_stream_unlocked(header.data(), 1, header.size(), file, error_handler);
                    write_stream_unlocked(line.data(), 1, line.size(), file, error_handler);
                });
        }
        else
        {
            write_stream_unlocked(msg.buf,
                                  1,
                                  static_cast<std::size_t>(msg.total_len),
                                  file,
                                  error_handler);
        }
    }

private:
    FILE* file;
};
