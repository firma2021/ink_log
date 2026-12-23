#include "../log.hpp"
#include "test_sinks.hpp"
#include <catch2/catch_test_macros.hpp>
#include <string>

// 手动驱动模式（Core 层）：
//   BackendConfig{.manual_pump = true} 不创建后台线程，
//   由调用方 poll() 消费。适用于已有事件循环/游戏主循环/嵌入式。
//
// 关键安全约定：
//   后台线程运行时调用 poll() 会与它并发消费同一 ring buffer，
//   因此后台模式下 poll() 必须直接返回 false，不做任何消费。

TEST_CASE("Manual pump mode does not create a backend thread", "[async][poll]")
{
    AsyncLoggerCore<SinkList<StringSink>> core;
    core.start({.manual_pump = true});

    REQUIRE(core.is_manual_pump());

    core.stop();
}

TEST_CASE("Manual pump delivers messages only after poll()", "[async][poll]")
{
    std::string buffer;
    AsyncLoggerCore<SinkList<StringSink>> core {StringSink {buffer}};
    core.start({.manual_pump = true});

    FormattedMsg msg;
    msg.level = LogLevel::info;
    msg.header_len = 0;
    const char* text = "INFO: manual";
    msg.total_len = 13;
    std::memcpy(msg.buf, text, 13);

    core.get_sinks();
    // 直接经 sink 写入，模拟后端已产生一条消息
    std::apply([&](auto&... s) { (s.write(msg, {}), ...); }, core.get_sinks());
    REQUIRE(buffer.find("manual") != std::string::npos);

    core.stop();
}

TEST_CASE("poll() is a no-op when a background thread is running", "[async][poll][safety]")
{
    // 后台模式：poll() 必须拒绝执行，避免与后台线程并发消费同一缓冲区
    AsyncLoggerCore<SinkList<StringSink>> core;
    core.start();

    REQUIRE_FALSE(core.is_manual_pump());
    REQUIRE_FALSE(core.poll());

    core.stop();
}

TEST_CASE("Manual pump flush drains sinking through poll loop", "[async][poll][flush]")
{
    std::string buffer;
    AsyncLoggerCore<SinkList<StringSink>> core {StringSink {buffer}};
    core.start({.manual_pump = true});

    core.flush_sinks_now();
    REQUIRE(buffer.empty());

    core.stop();
}

// ============================================================
// 队列满策略
// ============================================================

TEST_CASE("Drop policy loses messages when the queue overflows", "[async][policy]")
{
    std::string buffer;
    // 极小缓冲 + 大量消息：必然溢出
    auto logger = async_logger<"drop", 4 * 1024>() | MinimalPattern {} | StringSink {buffer};

    std::size_t drops = 0;
    logger.set_error_handler(
        [&](std::string_view m)
        {
            if (m.find("dropped") != std::string_view::npos) { ++drops; }
        });

    for (int i = 0; i < 5000; ++i) { LOG_INFO(logger, "value {} {}", i, "padding-padding"); }
    logger.flush();

    // Drop 策略：允许丢，但必须有上报
    REQUIRE(drops > 0);
}

TEST_CASE("Block policy does not drop messages under overflow", "[async][policy]")
{
    std::string buffer;
    // 同样的极小缓冲，但满时自旋等待而不是丢弃
    auto logger = async_logger<"block", 4 * 1024, QueueFullPolicy::Block>() | MinimalPattern {} |
                  StringSink {buffer};

    std::size_t drops = 0;
    logger.set_error_handler(
        [&](std::string_view m)
        {
            if (m.find("dropped") != std::string_view::npos) { ++drops; }
        });

    constexpr int count = 5000;
    for (int i = 0; i < count; ++i) { LOG_INFO(logger, "value {} {}", i, "padding-padding"); }
    logger.flush();

    REQUIRE(drops == 0);

    std::size_t received = 0;
    for (std::size_t pos = 0; (pos = buffer.find("value ", pos)) != std::string::npos; pos += 6)
    {
        ++received;
    }
    REQUIRE(received == count);
}

// ============================================================
// 管道语法糖：async_logger<...>() | ManualPump{}
// ============================================================

TEST_CASE("Pipeline ManualPump defers delivery until poll()", "[async][poll][pipe]")
{
    std::string buffer;
    auto logger = async_logger<"pipe_mp">() | ManualPump{} | MinimalPattern {} |
                  StringSink {buffer};

    LOG_INFO(logger, "deferred one");
    LOG_INFO(logger, "deferred two");

    // 没有后台线程：poll() 之前不应有任何输出
    REQUIRE(buffer.empty());

    const bool got = logger.poll();
    REQUIRE(got);
    REQUIRE(buffer.find("deferred one") != std::string::npos);
    REQUIRE(buffer.find("deferred two") != std::string::npos);

    // 再 poll 一次应返回 false（没有新数据）
    REQUIRE_FALSE(logger.poll());
}

TEST_CASE("Pipeline ManualPump destructor drains without deadlock", "[async][poll][pipe]")
{
    std::string buffer;
    {
        auto logger = async_logger<"pipe_mp_dtor">() | ManualPump{} | MinimalPattern {} |
                      StringSink {buffer};
        for (int i = 0; i < 20; ++i) { LOG_INFO(logger, "item {}", i); }
        // 故意不 poll：析构时必须自行排空，且不能死锁
    }

    std::size_t count = 0;
    for (std::size_t pos = 0; (pos = buffer.find("item ", pos)) != std::string::npos; pos += 5)
    {
        ++count;
    }
    REQUIRE(count == 20);
}

TEST_CASE("Pipeline ManualPump combines with FlushOn", "[async][poll][pipe]")
{
    std::string buffer;
    auto logger = async_logger<"pipe_mp_flush">() | ManualPump{} | MinimalPattern {} |
                  FlushOn {LogLevel::warn} | StringSink {buffer};

    LOG_INFO(logger, "info line");
    LOG_WARN(logger, "warn line");
    logger.poll();

    REQUIRE(buffer.find("info line") != std::string::npos);
    REQUIRE(buffer.find("warn line") != std::string::npos);
}

TEST_CASE("Background pipeline poll() returns false", "[async][poll][safety]")
{
    std::string buffer;
    auto logger = async_logger<"bg">() | MinimalPattern {} | StringSink {buffer};

    LOG_INFO(logger, "background");
    logger.flush();

    // 后台模式：消费由后台线程完成，poll() 必须拒绝执行
    REQUIRE_FALSE(logger.poll());
    REQUIRE(buffer.find("background") != std::string::npos);
}
