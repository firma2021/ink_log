#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <fstream>
#include <string>
#include "../log.hpp"
#include "test_sinks.hpp"
#include "test_temp_path.hpp"

// ==========================================
// ConsoleSink stream 选择
// ==========================================

TEST_CASE("ConsoleSink stream<Level> template", "[console_sink]")
{
    // trace~warn → stdout
    REQUIRE(ConsoleSink::stream<LogLevel::trace>() == stdout);
    REQUIRE(ConsoleSink::stream<LogLevel::debug>() == stdout);
    REQUIRE(ConsoleSink::stream<LogLevel::info>() == stdout);
    REQUIRE(ConsoleSink::stream<LogLevel::warn>() == stdout);
    // error → stderr
    REQUIRE(ConsoleSink::stream<LogLevel::error>() == stderr);
}

TEST_CASE("ConsoleSink stream runtime", "[console_sink]")
{
    REQUIRE(ConsoleSink::stream(LogLevel::trace) == stdout);
    REQUIRE(ConsoleSink::stream(LogLevel::debug) == stdout);
    REQUIRE(ConsoleSink::stream(LogLevel::info) == stdout);
    REQUIRE(ConsoleSink::stream(LogLevel::warn) == stdout);
    REQUIRE(ConsoleSink::stream(LogLevel::error) == stderr);
}

// ==========================================
// ConsoleSink ColorMode
// ==========================================

TEST_CASE("ConsoleSink ColorMode::Never", "[console_sink]")
{
    ConsoleSink sink{ConsoleSink::ColorMode::Never, ConsoleSink::ColorStyle::HeaderOnly};
    // 不崩溃即可
    FormattedMsg msg;
    msg.level = LogLevel::info;
    msg.header_len = 0;
    std::memcpy(msg.buf, "test", 4);
    msg.total_len = 4;
    sink.write(msg, nullptr);
    sink.flush(nullptr);
}

TEST_CASE("ConsoleSink ColorMode::Always WholeLine", "[console_sink]")
{
    ConsoleSink sink{ConsoleSink::ColorMode::Always, ConsoleSink::ColorStyle::WholeLine};
    FormattedMsg msg;
    msg.level = LogLevel::error;
    msg.header_len = 0;
    std::memcpy(msg.buf, "error msg", 9);
    msg.total_len = 9;
    sink.write(msg, nullptr);
}

TEST_CASE("ConsoleSink multiline message", "[console_sink]")
{
    ConsoleSink sink{ConsoleSink::ColorMode::Never, ConsoleSink::ColorStyle::HeaderOnly};
    FormattedMsg msg;
    msg.level = LogLevel::info;
    msg.header_len = 6; // "INFO: "
    std::memcpy(msg.buf, "INFO: line1\nline2\nline3", 22);
    msg.total_len = 22;
    sink.write(msg, nullptr);
    // 不崩溃即可，验证多行消息写入逻辑
}

TEST_CASE("ConsoleSink multiline with color HeaderOnly", "[console_sink]")
{
    ConsoleSink sink{ConsoleSink::ColorMode::Always, ConsoleSink::ColorStyle::HeaderOnly};
    FormattedMsg msg;
    msg.level = LogLevel::warn;
    msg.header_len = 6;
    std::memcpy(msg.buf, "WARN: first\nsecond\nthird", 23);
    msg.total_len = 23;
    sink.write(msg, nullptr);
}

TEST_CASE("ConsoleSink multiline with color WholeLine", "[console_sink]")
{
    ConsoleSink sink{ConsoleSink::ColorMode::Always, ConsoleSink::ColorStyle::WholeLine};
    FormattedMsg msg;
    msg.level = LogLevel::error;
    msg.header_len = 7;
    std::memcpy(msg.buf, "ERROR: first\nsecond", 19);
    msg.total_len = 19;
    sink.write(msg, nullptr);
}

// ==========================================
// FileSink
// ==========================================

TEST_CASE("FileSink create and write", "[file_sink]")
{
    const std::string path = ink_log_test::unique_temp_path("file_create", "file.log");

    {
        FileSink sink{path.c_str()};
        FormattedMsg msg;
        msg.level = LogLevel::info;
        msg.header_len = 0;
        std::memcpy(msg.buf, "file test", 9);
        msg.total_len = 9;
        sink.write(msg, nullptr);
        sink.flush(nullptr);
    }

    // 读取文件验证（sink 已关闭）
    std::ifstream f{path};
    REQUIRE(f.is_open());
    std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    REQUIRE(content.find("file test") != std::string::npos);
    f.close();
    ink_log_test::cleanup_temp_path(path);
}

TEST_CASE("FileSink Trunc mode", "[file_sink]")
{
    const std::string path = ink_log_test::unique_temp_path("file_trunc", "file.log");

    // 先写入内容
    {
        FileSink sink{path.c_str(), FileSink::Mode::Append};
        FormattedMsg msg;
        msg.level = LogLevel::info;
        msg.header_len = 0;
        std::memcpy(msg.buf, "old content", 11);
        msg.total_len = 11;
        sink.write(msg, nullptr);
        sink.flush(nullptr);
    }

    // Trunc 模式重新打开
    {
        FileSink sink{path.c_str(), FileSink::Mode::Trunc};
        FormattedMsg msg;
        msg.level = LogLevel::info;
        msg.header_len = 0;
        std::memcpy(msg.buf, "new content", 11);
        msg.total_len = 11;
        sink.write(msg, nullptr);
        sink.flush(nullptr);
    }

    std::ifstream f{path};
    std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    REQUIRE(content.find("new content") != std::string::npos);
    REQUIRE(content.find("old content") == std::string::npos);
    f.close();
    ink_log_test::cleanup_temp_path(path);
}

TEST_CASE("FileSink Append mode", "[file_sink]")
{
    const std::string path = ink_log_test::unique_temp_path("file_append", "file.log");

    {
        FileSink sink{path.c_str(), FileSink::Mode::Append};
        FormattedMsg msg;
        msg.level = LogLevel::info;
        msg.header_len = 0;
        std::memcpy(msg.buf, "first", 5);
        msg.total_len = 5;
        sink.write(msg, nullptr);
        sink.flush(nullptr);
    }

    {
        FileSink sink{path.c_str(), FileSink::Mode::Append};
        FormattedMsg msg;
        msg.level = LogLevel::info;
        msg.header_len = 0;
        std::memcpy(msg.buf, "second", 6);
        msg.total_len = 6;
        sink.write(msg, nullptr);
        sink.flush(nullptr);
    }

    std::ifstream f{path};
    std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    REQUIRE(content.find("first") != std::string::npos);
    REQUIRE(content.find("second") != std::string::npos);
    f.close();
    ink_log_test::cleanup_temp_path(path);
}

TEST_CASE("FileSink move constructible", "[file_sink]")
{
    const std::string path = ink_log_test::unique_temp_path("file_move", "file.log");
    {
        FileSink sink1{path.c_str()};
        FileSink sink2{std::move(sink1)};

        FormattedMsg msg;
        msg.level = LogLevel::info;
        msg.header_len = 0;
        std::memcpy(msg.buf, "moved", 5);
        msg.total_len = 5;
        sink2.write(msg, nullptr);
        sink2.flush(nullptr);
    }
    {
        std::ifstream f{path};
        std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        REQUIRE(content.find("moved") != std::string::npos);
    }
    ink_log_test::cleanup_temp_path(path);
}

TEST_CASE("FileSink move assignable", "[file_sink]")
{
    const std::string path1 = ink_log_test::unique_temp_path("file_move1", "file1.log");
    const std::string path2 = ink_log_test::unique_temp_path("file_move2", "file2.log");
    {
        FileSink sink1{path1.c_str()};
        FileSink sink2{path2.c_str()};
        sink2 = std::move(sink1);

        FormattedMsg msg;
        msg.level = LogLevel::info;
        msg.header_len = 0;
        std::memcpy(msg.buf, "assigned", 8);
        msg.total_len = 8;
        sink2.write(msg, nullptr);
        sink2.flush(nullptr);
    }
    {
        std::ifstream f{path1};
        std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        REQUIRE(content.find("assigned") != std::string::npos);
    }
    ink_log_test::cleanup_temp_path(path1);
    ink_log_test::cleanup_temp_path(path2);
}

TEST_CASE("FileSink multiline message", "[file_sink]")
{
    const std::string path = ink_log_test::unique_temp_path("file_multiline", "file.log");

    {
        FileSink sink{path.c_str()};
        FormattedMsg msg;
        msg.level = LogLevel::info;
        msg.header_len = 6;
        std::memcpy(msg.buf, "INFO: line1\nline2\nline3", 22);
        msg.total_len = 22;
        sink.write(msg, nullptr);
        sink.flush(nullptr);
    }

    std::ifstream f{path};
    std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    // 多行消息应该输出（至少包含首行完整内容）
    REQUIRE(content.find("INFO: line1") != std::string::npos);
    f.close();
    ink_log_test::cleanup_temp_path(path);
}

TEST_CASE("FileSink invalid path throws LogError", "[file_sink]")
{
    const auto dir = ink_log_test::unique_temp_dir("file_bad_path");
    const auto bad_path = (dir / "missing_subdir" / "impossible_file.log").string();
    REQUIRE_THROWS_AS(FileSink{bad_path.c_str()}, LogError);
    ink_log_test::cleanup_temp_path(bad_path);
}

// ==========================================
// FileSink with filesystem::path
// ==========================================

TEST_CASE("FileSink with std::filesystem::path", "[file_sink]")
{
    const std::string path_str = ink_log_test::unique_temp_path("file_fs_path", "file.log");
    std::filesystem::path path = path_str;

    {
        FileSink sink{path};
        FormattedMsg msg;
        msg.level = LogLevel::info;
        msg.header_len = 0;
        std::memcpy(msg.buf, "fs_path", 7);
        msg.total_len = 7;
        sink.write(msg, nullptr);
        sink.flush(nullptr);
    }

    std::ifstream f{path.string().c_str()};
    std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    REQUIRE(content.find("fs_path") != std::string::npos);
    f.close();
    ink_log_test::cleanup_temp_path(path_str);
}

// ==========================================
// RotatingFileSink
// ==========================================

TEST_CASE("RotatingFileSink basic creation", "[rotating_sink]")
{
    const auto dir = ink_log_test::unique_temp_dir("rotate_basic");
    const std::filesystem::path log_path = dir / "rotate.log";

    {
        RotatingFileSink sink{log_path};
        FormattedMsg msg;
        msg.level = LogLevel::info;
        msg.header_len = 0;
        std::memcpy(msg.buf, "rotating test", 13);
        msg.total_len = 13;
        sink.write(msg, nullptr);
        sink.flush(nullptr);
    }
    ink_log_test::cleanup_temp_path(log_path.string());
}

TEST_CASE("RotatingFileSink with small max_file_size triggers rotation", "[rotating_sink]")
{
    const auto dir = ink_log_test::unique_temp_dir("rotate_small");
    const std::filesystem::path log_path = dir / "rotate.log";

    RotatingFileSink::Config cfg;
    cfg.max_file_size = 200;     // 很小的文件大小
    cfg.max_backup_files = 3;

    {
        RotatingFileSink sink{log_path, cfg};
        for (int i = 0; i < 50; ++i)
        {
            FormattedMsg msg;
            msg.level = LogLevel::info;
            msg.header_len = 0;
            auto text = std::format("message number {:04d}", i);
            auto len = std::min(text.size(), FormattedMsg::BUFFER_SIZE - 1);
            std::memcpy(msg.buf, text.c_str(), len);
            msg.total_len = static_cast<int>(len);
            sink.write(msg, nullptr);
        }
        sink.flush(nullptr);
    }

    // 应该产生了多个文件
    bool found_backup = false;
    for (int i = 1; i <= 5; ++i)
    {
        auto p = dir / std::format("rotate-{}.log", i);
        if (std::filesystem::exists(p))
        {
            found_backup = true;
            std::filesystem::remove(p);
        }
    }
    // 至少存在一个备份文件（取决于写入量）
    // 由于 max_file_size 很小，很可能触发轮转
    REQUIRE(found_backup);
    ink_log_test::cleanup_temp_path(log_path.string());
}

TEST_CASE("RotatingFileSink move constructible", "[rotating_sink]")
{
    const auto dir = ink_log_test::unique_temp_dir("rotate_move");
    const std::filesystem::path log_path = dir / "rotate.log";

    {
        RotatingFileSink sink1{log_path};
        RotatingFileSink sink2{std::move(sink1)};

        FormattedMsg msg;
        msg.level = LogLevel::info;
        msg.header_len = 0;
        std::memcpy(msg.buf, "moved", 5);
        msg.total_len = 5;
        sink2.write(msg, nullptr);
    }
    ink_log_test::cleanup_temp_path(log_path.string());
}

TEST_CASE("RotatingFileSink path without filename throws", "[rotating_sink]")
{
    const auto no_filename = ink_log_test::trailing_separator_temp_path();
    REQUIRE_THROWS_AS(RotatingFileSink{no_filename}, LogError);
}

// ==========================================
// StringSink 测试辅助类
// ==========================================

TEST_CASE("StringSink default constructed is no-op", "[string_sink]")
{
    StringSink sink;
    FormattedMsg msg;
    msg.level = LogLevel::info;
    msg.header_len = 0;
    std::memcpy(msg.buf, "noop", 4);
    msg.total_len = 4;
    // 不崩溃即可
    sink.write(msg, nullptr);
    sink.flush(nullptr);
}

TEST_CASE("StringSink view returns content", "[string_sink]")
{
    std::string buf;
    StringSink sink{buf};
    REQUIRE(sink.view().empty());

    FormattedMsg msg;
    msg.level = LogLevel::info;
    msg.header_len = 0;
    std::memcpy(msg.buf, "test", 4);
    msg.total_len = 4;
    sink.write(msg, nullptr);
    REQUIRE(sink.view() == "test");
}

TEST_CASE("StringSink default view is empty", "[string_sink]")
{
    StringSink sink;
    REQUIRE(sink.view().empty());
}

// ==========================================
// 多行消息：每行都必须带 header 前缀，且不能重复或跳行
// ==========================================

TEST_CASE("replay_body_lines prefixes every line exactly once", "[multiline]")
{
    auto build = [](std::string_view body)
    {
        FormattedMsg m;
        constexpr std::string_view header = "H: ";
        std::memcpy(m.buf, header.data(), header.size());
        std::memcpy(m.buf + header.size(), body.data(), body.size());
        m.header_len = static_cast<int>(header.size());
        m.total_len = static_cast<int>(header.size() + body.size());
        return m;
    };

    auto replay = [](const FormattedMsg& m)
    {
        std::string out;
        detail::replay_body_lines(m, [&](std::string_view h, std::string_view line)
                                  { out += h; out += line; });
        return out;
    };

    // 两行：第二行带前缀（第一行由调用方输出，此处不出现）
    REQUIRE(replay(build("line1\nline2")) == "H: line2");
    // 三行：后续两行都带前缀，且各出现一次
    REQUIRE(replay(build("a\nb\nc")) == "H: b\nH: c");
    // 四行
    REQUIRE(replay(build("a\nb\nc\nd")) == "H: b\nH: c\nH: d");
    // 末尾换行：没有额外的空行
    REQUIRE(replay(build("a\n")) == "");
    REQUIRE(replay(build("a\nb\n")) == "H: b\n");
    // 单行：没有任何重放
    REQUIRE(replay(build("single")) == "");
}

TEST_CASE("first_body_line stops at the first newline", "[multiline]")
{
    auto build = [](std::string_view body)
    {
        FormattedMsg m;
        constexpr std::string_view header = "H: ";
        std::memcpy(m.buf, header.data(), header.size());
        std::memcpy(m.buf + header.size(), body.data(), body.size());
        m.header_len = static_cast<int>(header.size());
        m.total_len = static_cast<int>(header.size() + body.size());
        return m;
    };

    REQUIRE(detail::first_body_line(build("a\nb\nc")) == "a\n");
    REQUIRE(detail::first_body_line(build("a\n")) == "a\n");
    REQUIRE(detail::first_body_line(build("single")) == "single");
}

TEST_CASE("body_has_newline detects multiline bodies", "[multiline]")
{
    auto build = [](std::string_view body)
    {
        FormattedMsg m;
        constexpr std::string_view header = "H: ";
        std::memcpy(m.buf, header.data(), header.size());
        std::memcpy(m.buf + header.size(), body.data(), body.size());
        m.header_len = static_cast<int>(header.size());
        m.total_len = static_cast<int>(header.size() + body.size());
        return m;
    };

    REQUIRE_FALSE(detail::body_has_newline(build("single")));
    REQUIRE(detail::body_has_newline(build("a\nb")));
    REQUIRE(detail::body_has_newline(build("a\n")));
}

TEST_CASE("FileSink writes every line once with header", "[multiline][file_sink]")
{
    const std::string path = ink_log_test::unique_temp_path("multiline", "multiline.log");
    {
        auto lg = sync_logger<ThreadSafe::False, "ml">() | MinimalPattern {} |
                  FileSink {path.c_str()};
        LOG_INFO(lg, "line1\nline2\nline3");
        lg.flush();
    }
    {
        std::ifstream in(path);
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

        // 三行各出现一次，且每行都带 "INFO: " 前缀
        REQUIRE(content == "INFO: line1\nINFO: line2\nINFO: line3\n");
    }
    ink_log_test::cleanup_temp_path(path);
}
