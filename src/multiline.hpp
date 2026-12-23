#pragma once

#include "format.hpp"
#include <cstring>
#include <string_view>
// ==========================================
// 多行消息的行前缀重放
//
// 日志消息可能包含换行（异常堆栈、格式化后的多行文本）。若只输出一次
// header，后续行就没有时间/级别/位置前缀，排查时难以归属到具体记录。
// 因此首行输出完整消息，之后每一行都重新加上 header 前缀。
//
// ConsoleSink 与 FileSink 都需要这套逻辑，差异仅在于"如何写一段字节"
// （前者要按颜色逐段包裹，后者用无锁 fwrite）。这里把差异收敛成一个
// 写入回调，循环本身只保留一份。
// ==========================================
namespace detail
{

// 判断消息体是否含任意换行（保留给直接调用/单测的诊断语义）。
[[nodiscard]] inline bool body_has_newline(const FormattedMsg& msg) noexcept
{
    if (msg.header_len <= 0) { return false; }
    const auto* body = msg.buf + msg.header_len;
    const auto body_len = static_cast<std::size_t>(msg.total_len - msg.header_len);
    return std::memchr(body, '\n', body_len) != nullptr;
}

// 是否需要在多行路径中重放后续行：正文末尾的单个换行只是行终止符，不会产生
// 额外的一行（replay_body_lines 对单独尾换行不写出任何后续行）。忽略该终止
// 换行后仍存在内部换行时才需要拆分 header/body 分多次写入，避免所有普通
// 单行日志都走多行路径从而每条额外多一次 fwrite。
[[nodiscard]] inline bool body_has_replayable_newline(const FormattedMsg& msg) noexcept
{
    if (msg.header_len <= 0 || msg.total_len <= msg.header_len) { return false; }
    const auto* body = msg.buf + msg.header_len;
    auto body_len = static_cast<std::size_t>(msg.total_len - msg.header_len);
    if (body_len > 0 && body[body_len - 1] == '\n') { --body_len; }
    return body_len > 0 && std::memchr(body, '\n', body_len) != nullptr;
}

// 逐行重放。
//
// write_line(header, line) 每遇到 body 中一个换行之后的"下一行"调用一次：
//   - header 为本条消息的前缀视图
//   - line 为本行内容，含行尾换行符（若有）
//
// 语义：
//   - 只处理 body（header_len 之后的部分）
//   - 末尾若是单独一个换行，不产生空行
//   - 行长度包含该行的 '\n'，保证换行符原样保留
//   - 每一行恰好被重放一次，不跳行、不重复
template <typename WriteLine>
void replay_body_lines(const FormattedMsg& msg, WriteLine&& write_line)
{
    const auto header = msg.header_view();
    const auto body = msg.body_view();

    std::size_t line_begin = 0;
    while (line_begin < body.size())
    {
        const auto nl = body.find('\n', line_begin);
        if (nl == std::string_view::npos) { break; } // 最后一行没有换行符：它已随首行输出

        line_begin = nl + 1;
        if (line_begin >= body.size()) { break; } // 末尾换行，没有后续行

        const auto line_end_nl = body.find('\n', line_begin);
        const std::size_t line_len = (line_end_nl == std::string_view::npos)
                                         ? body.size() - line_begin
                                         : line_end_nl - line_begin + 1;
        write_line(header, body.substr(line_begin, line_len));

        // 下一次从本行之后开始；若本行没有换行符，说明已是最后一行
        if (line_end_nl == std::string_view::npos) { break; }
        line_begin = line_end_nl; // 下次循环的 find 会从这里的 '\n' 重新开始
    }
}

// 首行内容：body 到第一个换行（含）为止。
//
// 多行输出必须只写首行：后续行由 replay_body_lines 单独加前缀重放。
// 若这里写整个 body，其余行会出现两次。
[[nodiscard]] inline std::string_view first_body_line(const FormattedMsg& msg) noexcept
{
    const auto body = msg.body_view();
    const auto nl = body.find('\n');
    return (nl == std::string_view::npos) ? body : body.substr(0, nl + 1);
}

} // namespace detail
