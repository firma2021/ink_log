#include "../log.hpp"
#include "test_sinks.hpp"
#include <catch2/catch_test_macros.hpp>

// ==========================================
// SyncLogger 无宏接口（loguru 风格）
// ==========================================

TEST_CASE("SyncLogger macro-free info", "[sync_logger][macro_free]")
{
    std::string buf;
    auto logger =
        sync_logger<ThreadSafe::False, "mf_info">() | MinimalPattern {} | StringSink {buf};

    logger.info("hello macro-free");
    REQUIRE(buf.find("INFO: hello macro-free") != std::string::npos);
}

TEST_CASE("SyncLogger macro-free debug", "[sync_logger][macro_free]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::False, "mf_debug">() | MinimalPattern {} |
                  MinLevel {LogLevel::trace} | StringSink {buf};

    logger.debug("debug message");
    REQUIRE(buf.find("DEBUG: debug message") != std::string::npos);
}

TEST_CASE("SyncLogger macro-free trace", "[sync_logger][macro_free]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::False, "mf_trace">() | MinimalPattern {} |
                  MinLevel {LogLevel::trace} | StringSink {buf};

    logger.trace("trace message");
    REQUIRE(buf.find("TRACE: trace message") != std::string::npos);
}

TEST_CASE("SyncLogger macro-free warn", "[sync_logger][macro_free]")
{
    std::string buf;
    auto logger =
        sync_logger<ThreadSafe::False, "mf_warn">() | MinimalPattern {} | StringSink {buf};

    logger.warn("warning!");
    REQUIRE(buf.find("WARN: warning!") != std::string::npos);
}

TEST_CASE("SyncLogger macro-free error", "[sync_logger][macro_free]")
{
    std::string buf;
    auto logger =
        sync_logger<ThreadSafe::False, "mf_error">() | MinimalPattern {} | StringSink {buf};

    logger.error("error occurred");
    REQUIRE(buf.find("ERROR: error occurred") != std::string::npos);
}

TEST_CASE("SyncLogger macro-free with format args", "[sync_logger][macro_free]")
{
    std::string buf;
    auto logger =
        sync_logger<ThreadSafe::False, "mf_args">() | MinimalPattern {} | StringSink {buf};

    logger.info("value: {}", 42);
    REQUIRE(buf.find("INFO: value: 42") != std::string::npos);
}

TEST_CASE("SyncLogger macro-free with multiple format args", "[sync_logger][macro_free]")
{
    std::string buf;
    auto logger =
        sync_logger<ThreadSafe::False, "mf_multi">() | MinimalPattern {} | StringSink {buf};

    logger.info("a={} b={} c={}", 1, 2.5, "three");
    REQUIRE(buf.find("a=1 b=2.5 c=three") != std::string::npos);
}

TEST_CASE("SyncLogger macro-free with std::string arg", "[sync_logger][macro_free]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::False, "mf_str">() | MinimalPattern {} | StringSink {buf};

    std::string name = "world";
    logger.info("hello {}", name);
    REQUIRE(buf.find("INFO: hello world") != std::string::npos);
}

TEST_CASE("SyncLogger macro-free with string_view arg", "[sync_logger][macro_free]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::False, "mf_sv">() | MinimalPattern {} | StringSink {buf};

    std::string_view sv = "view_data";
    logger.info("sv: {}", sv);
    REQUIRE(buf.find("INFO: sv: view_data") != std::string::npos);
}

TEST_CASE("SyncLogger macro-free captures source_location", "[sync_logger][macro_free]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::False, "mf_loc">() | FullPattern {} | StringSink {buf};

    logger.info("loc test");
    // FullPattern 包含源码位置，应包含本文件名
    REQUIRE(buf.find("15_macro_free_interface") != std::string::npos);
}

TEST_CASE("SyncLogger macro-free thread-safe mode", "[sync_logger][macro_free]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::True, "mf_ts">() | MinimalPattern {} | StringSink {buf};

    logger.info("thread-safe macro-free");
    REQUIRE(buf.find("INFO: thread-safe macro-free") != std::string::npos);
}

// ==========================================
// AsyncLogger 无宏接口
// ==========================================

TEST_CASE("AsyncLogger macro-free info", "[async_logger][macro_free]")
{
    std::string buf;
    auto logger = async_logger<"amf_info">() | MinimalPattern {} | StringSink {buf};

    logger.info("async macro-free");
    logger.flush();
    REQUIRE(buf.find("INFO: async macro-free") != std::string::npos);
}

TEST_CASE("AsyncLogger macro-free debug", "[async_logger][macro_free]")
{
    std::string buf;
    auto logger = async_logger<"amf_debug">() | MinimalPattern {} | MinLevel {LogLevel::trace} |
                  StringSink {buf};

    logger.debug("async debug");
    logger.flush();
    REQUIRE(buf.find("DEBUG: async debug") != std::string::npos);
}

TEST_CASE("AsyncLogger macro-free with format args", "[async_logger][macro_free]")
{
    std::string buf;
    auto logger = async_logger<"amf_args">() | MinimalPattern {} | StringSink {buf};

    logger.info("value: {}", 42);
    logger.flush();
    REQUIRE(buf.find("INFO: value: 42") != std::string::npos);
}

TEST_CASE("AsyncLogger macro-free with const char* arg", "[async_logger][macro_free]")
{
    std::string buf;
    auto logger = async_logger<"amf_cstr">() | MinimalPattern {} | StringSink {buf};

    logger.info("greeting: {}", "hello");
    logger.flush();
    REQUIRE(buf.find("INFO: greeting: hello") != std::string::npos);
}

TEST_CASE("AsyncLogger macro-free with std::string arg", "[async_logger][macro_free]")
{
    std::string buf;
    auto logger = async_logger<"amf_str">() | MinimalPattern {} | StringSink {buf};

    std::string s = "world";
    logger.info("hello {}", s);
    logger.flush();
    REQUIRE(buf.find("INFO: hello world") != std::string::npos);
}

TEST_CASE("AsyncLogger macro-free with string_view arg", "[async_logger][macro_free]")
{
    std::string buf;
    auto logger = async_logger<"amf_sv">() | MinimalPattern {} | StringSink {buf};

    std::string_view sv = "view";
    logger.info("sv: {}", sv);
    logger.flush();
    REQUIRE(buf.find("INFO: sv: view") != std::string::npos);
}

TEST_CASE("AsyncLogger macro-free multiple args", "[async_logger][macro_free]")
{
    std::string buf;
    auto logger = async_logger<"amf_multi">() | MinimalPattern {} | StringSink {buf};

    logger.info("int={} str={}", 123, "abc");
    logger.flush();
    REQUIRE(buf.find("INFO: int=123 str=abc") != std::string::npos);
}

TEST_CASE("AsyncLogger macro-free level filtering", "[async_logger][macro_free]")
{
    std::string buf;
    auto logger = async_logger<"amf_filter">() | MinimalPattern {} | StringSink {buf};
    logger.set_level(LogLevel::warn);

    logger.trace("no trace");
    logger.debug("no debug");
    logger.info("no info");
    logger.warn("yes warn");
    logger.error("yes error");
    logger.flush();

    REQUIRE(buf.find("no trace") == std::string::npos);
    REQUIRE(buf.find("no debug") == std::string::npos);
    REQUIRE(buf.find("no info") == std::string::npos);
    REQUIRE(buf.find("WARN: yes warn") != std::string::npos);
    REQUIRE(buf.find("ERROR: yes error") != std::string::npos);
}

TEST_CASE("AsyncLogger macro-free captures source_location", "[async_logger][macro_free]")
{
    std::string buf;
    auto logger = async_logger<"amf_loc">() | FullPattern {} | StringSink {buf};

    logger.info("loc test");
    logger.flush();
    REQUIRE(buf.find("15_macro_free_interface") != std::string::npos);
}

// ==========================================
// 管道类型推导：物化引擎类型与 SinkList 一致性
// ==========================================

TEST_CASE("sync_logger pipe materializes to expected engine type", "[pipeline]")
{
    std::string buf;
    auto logger =
        sync_logger<ThreadSafe::False, "factory1">() | MinimalPattern {} | StringSink {buf};
    static_assert(std::same_as<
                  decltype(logger)::Engine,
                  SyncLogger<MinimalPattern, SinkList<StringSink>, ThreadSafe::False, "factory1">>);
    logger.info("factory test");
    REQUIRE(buf.find("INFO: factory test") != std::string::npos);
}

TEST_CASE("async_logger pipe materializes to expected engine type", "[pipeline]")
{
    std::string buf;
    auto logger = async_logger<"factory2">() | MinimalPattern {} | StringSink {buf};
    static_assert(std::same_as<decltype(logger)::Engine,
                               AsyncLogger<MinimalPattern, SinkList<StringSink>, "factory2">>);
    logger.info("async factory");
    logger.flush();
    REQUIRE(buf.find("INFO: async factory") != std::string::npos);
}
