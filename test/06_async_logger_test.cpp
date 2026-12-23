#include "../log.hpp"
#include "test_sinks.hpp"
#include <catch2/catch_test_macros.hpp>
#include <thread>

TEST_CASE("AsyncLogger basic single message", "[async_logger]")
{
    auto logger = async_logger<"basic_async">() | MinimalPattern {} | ConsoleSink {};
    LOG_INFO(logger, "hello async");
    logger.flush();
}

TEST_CASE("AsyncLogger multiple messages", "[async_logger]")
{
    auto logger = async_logger<"multi_async">() | MinimalPattern {} | ConsoleSink {};
    for (int i = 0; i < 100; ++i) { LOG_INFO(logger, "message {}", i); }
    logger.flush();
}

TEST_CASE("AsyncLogger all log levels", "[async_logger]")
{
    auto logger = async_logger<"levels_async">() | MinimalPattern {} | MinLevel {LogLevel::trace} |
                  ConsoleSink {};
    LOG_TRACE(logger, "trace");
    LOG_DEBUG(logger, "debug");
    LOG_INFO(logger, "info");
    LOG_WARN(logger, "warn");
    LOG_ERROR(logger, "error");
    logger.flush();
}

TEST_CASE("AsyncLogger with int argument", "[async_logger]")
{
    auto logger = async_logger<"int_async">() | MinimalPattern {} | ConsoleSink {};
    LOG_INFO(logger, "value: {}", 42);
    logger.flush();
}

TEST_CASE("AsyncLogger with const char* argument", "[async_logger]")
{
    auto logger = async_logger<"cstr_async">() | MinimalPattern {} | ConsoleSink {};
    LOG_INFO(logger, "greeting: {}", "hello");
    logger.flush();
}

TEST_CASE("AsyncLogger with std::string argument", "[async_logger]")
{
    auto logger = async_logger<"str_async">() | MinimalPattern {} | ConsoleSink {};
    std::string msg = "world";
    LOG_INFO(logger, "greeting: {}", msg);
    logger.flush();
}

TEST_CASE("AsyncLogger with string_view argument", "[async_logger]")
{
    auto logger = async_logger<"sv_async">() | MinimalPattern {} | ConsoleSink {};
    std::string_view sv = "view_data";
    LOG_INFO(logger, "sv: {}", sv);
    logger.flush();
}

TEST_CASE("AsyncLogger with mixed argument types", "[async_logger]")
{
    auto logger = async_logger<"mixed_async">() | MinimalPattern {} | ConsoleSink {};
    LOG_INFO(logger, "int={} str={} sv={}", 123, "abc", std::string_view("def"));
    logger.flush();
}

TEST_CASE("AsyncLogger with DefaultPattern", "[async_logger]")
{
    auto logger = async_logger<"default_async">() | DefaultPattern {} | ConsoleSink {};
    LOG_INFO(logger, "default pattern async");
    logger.flush();
}

TEST_CASE("AsyncLogger with FullPattern", "[async_logger]")
{
    auto logger = async_logger<"full_async">() | FullPattern {} | ConsoleSink {};
    LOG_INFO(logger, "full pattern async");
    logger.flush();
}

TEST_CASE("AsyncLogger set_level filtering", "[async_logger]")
{
    auto logger = async_logger<"filter_async">() | MinimalPattern {} | ConsoleSink {};
    logger.set_level(LogLevel::warn);
    // These should be filtered
    LOG_TRACE(logger, "trace - should not appear");
    LOG_DEBUG(logger, "debug - should not appear");
    LOG_INFO(logger, "info - should not appear");
    // These should pass
    LOG_WARN(logger, "warn - should appear");
    LOG_ERROR(logger, "error - should appear");
    logger.flush();
}

TEST_CASE("AsyncLogger destruction flushes remaining messages", "[async_logger]")
{
    {
        auto logger = async_logger<"flush_async">() | MinimalPattern {} | ConsoleSink {};
        for (int i = 0; i < 50; ++i) { LOG_INFO(logger, "flush test {}", i); }
        logger.flush();
        // 离开作用域，管道析构
    }
}

TEST_CASE("AsyncLogger high volume single thread", "[async_logger]")
{
    auto logger = async_logger<"volume_async">() | MinimalPattern {} | ConsoleSink {};
    for (int i = 0; i < 10000; ++i) { LOG_INFO(logger, "volume {}", i); }
    logger.flush();
}

TEST_CASE("AsyncLogger with long string argument", "[async_logger]")
{
    auto logger = async_logger<"longstr_async">() | MinimalPattern {} | ConsoleSink {};
    std::string long_str(1000, 'x');
    LOG_INFO(logger, "long: {}", long_str);
    LOG_INFO(logger, "cstr: {}", long_str.c_str());
    logger.flush();
}

TEST_CASE("AsyncLogger with custom Sink", "[async_logger][sink]")
{
    // Sink 缺省为 ConsoleSink
    auto logger = async_logger<"sink_async">() | MinimalPattern {} | ConsoleSink {};
    LOG_INFO(logger, "default console sink");
    LOG_ERROR(logger, "error with color");
    logger.flush();
}

// ============================================================
// StringSink 内容断言测试
// ============================================================

TEST_CASE("AsyncLogger StringSink basic output", "[async_logger][string_sink]")
{
    std::string buf;
    auto logger = async_logger<"str_async1">() | MinimalPattern {} | StringSink {buf};

    LOG_INFO(logger, "hello async");
    logger.flush();

    REQUIRE(buf.find("INFO: hello async") != std::string::npos);
}

TEST_CASE("AsyncLogger StringSink level names", "[async_logger][string_sink]")
{
    std::string buf;
    auto logger = async_logger<"str_async2">() | MinimalPattern {} | MinLevel {LogLevel::trace} |
                  StringSink {buf};

    LOG_TRACE(logger, "t");
    LOG_DEBUG(logger, "d");
    LOG_INFO(logger, "i");
    LOG_WARN(logger, "w");
    LOG_ERROR(logger, "e");
    logger.flush();

    REQUIRE(buf.find("TRACE: t") != std::string::npos);
    REQUIRE(buf.find("DEBUG: d") != std::string::npos);
    REQUIRE(buf.find("INFO: i") != std::string::npos);
    REQUIRE(buf.find("WARN: w") != std::string::npos);
    REQUIRE(buf.find("ERROR: e") != std::string::npos);
}

TEST_CASE("AsyncLogger StringSink format arguments", "[async_logger][string_sink]")
{
    std::string buf;
    auto logger = async_logger<"str_async3">() | MinimalPattern {} | StringSink {buf};

    LOG_INFO(logger, "int={} str={}", 123, "abc");
    logger.flush();

    REQUIRE(buf.find("int=123 str=abc") != std::string::npos);
}

TEST_CASE("AsyncLogger StringSink multiple messages ordered", "[async_logger][string_sink]")
{
    std::string buf;
    auto logger = async_logger<"str_async4">() | MinimalPattern {} | StringSink {buf};

    LOG_INFO(logger, "first");
    LOG_INFO(logger, "second");
    LOG_INFO(logger, "third");
    logger.flush();

    auto pos1 = buf.find("first");
    auto pos2 = buf.find("second");
    auto pos3 = buf.find("third");
    REQUIRE(pos1 < pos2);
    REQUIRE(pos2 < pos3);
}

TEST_CASE("AsyncLogger StringSink level filtering", "[async_logger][string_sink]")
{
    std::string buf;
    auto logger = async_logger<"str_async5">() | MinimalPattern {} | StringSink {buf};
    logger.set_level(LogLevel::warn);

    LOG_TRACE(logger, "trace msg");
    LOG_DEBUG(logger, "debug msg");
    LOG_INFO(logger, "info msg");
    LOG_WARN(logger, "warn msg");
    LOG_ERROR(logger, "error msg");
    logger.flush();

    REQUIRE(buf.find("TRACE") == std::string::npos);
    REQUIRE(buf.find("DEBUG") == std::string::npos);
    REQUIRE(buf.find("INFO") == std::string::npos);
    REQUIRE(buf.find("WARN: warn msg") != std::string::npos);
    REQUIRE(buf.find("ERROR: error msg") != std::string::npos);
}

TEST_CASE("AsyncLogger default level filters trace/debug", "[async_logger][string_sink]")
{
    std::string buf;
    auto logger = async_logger<"str_async6">() | MinimalPattern {} | StringSink {buf};

    // 默认最低级别 info（readme §7）
    LOG_TRACE(logger, "no trace");
    LOG_DEBUG(logger, "no debug");
    LOG_INFO(logger, "yes info");
    logger.flush();

    REQUIRE(buf.find("no trace") == std::string::npos);
    REQUIRE(buf.find("no debug") == std::string::npos);
    REQUIRE(buf.find("INFO: yes info") != std::string::npos);
}
