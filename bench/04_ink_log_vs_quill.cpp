/**
 * ink_log vs quill 对比基准测试
 *
 * 测试维度:
 *   1. 热路径延迟（单次日志调用的纳秒级延迟，不含 I/O）
 *   2. 多线程吞吐量（多线程并发写入的消息/秒）
 *   3. 不同参数类型的影响
 *
 * 输出: /dev/null 消除磁盘 I/O 影响
 *
 * 用法: ./ink_log_vs_quill [ iterations_per_test ]
 * 默认: 1,000,000 次/测试
 */

// 先包含 quill，避免宏冲突
#define QUILL_DISABLE_NON_PREFIXED_MACROS
#include "quill/Backend.h"
#include "quill/Frontend.h"
#include "quill/Logger.h"
#include "quill/LogMacros.h"
#include "quill/sinks/FileSink.h"

// ink_log
#include "log.hpp"

// 标准库
#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

// ============================================================
// 全局测试参数
// ============================================================
static constexpr int DEFAULT_ITERATIONS = 1'000'000;
static int g_iterations = DEFAULT_ITERATIONS;

using bench_clock = std::chrono::steady_clock;

// ============================================================
// quill 全局初始化（只初始化一次）
// ============================================================
static quill::Logger* quill_logger = nullptr;

static void quill_init()
{
    if (!quill_logger)
    {
        // 禁止 quill 内部信息日志（SPSC queue 分配通知等）
        quill::BackendOptions bopts;
        bopts.error_notifier = {}; // 静默

        quill::Backend::start(bopts);
        auto sink =
            quill::Frontend::create_or_get_sink<quill::FileSink>("/dev/null",
                                                                 quill::FileSinkConfig {},
                                                                 quill::FileEventNotifier {});
        quill_logger = quill::Frontend::create_or_get_logger("bench", sink);
    }
}

// ============================================================
// Null Sink: 写入 /dev/null 的 Sink，消除 I/O 影响
// ============================================================
class NullSink
{
public:
    explicit NullSink()
    {
        fp_ = std::fopen("/dev/null", "w");
        if (!fp_) { throw LogError {"NullSink: failed to open /dev/null"}; }
    }

    ~NullSink()
    {
        if (fp_) { std::fclose(fp_); }
    }

    NullSink(const NullSink&) = delete;
    NullSink& operator=(const NullSink&) = delete;

    NullSink(NullSink&& other) noexcept : fp_(std::exchange(other.fp_, nullptr)) {}

    NullSink& operator=(NullSink&& other) noexcept
    {
        if (this != &other)
        {
            if (fp_) { std::fclose(fp_); }
            fp_ = std::exchange(other.fp_, nullptr);
        }
        return *this;
    }

    static inline std::atomic<long long> writes {0};

    template <LogLevel Lvl>
    void write(const FormattedMsg& msg, ErrorHandler const& handler) noexcept
    { write(msg, handler); }

    void write(const FormattedMsg& msg, ErrorHandler const& handler) noexcept
    {
        writes.fetch_add(1, std::memory_order_relaxed);
        write_stream_unlocked(msg.buf,
                              1,
                              static_cast<std::size_t>(msg.total_len),
                              fp_,
                              handler);
    }

    void write(const FormattedMsg& msg) noexcept
    {
        ErrorHandler empty;
        write(msg, empty);
    }

    void flush(ErrorHandler const& handler) noexcept
    {
        flush_stream_unlocked(fp_, handler);
    }

    void flush() noexcept
    {
        ErrorHandler empty;
        flush(empty);
    }

private:
    FILE* fp_;
};

// ============================================================
// 辅助函数
// ============================================================
static void print_header()
{
    std::printf("\n| %-18s | %-22s | %9s | %9s | %9s | %9s | %9s | %12s |\n",
                "Library",
                "Test",
                "avg(ns)",
                "min(ns)",
                "p50(ns)",
                "p99(ns)",
                "max(ns)",
                "msg/sec");
    std::printf("|%s|%s|%s|%s|%s|%s|%s|%s|\n",
                "------------------",
                "----------------------",
                "---------",
                "---------",
                "---------",
                "---------",
                "---------",
                "------------");
}

static void print_result(const char* lib, const char* test, const std::vector<double>& times)
{
    if (times.empty()) { return; }

    std::vector<double> sorted = times;
    std::sort(sorted.begin(), sorted.end());

    double sum = 0;
    double mn = sorted.front();
    double mx = sorted.back();
    for (auto t : sorted) { sum += t; }
    double avg = sum / sorted.size();
    double p50 = sorted[sorted.size() * 50 / 100];
    double p99 = sorted[sorted.size() * 99 / 100];
    double mps = 1e9 / avg;

    std::printf("| %-18s | %-22s | %9.1f | %9.1f | %9.1f | %9.1f | %9.1f | %12.0f |\n",
                lib,
                test,
                avg,
                mn,
                p50,
                p99,
                mx,
                mps);
}

// ============================================================
// ink_log 同步日志
// ============================================================
static void bench_ink_log_sync()
{
    auto st_logger = sync_logger<ThreadSafe::False, "bench_st">() | MinimalPattern {} | NullSink {};
    auto mt_logger = sync_logger<ThreadSafe::True, "bench_mt">() | MinimalPattern {} | NullSink {};

    // warmup
    for (int i = 0; i < 1000; i++) { LOG_INFO(st_logger, "warmup {}", i); }

    // 测试1: 简单字符串（单线程）
    {
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++)
        {
            auto t1 = bench_clock::now();
            LOG_INFO(st_logger, "Hello world");
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("ink_log-sync-st", "simple string", times);
    }

    // 测试2: 整数+字符串（单线程）
    {
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++)
        {
            auto t1 = bench_clock::now();
            LOG_INFO(st_logger, "int: {}, str: {}", i, "hello");
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("ink_log-sync-st", "int + const char*", times);
    }

    // 测试3: std::string 参数（单线程）
    {
        std::string str_arg = "hello";
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++)
        {
            auto t1 = bench_clock::now();
            LOG_INFO(st_logger, "int: {}, str: {}", i, str_arg);
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("ink_log-sync-st", "int + std::string", times);
    }

    // 测试4: 多线程加锁（简单字符串）
    {
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++)
        {
            auto t1 = bench_clock::now();
            LOG_INFO(mt_logger, "Hello world");
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("ink_log-sync-mt", "simple string", times);
    }

    // 测试5: 混合参数（单线程）
    {
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++)
        {
            auto t1 = bench_clock::now();
            LOG_INFO(st_logger, "a={} b={} c={}", i, 3.14, "hello");
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("ink_log-sync-st", "mixed args (int+double+cstr)", times);
    }
}

// ============================================================
// ink_log 异步日志
// ============================================================
static void bench_ink_log_async()
{
    auto alogger = async_logger<"bench_async", 128 * 1024 * 1024, QueueFullPolicy::Block>() |
                   MinimalPattern {} | NullSink {};

    // warmup + 确认先前消息完全排空
    for (int i = 0; i < 1000; i++) { LOG_INFO(alogger, "warmup {}", i); }
    alogger.flush();

    auto run_case = [&](const char* name, auto&& emit)
    {
        NullSink::writes.store(0, std::memory_order_relaxed);
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++)
        {
            auto t1 = bench_clock::now();
            emit(i);
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        alogger.flush();
        if (NullSink::writes.load(std::memory_order_relaxed) != g_iterations)
        {
            std::printf("ERROR: ink_log-async %s delivered %lld != %d\n",
                        name,
                        NullSink::writes.load(std::memory_order_relaxed),
                        g_iterations);
        }
        print_result("ink_log-async", name, times);
    };

    run_case("simple string", [&](int) { LOG_INFO(alogger, "Hello world"); });
    run_case("int + const char*",
             [&](int i) { LOG_INFO(alogger, "int: {}, str: {}", i, "hello"); });
    std::string str_arg = "hello";
    run_case("int + std::string",
             [&](int i) { LOG_INFO(alogger, "int: {}, str: {}", i, str_arg); });
    run_case("mixed args (int+double+cstr)",
             [&](int i) { LOG_INFO(alogger, "a={} b={} c={}", i, 3.14, "hello"); });
}

// ============================================================
// quill
// ============================================================

static void bench_quill()
{
    quill_init();

    // warmup + 确认先前消息完全排空
    for (int i = 0; i < 1000; i++) { QUILL_LOG_INFO(quill_logger, "warmup {}", i); }
    quill_logger->flush_log();

    auto run_case = [&](const char* name, auto&& emit)
    {
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++)
        {
            auto t1 = bench_clock::now();
            emit(i);
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        quill_logger->flush_log();
        print_result("quill", name, times);
    };

    run_case("simple string", [](int) { QUILL_LOG_INFO(quill_logger, "Hello world"); });
    run_case("int + const char*",
             [](int i) { QUILL_LOG_INFO(quill_logger, "int: {}, str: {}", i, "hello"); });
    std::string str_arg = "hello";
    run_case("int + std::string",
             [&](int i) { QUILL_LOG_INFO(quill_logger, "int: {}, str: {}", i, str_arg); });
    run_case("mixed args (int+double+cstr)",
             [](int i) { QUILL_LOG_INFO(quill_logger, "a={} b={} c={}", i, 3.14, "hello"); });
}

// ============================================================
// 多线程吞吐量测试
// ============================================================
struct ThroughputResult
{
    double total_seconds;
    std::size_t total_messages;
    double msg_per_sec;
};

static void print_throughput_header()
{
    std::printf("\n| %-18s | %-22s | %4s | %12s | %14s |\n",
                "Library",
                "Test",
                "Thr",
                "Total msgs",
                "msg/sec");
    std::printf("|%s|%s|%s|%s|%s|\n",
                "------------------",
                "----------------------",
                "----",
                "------------",
                "--------------");
}

static void print_throughput(const char* lib,
                             const char* test,
                             int num_threads,
                             std::size_t total_messages,
                             double seconds)
{
    double mps = static_cast<double>(total_messages) / seconds;
    std::printf("| %-18s | %-22s | %4d | %12zu | %14.0f |\n",
                lib,
                test,
                num_threads,
                total_messages,
                mps);
}

// --- ink_log sync 多线程吞吐量 ---
static void bench_ink_log_sync_throughput(int num_threads)
{
    constexpr int MSGS_PER_THREAD = 100'000;
    auto logger = sync_logger<ThreadSafe::True, "tp_sync">() | MinimalPattern {} | NullSink {};

    std::barrier sync(num_threads);
    std::vector<std::thread> threads;

    auto t1 = bench_clock::now();

    for (int t = 0; t < num_threads; t++)
    {
        threads.emplace_back(
            [&, t]()
            {
                sync.arrive_and_wait();
                for (int i = 0; i < MSGS_PER_THREAD; i++)
                {
                    LOG_INFO(logger, "thread {} msg {}", t, i);
                }
            });
    }

    for (auto& th : threads) { th.join(); }
    auto t2 = bench_clock::now();
    double secs = std::chrono::duration<double>(t2 - t1).count();

    print_throughput("ink_log-sync-mt",
                     "throughput",
                     num_threads,
                     static_cast<std::size_t>(num_threads) * MSGS_PER_THREAD,
                     secs);
}

// --- ink_log async 多线程吞吐量 ---
static void bench_ink_log_async_throughput(int num_threads)
{
    constexpr int MSGS_PER_THREAD = 100'000;
    auto logger = async_logger<"tp_async", 128 * 1024 * 1024, QueueFullPolicy::Block>() |
                  MinimalPattern {} | NullSink {};

    std::barrier sync(num_threads);
    std::vector<std::thread> threads;

    auto t1 = bench_clock::now();

    for (int t = 0; t < num_threads; t++)
    {
        threads.emplace_back(
            [&, t]()
            {
                sync.arrive_and_wait();
                for (int i = 0; i < MSGS_PER_THREAD; i++)
                {
                    LOG_INFO(logger, "thread {} msg {}", t, i);
                }
            });
    }

    for (auto& th : threads) { th.join(); }
    auto t2 = bench_clock::now();
    double secs = std::chrono::duration<double>(t2 - t1).count();

    print_throughput("ink_log-async",
                     "throughput",
                     num_threads,
                     static_cast<std::size_t>(num_threads) * MSGS_PER_THREAD,
                     secs);

    // 等待消费者线程消费完毕（显式 flush，确认全部交付）
    logger.flush();
}

// --- quill 多线程吞吐量 ---
static void bench_quill_throughput(int num_threads)
{
    constexpr int MSGS_PER_THREAD = 100'000;

    quill_init();

    std::barrier sync(num_threads);
    std::vector<std::thread> threads;

    auto t1 = bench_clock::now();

    for (int t = 0; t < num_threads; t++)
    {
        threads.emplace_back(
            [&, t]()
            {
                sync.arrive_and_wait();
                for (int i = 0; i < MSGS_PER_THREAD; i++)
                {
                    QUILL_LOG_INFO(quill_logger, "thread {} msg {}", t, i);
                }
            });
    }

    for (auto& th : threads) { th.join(); }
    auto t2 = bench_clock::now();
    double secs = std::chrono::duration<double>(t2 - t1).count();

    print_throughput("quill",
                     "throughput",
                     num_threads,
                     static_cast<std::size_t>(num_threads) * MSGS_PER_THREAD,
                     secs);

    // 等待 quill 后端消费完毕
    quill_logger->flush_log();
}

// ============================================================
// main
// ============================================================
int main(int argc, char* argv[])
{
    if (argc > 1) { g_iterations = std::atoi(argv[1]); }
    if (g_iterations <= 0) { g_iterations = DEFAULT_ITERATIONS; }

    // ============================================================
    // 第一部分: 单线程热路径延迟
    // ============================================================
    std::printf("\n");
    std::printf("================================================================\n");
    std::printf("  Part 1: 单线程热路径延迟 (hot path latency)\n");
    std::printf("  迭代次数: %d    输出目标: /dev/null\n", g_iterations);
    std::printf("================================================================\n");

    print_header();
    bench_ink_log_sync();
    bench_ink_log_async();
    bench_quill();

    // ============================================================
    // 第二部分: 多线程吞吐量
    // ============================================================
    std::printf("\n");
    std::printf("================================================================\n");
    std::printf("  Part 2: 多线程吞吐量 (throughput)\n");
    std::printf("  每线程消息数: 100,000    输出目标: /dev/null\n");
    std::printf("================================================================\n");

    print_throughput_header();

    for (int nt : {1, 2, 4})
    {
        bench_ink_log_sync_throughput(nt);
        bench_ink_log_async_throughput(nt);
        bench_quill_throughput(nt);
    }

    std::printf("\n");

    // 清理：刷空并停止 Quill 后端
    if (quill_logger) { quill_logger->flush_log(); }
    quill::Backend::stop();

    return 0;
}
