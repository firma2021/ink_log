#include "../log.hpp"
#include "test_sinks.hpp"
#include "test_temp_path.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cstdio>

TEST_CASE("SyncLogger compiles and logs with MinimalPattern", "[sync_logger]")
{
    auto logger = sync_logger<ThreadSafe::False, "test">() | MinimalPattern {} |
                  ConsoleSink {ConsoleSink::ColorMode::Never, ConsoleSink::ColorStyle::HeaderOnly};
    LOG_INFO(logger, "hello {}", 42);
    LOG_DEBUG(logger, "debug msg");
    LOG_WARN(logger, "warn {}", "msg");
    LOG_ERROR(logger, "error");
}

TEST_CASE("SyncLogger with DefaultPattern", "[sync_logger]")
{
    auto logger = sync_logger<ThreadSafe::False, "default_test">() | DefaultPattern {} |
                  ConsoleSink {ConsoleSink::ColorMode::Never, ConsoleSink::ColorStyle::HeaderOnly};
    LOG_INFO(logger, "default pattern test");
}

TEST_CASE("SyncLogger with FullPattern", "[sync_logger]")
{
    auto logger = sync_logger<ThreadSafe::False, "full_test">() | FullPattern {} |
                  ConsoleSink {ConsoleSink::ColorMode::Never, ConsoleSink::ColorStyle::HeaderOnly};
    LOG_INFO(logger, "full pattern test");
}

TEST_CASE("SyncLogger with ConsoleSink colored", "[sync_logger]")
{
    auto logger = sync_logger<ThreadSafe::False, "color_test">() | DefaultPattern {} |
                  ConsoleSink {ConsoleSink::ColorMode::Always, ConsoleSink::ColorStyle::HeaderOnly};
    LOG_INFO(logger, "colored output");
    LOG_ERROR(logger, "colored error");
}

TEST_CASE("SyncLogger with FileSink", "[sync_logger]")
{
    const std::string path = ink_log_test::unique_temp_path("sync_file", "file.log");
    {
        auto logger = sync_logger<ThreadSafe::False, "file_test">() | DefaultPattern {} |
                      FileSink {path.c_str()};
        LOG_INFO(logger, "file output - no ANSI codes");
        LOG_ERROR(logger, "file error - no ANSI codes");
        logger.flush();
    }
    ink_log_test::cleanup_temp_path(path);
}

TEST_CASE("SyncLogger all log levels", "[sync_logger]")
{
    auto logger = sync_logger<ThreadSafe::False, "levels">() | MinimalPattern {} |
                  MinLevel {LogLevel::trace} | ConsoleSink {ConsoleSink::ColorMode::Never};
    LOG_TRACE(logger, "trace");
    LOG_DEBUG(logger, "debug");
    LOG_INFO(logger, "info");
    LOG_WARN(logger, "warn");
    LOG_ERROR(logger, "error");
}

TEST_CASE("SyncLogger thread-safe mode", "[sync_logger]")
{
    auto logger = sync_logger<ThreadSafe::True, "mt_test">() | MinimalPattern {} |
                  ConsoleSink {ConsoleSink::ColorMode::Never};
    LOG_INFO(logger, "thread-safe log");
}

TEST_CASE("SyncLogger with various argument types", "[sync_logger]")
{
    auto logger = sync_logger<ThreadSafe::False, "args">() | MinimalPattern {} |
                  ConsoleSink {ConsoleSink::ColorMode::Never};

    // int
    LOG_INFO(logger, "int: {}", 42);
    // double
    LOG_INFO(logger, "double: {}", 3.14);
    // string literal
    LOG_INFO(logger, "cstr: {}", "hello");
    // std::string
    std::string s = "world";
    LOG_INFO(logger, "string: {}", s);
    // string_view
    std::string_view sv = "view";
    LOG_INFO(logger, "sv: {}", sv);
    // mixed
    LOG_INFO(logger, "mixed: {} {} {} {}", 1, 2.0, "three", std::string("four"));
}

TEST_CASE("SyncLogger single-thread vs multi-thread engine", "[sync_logger]")
{
    auto st_log = sync_logger<ThreadSafe::False, "st">() | MinimalPattern {} |
                  ConsoleSink {ConsoleSink::ColorMode::Never};
    auto mt_log = sync_logger<ThreadSafe::True, "mt">() | MinimalPattern {} |
                  ConsoleSink {ConsoleSink::ColorMode::Never};
    LOG_INFO(st_log, "single-threaded");
    LOG_INFO(mt_log, "multi-threaded");
}

TEST_CASE("ConsoleSink whole-line vs header-only coloring", "[sync_logger][sink]")
{
    // HeaderOnly: header colored, message plain
    auto header_logger =
        sync_logger<ThreadSafe::False, "header_color">() | DefaultPattern {} |
        ConsoleSink {ConsoleSink::ColorMode::Always, ConsoleSink::ColorStyle::HeaderOnly};
    LOG_INFO(header_logger, "header colored, this plain");
    LOG_ERROR(header_logger, "error header colored");

    // WholeLine: entire line colored
    auto whole_logger =
        sync_logger<ThreadSafe::False, "whole_color">() | DefaultPattern {} |
        ConsoleSink {ConsoleSink::ColorMode::Always, ConsoleSink::ColorStyle::WholeLine};
    LOG_INFO(whole_logger, "whole line colored");
}

TEST_CASE("SyncLogger with multiple sinks", "[sync_logger][multi_sink]")
{
    const std::string path = ink_log_test::unique_temp_path("sync_multi", "multi.log");
    {
        // ConsoleSink + FileSink：连续 | 追加实现多路扇出
        auto multi_logger = sync_logger<ThreadSafe::False, "multi">() | DefaultPattern {} |
                            ConsoleSink {ConsoleSink::ColorMode::Never} |
                            FileSink {path.c_str()};
        LOG_INFO(multi_logger, "output to both console and file");
        LOG_ERROR(multi_logger, "error to both");
        multi_logger.flush();
    }
    ink_log_test::cleanup_temp_path(path);
}

TEST_CASE("FormattedMsg view methods", "[sync_logger][formatted_msg]")
{
    FormattedMsg msg;
    const char* text = "[2024-01-01] [ERROR] something broke";
    auto len = std::strlen(text);
    std::memcpy(msg.buf, text, len);
    msg.total_len = static_cast<int>(len);
    msg.header_len = 21; // position of "something broke"
    msg.level = LogLevel::error;

    REQUIRE(msg.view() == std::string_view(text));
    REQUIRE(msg.header_view() == std::string_view("[2024-01-01] [ERROR] "));
    REQUIRE(msg.body_view() == std::string_view("something broke"));
}

// ============================================================
// StringSink 内容断言测试
// ============================================================

TEST_CASE("StringSink MinimalPattern output content", "[sync_logger][string_sink]")
{
    std::string buf;
    auto logger =
        sync_logger<ThreadSafe::False, "str_test1">() | MinimalPattern {} | StringSink {buf};

    LOG_INFO(logger, "hello {}", 42);
    REQUIRE(buf.find("INFO: hello 42") != std::string::npos);
}

TEST_CASE("StringSink level names are correct", "[sync_logger][string_sink]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::False, "str_test2">() | MinimalPattern {} |
                  MinLevel {LogLevel::trace} | StringSink {buf};

    LOG_TRACE(logger, "t");
    LOG_DEBUG(logger, "d");
    LOG_INFO(logger, "i");
    LOG_WARN(logger, "w");
    LOG_ERROR(logger, "e");

    REQUIRE(buf.find("TRACE: t") != std::string::npos);
    REQUIRE(buf.find("DEBUG: d") != std::string::npos);
    REQUIRE(buf.find("INFO: i") != std::string::npos);
    REQUIRE(buf.find("WARN: w") != std::string::npos);
    REQUIRE(buf.find("ERROR: e") != std::string::npos);
}

TEST_CASE("StringSink format arguments", "[sync_logger][string_sink]")
{
    std::string buf;
    auto logger =
        sync_logger<ThreadSafe::False, "str_test5">() | MinimalPattern {} | StringSink {buf};

    LOG_INFO(logger, "int={} str={}", 123, "abc");
    REQUIRE(buf.find("int=123 str=abc") != std::string::npos);
}

TEST_CASE("StringSink DefaultPattern contains level and message", "[sync_logger][string_sink]")
{
    std::string buf;
    auto logger =
        sync_logger<ThreadSafe::False, "str_test6">() | DefaultPattern {} | StringSink {buf};

    LOG_ERROR(logger, "something broke");
    REQUIRE(buf.find("[ERROR]") != std::string::npos);
    REQUIRE(buf.find("something broke") != std::string::npos);
}

TEST_CASE("StringSink with thread-safe mode", "[sync_logger][string_sink]")
{
    std::string buf;
    auto logger =
        sync_logger<ThreadSafe::True, "str_test7">() | MinimalPattern {} | StringSink {buf};

    LOG_INFO(logger, "thread-safe content");
    REQUIRE(buf.find("INFO: thread-safe content") != std::string::npos);
}

TEST_CASE("SyncLogger default level filters trace/debug", "[sync_logger][string_sink]")
{
    std::string buf;
    auto logger =
        sync_logger<ThreadSafe::False, "str_test8">() | MinimalPattern {} | StringSink {buf};

    // 默认最低级别 info（readme §7）
    LOG_TRACE(logger, "no trace");
    LOG_DEBUG(logger, "no debug");
    LOG_INFO(logger, "yes info");
    REQUIRE(buf.find("no trace") == std::string::npos);
    REQUIRE(buf.find("no debug") == std::string::npos);
    REQUIRE(buf.find("INFO: yes info") != std::string::npos);
}

TEST_CASE("SyncLogger runtime set_level", "[sync_logger][string_sink]")
{
    std::string buf;
    auto logger =
        sync_logger<ThreadSafe::False, "str_test9">() | MinimalPattern {} | StringSink {buf};

    LOG_INFO(logger, "before raise");
    logger.set_level(LogLevel::error);
    LOG_WARN(logger, "filtered after raise");
    LOG_ERROR(logger, "error passes");
    logger.set_level(LogLevel::trace);
    LOG_TRACE(logger, "trace passes again");

    REQUIRE(buf.find("before raise") != std::string::npos);
    REQUIRE(buf.find("filtered after raise") == std::string::npos);
    REQUIRE(buf.find("ERROR: error passes") != std::string::npos);
    REQUIRE(buf.find("TRACE: trace passes again") != std::string::npos);
}
