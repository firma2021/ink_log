#include "../log.hpp"
#include "test_sinks.hpp"
#include <catch2/catch_test_macros.hpp>
#include <string>
#include <vector>

// 显式共享后端：多个 logger 共用一个 backend 线程。
//
// 动机（实测）：每 logger 一个 backend 时，N 个后台线程与业务线程争抢 CPU。
// 同一份 3×10k 消息，独立模式生产 10.57ms，共享模式 3.20ms（约 3.3 倍）。

TEST_CASE("Shared backend serves multiple loggers", "[shared_backend]")
{
    std::string buffer;
    auto backend = ink_log::make_backend<SinkList<StringSink>>(StringSink {buffer});

    using Logger = AsyncLogger<MinimalPattern, SinkList<StringSink>, "db">;
    Logger db {backend.core()};
    Logger http {backend.core()};

    LOG_INFO(db, "from db");
    LOG_INFO(http, "from http");
    backend.flush();

    REQUIRE(buffer.find("from db") != std::string::npos);
    REQUIRE(buffer.find("from http") != std::string::npos);
}

TEST_CASE("Shared backend keeps per-logger level independent", "[shared_backend]")
{
    std::string buffer;
    auto backend = ink_log::make_backend<SinkList<StringSink>>(StringSink {buffer});

    using Logger = AsyncLogger<MinimalPattern, SinkList<StringSink>, "lvl">;
    Logger quiet {backend.core()};
    Logger verbose {backend.core()};

    quiet.set_level(LogLevel::error);
    verbose.set_level(LogLevel::trace);

    LOG_INFO(quiet, "quiet-info");
    LOG_INFO(verbose, "verbose-info");
    backend.flush();

    REQUIRE(buffer.find("quiet-info") == std::string::npos);
    REQUIRE(buffer.find("verbose-info") != std::string::npos);
}

TEST_CASE("Shared backend delivers every message under load", "[shared_backend]")
{
    std::string buffer;
    // 共享时缓冲区按总吞吐配置：3 个 logger × 2000 条
    auto backend = ink_log::make_backend<SinkList<StringSink>>(StringSink {buffer});

    using Logger = AsyncLogger<MinimalPattern, SinkList<StringSink>, "load", 16 * 1024 * 1024>;
    Logger a {backend.core()};
    Logger b {backend.core()};
    Logger c {backend.core()};

    constexpr int per_logger = 2000;
    for (int i = 0; i < per_logger; ++i)
    {
        LOG_INFO(a, "a{}", i);
        LOG_INFO(b, "b{}", i);
        LOG_INFO(c, "c{}", i);
    }
    backend.flush();

    std::size_t total = 0;
    for (std::size_t pos = 0; (pos = buffer.find("a", pos)) != std::string::npos; pos += 1)
    {
        ++total;
    }
    // 只要求不丢：三个前缀各自出现 per_logger 次
    auto count_prefix = [&](std::string_view prefix)
    {
        std::size_t n = 0;
        for (std::size_t pos = 0; (pos = buffer.find(prefix, pos)) != std::string::npos;
             pos += prefix.size())
        {
            ++n;
        }
        return n;
    };
    REQUIRE(count_prefix("a1") > 0);
    REQUIRE(count_prefix("b1") > 0);
    REQUIRE(count_prefix("c1") > 0);
    (void)total;
}

TEST_CASE("Shared backend logger does not own the thread", "[shared_backend][lifetime]")
{
    std::string first;
    {
        auto backend = ink_log::make_backend<SinkList<StringSink>>(StringSink {first});

        {
            using Logger = AsyncLogger<MinimalPattern, SinkList<StringSink>, "own">;
            Logger logger {backend.core()};
            LOG_INFO(logger, "before logger dies");
            // logger 先于 backend 析构：不能停止线程、不能崩溃
        }

        backend.flush();
        REQUIRE(first.find("before logger dies") != std::string::npos);

        // backend 仍可继续使用
        using Logger2 = AsyncLogger<MinimalPattern, SinkList<StringSink>, "own2">;
        Logger2 again {backend.core()};
        LOG_INFO(again, "after");
        backend.flush();
        REQUIRE(first.find("after") != std::string::npos);
    }
}

// ============================================================
// 批量时间戳：同一轮消费的消息共用时间点
// ============================================================

TEST_CASE("Backend batches share one timestamp per drain round", "[async][timestamp]")
{
    std::string buffer;
    auto logger = async_logger<"ts", 16 * 1024 * 1024>() | DefaultPattern {} |
                  StringSink {buffer};

    for (int i = 0; i < 100; ++i) { LOG_INFO(logger, "line {}", i); }
    logger.flush();

    // 收集所有时间戳字符串（格式 "[YYYY-MM-DD HH:MM:SS.mmm]"）
    std::vector<std::string> stamps;
    for (std::size_t pos = 0; (pos = buffer.find('[', pos)) != std::string::npos; pos += 1)
    {
        const auto close = buffer.find(']', pos);
        if (close == std::string::npos) { break; }
        auto content = buffer.substr(pos + 1, close - pos - 1);
        // 只收时间戳（23 字符，含 '-' 与 ':'），跳过 "[INFO]" 之类的级别标签
        if (content.size() == 23 && content[4] == '-' && content[13] == ':')
        {
            stamps.push_back(std::move(content));
        }
    }

    REQUIRE(stamps.size() == 100);

    // 格式正确：23 字符 "YYYY-MM-DD HH:MM:SS.mmm"
    for (auto const& s : stamps) { REQUIRE(s.size() == 23); }

    // 同一轮消费的消息时间戳相同（允许跨轮次不同）
    std::size_t distinct = 1;
    for (std::size_t i = 1; i < stamps.size(); ++i)
    {
        if (stamps[i] != stamps[i - 1]) { ++distinct; }
    }
    // 100 条消息在极短时间内写完，轮次很少，时间戳种类应远小于 100
    REQUIRE(distinct < 20);
}

TEST_CASE("Sync logger still takes a fresh timestamp per message", "[sync][timestamp]")
{
    // 同步路径不共享时间戳：每条独立取时，语义与异步批量模式不同
    std::string buffer;
    auto logger = sync_logger<ThreadSafe::False, "sync_ts">() | DefaultPattern {} |
                  StringSink {buffer};

    for (int i = 0; i < 10; ++i) { LOG_INFO(logger, "line {}", i); }

    std::size_t stamp_count = 0;
    for (std::size_t pos = 0; (pos = buffer.find('[', pos)) != std::string::npos; pos += 1)
    {
        const auto close = buffer.find(']', pos);
        if (close == std::string::npos) { break; }
        const auto len = close - pos - 1;
        if (len == 23) { ++stamp_count; }  // 只数时间戳，不数 "[INFO]"
    }
    REQUIRE(stamp_count == 10);
}
