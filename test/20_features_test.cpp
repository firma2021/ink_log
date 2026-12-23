#include "../log.hpp"
#include "test_sinks.hpp"
#include "test_temp_path.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

// 覆盖本轮的四个常用能力：
//   1. 编译期级别裁剪（INK_LOG_ACTIVE_LEVEL 语义）
//   2. 超长消息截断标记
//   3. 线程名字段
//   4. FlushOn 按级别自动刷新

TEST_CASE("is_level_active reflects compile-time threshold", "[common][level]")
{
    // 默认 INK_LOG_ACTIVE_LEVEL == 0：所有级别可用。
#if INK_LOG_ACTIVE_LEVEL == 0
    REQUIRE(is_level_active<LogLevel::trace>());
    REQUIRE(is_level_active<LogLevel::info>());
    REQUIRE(is_level_active<LogLevel::error>());
#else
    REQUIRE_FALSE(is_level_active<LogLevel::trace>());
#endif
}

TEST_CASE("Overlong message is marked as truncated", "[format][truncation]")
{
    std::string buffer;
    auto logger = sync_logger<ThreadSafe::False, "trunc">() | MinimalPattern {} | StringSink {buffer};

    // 明显超过 FormattedMsg::BUFFER_SIZE
    const std::string huge(FormattedMsg::BUFFER_SIZE * 2, 'x');
    LOG_INFO(logger, "{}", huge);

    REQUIRE(buffer.find("<truncated>") != std::string::npos);

    // 截断后仍必须有换行，否则下一条日志会与本条粘连
    REQUIRE(buffer.ends_with('\n'));

    // 正常长度消息不应带标记
    std::string small;
    auto logger2 = sync_logger<ThreadSafe::False, "trunc2">() | MinimalPattern {} | StringSink {small};
    LOG_INFO(logger2, "short message");
    REQUIRE(small.find("<truncated>") == std::string::npos);
    REQUIRE(small.find("short message") != std::string::npos);
}

TEST_CASE("thread_name is per-thread and readable back", "[time][thread]")
{
    ink_log::set_thread_name("main-thread");
    REQUIRE(ink_log::thread_name() == "main-thread");

    std::string seen;
    std::thread worker(
        []
        {
            ink_log::set_thread_name("worker");
            REQUIRE(ink_log::thread_name() == "worker");
        });
    worker.join();

    // 子线程改名不影响当前线程
    REQUIRE(ink_log::thread_name() == "main-thread");
    (void)seen;
}

TEST_CASE("ThreadedPattern includes thread name", "[format][thread]")
{
    ink_log::set_thread_name("io");
    std::string buffer;
    auto logger =
        sync_logger<ThreadSafe::False, "threaded">() | ThreadedPattern {} | StringSink {buffer};

    LOG_INFO(logger, "hello");
    REQUIRE(buffer.find("[io]") != std::string::npos);
    REQUIRE(buffer.find("hello") != std::string::npos);

    ink_log::set_thread_name("");
}

TEST_CASE("ThreadedPattern falls back to dash when unnamed", "[format][thread]")
{
    ink_log::set_thread_name("");
    std::string buffer;
    auto logger =
        sync_logger<ThreadSafe::False, "threaded2">() | ThreadedPattern {} | StringSink {buffer};

    LOG_INFO(logger, "no name");
    REQUIRE(buffer.find("[-]") != std::string::npos);
}

TEST_CASE("FlushOn flushes high severity logs immediately", "[sink][flush]")
{
    std::string buffer;
    auto logger = sync_logger<ThreadSafe::False, "flushon">() | MinimalPattern {} |
                  FlushOn {LogLevel::warn} | StringSink {buffer};

    // StringSink 的 flush 是 no-op，但这条路径必须被走到且不崩溃；
    // 关键的可见行为是：达到阈值的日志仍然被完整写出。
    LOG_INFO(logger, "info line");
    LOG_WARN(logger, "warn line");
    LOG_ERROR(logger, "error line");

    REQUIRE(buffer.find("info line") != std::string::npos);
    REQUIRE(buffer.find("warn line") != std::string::npos);
    REQUIRE(buffer.find("error line") != std::string::npos);
}

TEST_CASE("Pipe set_flush_on works before and after materialization", "[pipe][flush]")
{
    std::string buffer;
    auto logger = sync_logger<ThreadSafe::False, "flushset">() | MinimalPattern {} | StringSink {buffer};

    logger.set_flush_on(LogLevel::error); // 物化前
    LOG_INFO(logger, "first");
    logger.set_flush_on(std::nullopt); // 物化后
    LOG_ERROR(logger, "second");

    REQUIRE(buffer.find("first") != std::string::npos);
    REQUIRE(buffer.find("second") != std::string::npos);
}

TEST_CASE("AsyncLogger supports FlushOn without losing messages", "[async][flush]")
{
    std::string buffer;
    auto logger = async_logger<"async_flushon">() | MinimalPattern {} |
                  FlushOn {LogLevel::warn} | StringSink {buffer};

    for (int i = 0; i < 50; ++i) { LOG_WARN(logger, "warn {}", i); }
    logger.flush();

    std::size_t count = 0;
    for (std::size_t pos = 0; (pos = buffer.find("warn ", pos)) != std::string::npos; pos += 5)
    {
        ++count;
    }
    REQUIRE(count == 50);
}

// ============================================================
// FlushEvery
// ============================================================

TEST_CASE("Pipe FlushEvery is accepted and does not drop logs", "[flush][flush_every]")
{
    std::string buffer;
    auto logger = sync_logger<ThreadSafe::False, "every">() | MinimalPattern {} |
                  FlushEvery {2} | StringSink {buffer};

    // 4 条消息，每 2 条触发一次 flush；StringSink::flush 是 no-op，
    // 这里验证分发路径正确且内容完整。
    for (int i = 0; i < 4; ++i) { LOG_INFO(logger, "item {}", i); }

    REQUIRE(buffer.find("item 0") != std::string::npos);
    REQUIRE(buffer.find("item 3") != std::string::npos);
}

TEST_CASE("Async FlushEvery delivers all messages", "[async][flush][flush_every]")
{
    std::string buffer;
    auto logger = async_logger<"async_every">() | MinimalPattern {} |
                  FlushEvery {7} | StringSink {buffer};

    for (int i = 0; i < 100; ++i) { LOG_INFO(logger, "row {}", i); }
    logger.flush();

    std::size_t count = 0;
    for (std::size_t pos = 0; (pos = buffer.find("row ", pos)) != std::string::npos; pos += 4)
    {
        ++count;
    }
    REQUIRE(count == 100);
}

// ============================================================
// JsonSink
// ============================================================

TEST_CASE("JsonSink writes one valid JSON object per line", "[json][sink]")
{
    const std::string path = ink_log_test::unique_temp_path("json_basic", "json.log");

    {
        auto logger =
            sync_logger<ThreadSafe::False, "json">() | MinimalPattern {} | JsonSink {path.c_str()};
        LOG_INFO(logger, "plain message");
        LOG_WARN(logger, "second");
        logger.flush();
    }

    std::ifstream in{path};
    REQUIRE(in.is_open());
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    // 每条日志一行
    const auto lines = std::count(content.begin(), content.end(), '\n');
    REQUIRE(lines == 2);

    REQUIRE(content.find(R"("level":"INFO")") != std::string::npos);
    REQUIRE(content.find(R"("level":"WARN")") != std::string::npos);
    REQUIRE(content.find(R"("msg":"plain message")") != std::string::npos);
    REQUIRE(content.find(R"("time":")") != std::string::npos);
    REQUIRE(content.find(R"("thread":)") != std::string::npos);
    in.close();

    ink_log_test::cleanup_temp_path(path);
}

TEST_CASE("JsonSink escapes quotes, backslashes and control chars", "[json][sink]")
{
    const std::string path = ink_log_test::unique_temp_path("json_escape", "json.log");

    {
        auto logger = sync_logger<ThreadSafe::False, "json_esc">() | MinimalPattern {} |
                      JsonSink {path.c_str()};
        LOG_INFO(logger, "quote\" backslash\\ tab\t newline\001");
        logger.flush();
    }

    std::ifstream in{path};
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    // 转义后仍是一条记录（换行不产生第二行）
    REQUIRE(std::count(content.begin(), content.end(), '\n') == 1);
    REQUIRE(content.find(R"(\")") != std::string::npos);
    REQUIRE(content.find(R"(\\)") != std::string::npos);
    REQUIRE(content.find(R"(\t)") != std::string::npos);
    REQUIRE(content.find(R"(\u0001)") != std::string::npos);
    in.close();

    ink_log_test::cleanup_temp_path(path);
}

TEST_CASE("JsonSink works with async logger", "[json][sink][async]")
{
    const std::string path = ink_log_test::unique_temp_path("json_async", "json.log");

    {
        auto logger = async_logger<"json_async">() | MinimalPattern {} |
                      JsonSink {path.c_str(), JsonSink::Mode::Trunc};
        for (int i = 0; i < 20; ++i) { LOG_ERROR(logger, "async json {}", i); }
        logger.flush();
    }

    std::ifstream in{path};
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    REQUIRE(std::count(content.begin(), content.end(), '\n') == 20);
    in.close();

    ink_log_test::cleanup_temp_path(path);
}
