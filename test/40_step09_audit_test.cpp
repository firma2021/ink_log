#include "../log.hpp"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace
{
FormattedMsg make_msg(std::string_view header, std::string_view body)
{
    FormattedMsg msg {};
    msg.level = LogLevel::info;
    msg.header_len = static_cast<int>(header.size());
    msg.total_len = static_cast<int>(header.size() + body.size());
    if (!header.empty()) { std::memcpy(msg.buf, header.data(), header.size()); }
    if (!body.empty()) { std::memcpy(msg.buf + header.size(), body.data(), body.size()); }
    return msg;
}

// 旧 FileSink 路径的字节级参考实现（仍使用原始 body_has_newline 判定与
// replay_body_lines 语义），用于证明忽略末尾单个终止换行不改变任何输出。
std::string legacy_file_reference(const FormattedMsg& msg)
{
    std::string out;
    if (detail::body_has_newline(msg))
    {
        const auto header = msg.header_view();
        const auto first_body = detail::first_body_line(msg);
        out.append(header.data(), header.size());
        out.append(first_body.data(), first_body.size());
        detail::replay_body_lines(msg,
                                  [&](std::string_view h, std::string_view line)
                                  {
                                      out.append(h.data(), h.size());
                                      out.append(line.data(), line.size());
                                  });
    }
    else
    {
        out.append(msg.buf, static_cast<std::size_t>(msg.total_len));
    }
    return out;
}

std::string read_file(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string write_file_sink(const std::filesystem::path& path, const FormattedMsg& msg)
{
    std::filesystem::remove(path);
    {
        FileSink sink {path.string(), FileSink::Mode::Trunc};
        sink.write(msg, nullptr);
        sink.flush(nullptr);
    }
    auto content = read_file(path);
    std::filesystem::remove(path);
    return content;
}
} // namespace

TEST_CASE("Step09 multiline helper ignores terminal newline only", "[step09][multiline]")
{
    const auto single_no_nl = make_msg("INFO: ", "single");
    const auto single_with_nl = make_msg("INFO: ", "single\n");
    const auto internal_nl = make_msg("INFO: ", "a\nb\n");
    const auto double_trailing_nl = make_msg("INFO: ", "a\n\n");
    const auto no_header_trailing_nl = make_msg("", "a\n");

    REQUIRE_FALSE(detail::body_has_newline(single_no_nl));
    REQUIRE(detail::body_has_newline(single_with_nl));
    REQUIRE_FALSE(detail::body_has_replayable_newline(single_no_nl));
    REQUIRE_FALSE(detail::body_has_replayable_newline(single_with_nl));
    REQUIRE(detail::body_has_replayable_newline(internal_nl));
    // 两个尾换行中仍有一个属于可重放的空续行，必须保持多行路径。
    REQUIRE(detail::body_has_replayable_newline(double_trailing_nl));
    REQUIRE_FALSE(detail::body_has_replayable_newline(no_header_trailing_nl));
}

TEST_CASE("Step09 FileSink bytes unchanged after terminal-newline fast path",
          "[step09][file_sink][multiline]")
{
    const auto path = std::filesystem::temp_directory_path() / "ink_log_step09_audit.log";
    const std::string_view header = "INFO: ";
    const std::string_view bodies[] = {
        "single",
        "single\n",
        "a\nb\n",
        "a\n\n",
        "line1\nline2",
        "trailing\n",
        "",
        "\n",
    };
    for (const auto body : bodies)
    {
        const auto msg = make_msg(header, body);
        REQUIRE(write_file_sink(path, msg) == legacy_file_reference(msg));
    }
    // header_len=0 / 无 header 的直接消息路径
    const std::string_view no_header_bodies[] = {"plain", "plain\n", "x\ny\n"};
    for (const auto body : no_header_bodies)
    {
        const auto msg = make_msg({}, body);
        REQUIRE(write_file_sink(path, msg) == legacy_file_reference(msg));
    }
}

TEST_CASE("Step09 RenderedLine multiline flag follows replayable newline semantics",
          "[step09][dispatch]")
{
    const auto single_with_nl = make_msg("INFO: ", "single\n");
    const auto internal_nl = make_msg("INFO: ", "a\nb\n");
    const auto double_trailing_nl = make_msg("INFO: ", "a\n\n");

    const auto line1 = make_rendered_line(single_with_nl);
    REQUIRE_FALSE(line1.multiline);
    REQUIRE(line1.view() == "INFO: single\n");
    REQUIRE(line1.header_view() == "INFO: ");
    REQUIRE(line1.body_view() == "single\n");

    REQUIRE(make_rendered_line(internal_nl).multiline);
    REQUIRE(make_rendered_line(double_trailing_nl).multiline);
}

TEST_CASE("Step09 unified legacy raw truncation helpers agree at boundaries", "[step09][raw]")
{
    constexpr std::string_view marker = "...<truncated>";
    const auto check = [](std::string_view source, std::size_t header_len)
    {
        std::string in_place(FormattedMsg::BUFFER_SIZE, '\0');
        const auto stored =
            std::min(source.size(), static_cast<std::size_t>(FormattedMsg::BUFFER_SIZE));
        if (stored > 0) { std::memcpy(in_place.data(), source.data(), stored); }
        std::string from_view(FormattedMsg::BUFFER_SIZE, '\0');

        const auto a = ink_log_detail::legacy_raw_message_in_place(in_place.data(),
                                                                   FormattedMsg::BUFFER_SIZE,
                                                                   source.size(),
                                                                   header_len);
        const auto b = ink_log_detail::legacy_raw_message_from_view(from_view.data(),
                                                                    FormattedMsg::BUFFER_SIZE,
                                                                    source,
                                                                    header_len);
        REQUIRE(a.size == b.size);
        REQUIRE(a.truncated == b.truncated);
        REQUIRE(in_place.substr(0, a.size) == from_view.substr(0, b.size));
        return std::make_pair(a, in_place.substr(0, a.size));
    };

    // Minimal header=6，space=1017：未截断/临界/截断/尾换行边界
    for (const std::size_t len : {std::size_t {0},
                                  std::size_t {6},
                                  std::size_t {1016},
                                  std::size_t {1017},
                                  std::size_t {1018},
                                  std::size_t {2048}})
    {
        const std::string plain(len, 'x');
        const auto r1 = check(plain, 6);
        if (len <= 1017)
        {
            REQUIRE_FALSE(r1.first.truncated);
            REQUIRE(r1.first.size == len);
            REQUIRE(r1.second == plain);
        }
        else
        {
            REQUIRE(r1.first.truncated);
            REQUIRE(r1.first.size == 1002 + marker.size());
        }

        std::string with_nl = plain;
        if (!with_nl.empty()) { with_nl.back() = '\n'; }
        const auto r2 = check(with_nl, 6);
        if (len <= 1017)
        {
            REQUIRE_FALSE(r2.first.truncated);
            // 恰好占满 1023B 且尾字符为 \n 时按 legacy body_view 去掉尾换行。
            const std::size_t expected = (len > 0 && len == 1017) ? len - 1 : len;
            REQUIRE(r2.first.size == expected);
        }
        else
        {
            REQUIRE(r2.first.truncated);
            REQUIRE(r2.first.size == 1002 + marker.size());
        }
    }

    // Pattern<Message> header=0：space=1023 边界
    {
        std::string s(1023, 'a');
        auto r = check(s, 0);
        REQUIRE_FALSE(r.first.truncated);
        REQUIRE(r.first.size == 1023);
        s.back() = '\n';
        r = check(s, 0);
        REQUIRE_FALSE(r.first.truncated);
        REQUIRE(r.first.size == 1022);
        const auto long_res = check(std::string(1024, 'a'), 0);
        REQUIRE(long_res.first.truncated);
        REQUIRE(long_res.first.size == 1008 + marker.size());
        REQUIRE(long_res.second.substr(1008) == marker);
    }

    // header_len=1023（space=0，可容纳但正文为空）与 header_len=1024（不可容纳回退）
    {
        const auto fit = check("abc", 1023);
        REQUIRE(fit.first.size == 0);
        REQUIRE(fit.first.truncated);
        const auto over = check("abc", 1024);
        REQUIRE(over.first.size == 0);
        REQUIRE_FALSE(over.first.truncated);
    }
}
