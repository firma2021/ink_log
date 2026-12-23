#pragma once

#include "common.hpp"
#include "format.hpp"
#include "multiline.hpp"
#include "stream_io.hpp"
#include <cstdio>
#include <cstring>
#include <string_view>
#ifdef _WIN32
    #include <io.h>
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
    #include <unistd.h>
#endif
class ConsoleSink
{
public:
    enum class ColorMode
    {
        Always, // 总是加颜色
        Auto,   // 自动检测终端（默认）
        Never   // 永远不加颜色
    };

    enum class ColorStyle
    {
        WholeLine, // 整行按级别着色（默认，quill 风格）
        HeaderOnly // 只着色 header，message 保持默认色（spdlog %^...%$ 风格）
    };

    explicit ConsoleSink(ColorMode color_mode = ColorMode::Auto,
                         ColorStyle color_style = ColorStyle::HeaderOnly)
        : color_mode(color_mode), color_style(color_style)
    { detect_color(); }

    // 编译期流选择：if constexpr 消除分支
    template <LogLevel Level>
    static FILE* stream() noexcept
    {
        if constexpr (Level <= LogLevel::warn) { return stdout; }
        else
        {
            return stderr;
        }
    }

    // 值参数流选择：异步消费端无法使用模板参数，改用运行时值选择 stdout/stderr
    static FILE* stream(LogLevel lvl) noexcept { return (lvl <= LogLevel::warn) ? stdout : stderr; }

    // 编译期版本：模板参数 Level 已知，if constexpr 直接内联
    template <LogLevel Level>
    void write(const FormattedMsg& msg, const ErrorHandler& error_handler)
    { write_impl(stream<Level>(), msg, error_handler); }

    // 异步消费端：Level 只能从 msg.level 运行时获取，用于 stdout/stderr 流选择
    void write(const FormattedMsg& msg, const ErrorHandler& error_handler)
    { write_impl(stream(msg.level), msg, error_handler); }

    void flush(const ErrorHandler& error_handler) noexcept
    {
        flush_stream(stdout, error_handler);
        flush_stream(stderr, error_handler);
    }

private:
    static bool is_terminal(FILE* fp) noexcept
    {
#if defined(_WIN32)
        return ::_isatty(::_fileno(fp)) != 0;
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
        return ::isatty(::fileno(fp)) != 0;
#else
        (void)fp;
        return false;
#endif
    }

    void detect_color()
    {
        if (color_mode == ColorMode::Auto)
        {
            color_stdout = is_terminal(stdout);
            color_stderr = is_terminal(stderr);
        }
        else
        {
            color_stdout = (color_mode == ColorMode::Always);
            color_stderr = (color_mode == ColorMode::Always);
        }
    }

    void write_impl(FILE* fp, const FormattedMsg& msg, const ErrorHandler& error_handler) const
    {
        const bool use_color = (fp == stdout) ? color_stdout : color_stderr;

        // 多行日志元数据追加（来自 Quill）
        // 当消息包含换行时，每个后续行前追加 header（时间戳+级别等）
        // 对 stack trace 等多行消息极为重要
        if (detail::body_has_replayable_newline(msg))
        {
            write_multiline(fp, msg, error_handler);
            return;
        }

        if (!use_color)
        {
            write_stream(msg.buf, 1, static_cast<std::size_t>(msg.total_len), fp, error_handler);
            return;
        }

        const auto color = level_color(msg.level);

        if (color_style == ColorStyle::WholeLine || msg.header_len == 0)
        {
            write_stream(color.data(), 1, color.size(), fp, error_handler);
            write_stream(msg.buf, 1, static_cast<std::size_t>(msg.total_len), fp, error_handler);
            constexpr auto r = color_reset();
            write_stream(r.data(), 1, r.size(), fp, error_handler);
        }
        else
        {
            write_stream(color.data(), 1, color.size(), fp, error_handler);
            write_stream(msg.buf, 1, static_cast<std::size_t>(msg.header_len), fp, error_handler);
            constexpr auto r = color_reset();
            write_stream(r.data(), 1, r.size(), fp, error_handler);
            write_stream(msg.buf + msg.header_len,
                         1,
                         static_cast<std::size_t>(msg.total_len - msg.header_len),
                         fp,
                         error_handler);
        }
    }

    // 多行消息：每行都添加 header 前缀 + 行内容（来自 Quill）
    void write_multiline(FILE* fp, const FormattedMsg& msg, const ErrorHandler& error_handler) const
    {
        const auto header_sv = msg.header_view();
        const auto body_sv = msg.body_view();
        const auto color = level_color(msg.level);
        const bool use_color = (fp == stdout) ? color_stdout : color_stderr;
        constexpr auto reset = color_reset();

        // 首行只写 body 的第一行，其余行交给 replay_body_lines 加前缀重放
        const auto first_body = detail::first_body_line(msg);

        if (use_color && color_style == ColorStyle::HeaderOnly)
        {
            write_stream(color.data(), 1, color.size(), fp, error_handler);
            write_stream(header_sv.data(), 1, header_sv.size(), fp, error_handler);
            write_stream(reset.data(), 1, reset.size(), fp, error_handler);
            write_stream(first_body.data(), 1, first_body.size(), fp, error_handler);
        }
        else if (use_color)
        {
            write_stream(color.data(), 1, color.size(), fp, error_handler);
            write_stream(header_sv.data(), 1, header_sv.size(), fp, error_handler);
            write_stream(first_body.data(), 1, first_body.size(), fp, error_handler);
            write_stream(reset.data(), 1, reset.size(), fp, error_handler);
        }
        else
        {
            write_stream(header_sv.data(), 1, header_sv.size(), fp, error_handler);
            write_stream(first_body.data(), 1, first_body.size(), fp, error_handler);
        }

        // 后续行：header 前缀 + 行内容。行拆分逻辑与 FileSink 共用。
        detail::replay_body_lines(
            msg,
            [&](std::string_view header, std::string_view line)
            {
                if (use_color && color_style == ColorStyle::HeaderOnly)
                {
                    write_stream(color.data(), 1, color.size(), fp, error_handler);
                    write_stream(header.data(), 1, header.size(), fp, error_handler);
                    write_stream(reset.data(), 1, reset.size(), fp, error_handler);
                    write_stream(line.data(), 1, line.size(), fp, error_handler);
                }
                else if (use_color)
                {
                    write_stream(color.data(), 1, color.size(), fp, error_handler);
                    write_stream(header.data(), 1, header.size(), fp, error_handler);
                    write_stream(line.data(), 1, line.size(), fp, error_handler);
                    write_stream(reset.data(), 1, reset.size(), fp, error_handler);
                }
                else
                {
                    write_stream(header.data(), 1, header.size(), fp, error_handler);
                    write_stream(line.data(), 1, line.size(), fp, error_handler);
                }
            });
    }


    ColorMode color_mode;
    ColorStyle color_style;
    bool color_stdout = false;
    bool color_stderr = false;
};
