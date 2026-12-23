#include "../log.hpp"
#include <atomic>
#include <barrier>
#include <catch2/catch_test_macros.hpp>
#include <thread>
#include <vector>

// 异步引擎使用每线程 SPSC 队列（借鉴 Quill），支持多线程安全共用。
// 多个线程可以安全地使用同一个管道 logger 实例
//（惰性物化由 call_once 保护，并发首次调用是安全的）。

TEST_CASE("AsyncLogger shared instance - 2 threads", "[multithread]")
{
    // 多线程共享同一个 logger 实例--安全！
    // 每个线程自动获取自己的 SPSC 队列
    auto logger = async_logger<"mt2">() | MinimalPattern {} | ConsoleSink {};
    constexpr int MSGS_PER_THREAD = 1000;

    std::barrier sync(2);
    std::thread t1(
        [&]()
        {
            sync.arrive_and_wait();
            for (int i = 0; i < MSGS_PER_THREAD; ++i) { LOG_INFO(logger, "thread1 msg {}", i); }
        });
    std::thread t2(
        [&]()
        {
            sync.arrive_and_wait();
            for (int i = 0; i < MSGS_PER_THREAD; ++i) { LOG_INFO(logger, "thread2 msg {}", i); }
        });

    t1.join();
    t2.join();
    logger.flush();
}

TEST_CASE("AsyncLogger shared instance - 8 threads", "[multithread]")
{
    auto logger = async_logger<"mt8">() | MinimalPattern {} | ConsoleSink {};
    constexpr int NUM_THREADS = 8;
    constexpr int MSGS_PER_THREAD = 5000;
    std::atomic<int> total_logged {0};

    std::barrier sync(NUM_THREADS);
    std::vector<std::thread> threads;

    for (int t = 0; t < NUM_THREADS; ++t)
    {
        threads.emplace_back(
            [&, t]()
            {
                sync.arrive_and_wait();
                for (int i = 0; i < MSGS_PER_THREAD; ++i)
                {
                    LOG_INFO(logger, "t{} i={}", t, i);
                    total_logged.fetch_add(1, std::memory_order_relaxed);
                }
            });
    }

    for (auto& th : threads) { th.join(); }
    logger.flush();
    REQUIRE(total_logged.load() == NUM_THREADS * MSGS_PER_THREAD);
}

TEST_CASE("SyncLogger MT concurrent logging", "[multithread]")
{
    auto logger = sync_logger<ThreadSafe::True, "sync_mt">() | MinimalPattern {} | ConsoleSink {};
    constexpr int MSGS_PER_THREAD = 500;
    constexpr int NUM_THREADS = 4;

    std::vector<std::thread> threads;
    std::barrier sync(NUM_THREADS);

    for (int t = 0; t < NUM_THREADS; ++t)
    {
        threads.emplace_back(
            [&, t]()
            {
                sync.arrive_and_wait();
                for (int i = 0; i < MSGS_PER_THREAD; ++i)
                {
                    LOG_INFO(logger, "thread {} msg {}", t, i);
                }
            });
    }

    for (auto& th : threads) { th.join(); }
}

TEST_CASE("AsyncLogger burst test - many messages at once", "[multithread]")
{
    auto logger = async_logger<"burst">() | MinimalPattern {} | ConsoleSink {};
    constexpr int BURST_SIZE = 100000;

    for (int i = 0; i < BURST_SIZE; ++i) { LOG_INFO(logger, "burst {}", i); }
    logger.flush();
}

TEST_CASE("AsyncLogger extreme load - 8 threads shared logger", "[multithread]")
{
    constexpr int NUM_THREADS = 8;
    constexpr int MSGS_PER_THREAD = 5000;
    std::atomic<int> total_logged {0};

    // 现在可以安全地让 8 个线程共用同一个 logger
    auto logger = async_logger<"extreme">() | MinimalPattern {} | ConsoleSink {};

    std::barrier sync(NUM_THREADS);
    std::vector<std::thread> threads;

    for (int t = 0; t < NUM_THREADS; ++t)
    {
        threads.emplace_back(
            [&, t]()
            {
                sync.arrive_and_wait();
                for (int i = 0; i < MSGS_PER_THREAD; ++i)
                {
                    LOG_INFO(logger, "extreme t{} i={}", t, i);
                    total_logged.fetch_add(1, std::memory_order_relaxed);
                }
            });
    }

    for (auto& th : threads) { th.join(); }
    logger.flush();
    REQUIRE(total_logged.load() == NUM_THREADS * MSGS_PER_THREAD);
}

TEST_CASE("Multiple AsyncLogger instances with different cores", "[multithread]")
{
    // 不同模板参数的引擎拥有独立的 Core（独立消费者线程）
    auto logger1 = async_logger<"inst1">() | MinimalPattern {} | ConsoleSink {};
    auto logger2 = async_logger<"inst2">() | DefaultPattern {} | ConsoleSink {};

    LOG_INFO(logger1, "from logger1");
    LOG_INFO(logger2, "from logger2");

    logger1.flush();
    logger2.flush();
}
