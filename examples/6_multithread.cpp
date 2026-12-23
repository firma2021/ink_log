// ink_log 日志库 -- 示例：多线程场景
// 编译: g++ -std=c++23 -O2 examples/6_multithread.cpp -o example_multithread -lpthread

#include "log.hpp"
#include <thread>

int main()
{
    // 异步管道天然多线程安全（每线程 SPSC 队列）
    auto alog = async_logger<"mt_async">() | MinimalPattern {} | ConsoleSink {};

    auto worker = [&](int id)
    {
        for (int i = 0; i < 1000; ++i) { LOG_INFO(alog, "thread={} iter={}", id, i); }
    };

    std::thread t1(worker, 1);
    std::thread t2(worker, 2);
    std::thread t3(worker, 3);
    t1.join();
    t2.join();
    t3.join();
    alog.flush();

    // 同步引擎多线程需用 ThreadSafe::True（默认值，此处显式写出）
    auto slog = sync_logger<ThreadSafe::True, "mt_sync">() | DefaultPattern {} |
                ConsoleSink {ConsoleSink::ColorMode::Never};

    auto sync_worker = [&](int id)
    {
        for (int i = 0; i < 100; ++i) { LOG_INFO(slog, "sync thread={} iter={}", id, i); }
    };

    std::thread s1(sync_worker, 1);
    std::thread s2(sync_worker, 2);
    s1.join();
    s2.join();
    slog.flush();

    return 0;
}
