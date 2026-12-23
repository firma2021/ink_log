/**
 * 异步日志库热路径延迟基准测试
 * 对比: haclog, quill, reckless, xtr
 *
 * 测量: 单次日志调用的纳秒级延迟(热路径, 不含I/O)
 * 输出: /dev/null 消除磁盘I/O影响
 *
 * 用法: ./hot_path_latency [ iterations_per_test ]
 * 默认: 1,000,000 次/测试
 */

// 先包含所有外部库头文件, 再定义自己的类型, 避免命名冲突
#define HACLOG_HOLD_LOG_MACRO 1
#include "haclog/haclog.h"

#define QUILL_DISABLE_NON_PREFIXED_MACROS
#include "quill/Backend.h"
#include "quill/Frontend.h"
#include "quill/LogMacros.h"
#include "quill/Logger.h"
#include "quill/sinks/FileSink.h"

#include <reckless/severity_log.hpp>
#include <reckless/file_writer.hpp>

#include "xtr/logger.hpp"

// ============================================================
// 标准库
// ============================================================
#include <algorithm>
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

// ============================================================
// 计时工具 (避免与 <ctime> 的 clock_t 冲突)
// ============================================================
using bench_clock = std::chrono::steady_clock;

// ============================================================
// 辅助函数
// ============================================================
static void print_result(const char* lib, const char* test, const std::vector<double>& times)
{
    if (times.empty()) return;

    std::vector<double> sorted = times;
    std::sort(sorted.begin(), sorted.end());

    double sum = 0;
    double mn = sorted.front();
    double mx = sorted.back();
    for (auto t : sorted) sum += t;
    double avg = sum / sorted.size();
    double p50 = sorted[sorted.size() * 50 / 100];
    double p99 = sorted[sorted.size() * 99 / 100];
    double mps = 1e9 / avg;

    std::printf("| %-10s | %-20s | %7.0f | %7.0f | %7.0f | %7.0f | %7.0f | %10.0f |\n",
                lib, test, avg, mn, p50, p99, mx, mps);
}

// ============================================================
// haclog
// ============================================================
static haclog_file_handler_t haclog_handler;
static bool haclog_initialized = false;

static void bench_haclog()
{
    if (!haclog_initialized) {
        memset(&haclog_handler, 0, sizeof(haclog_handler));
        haclog_file_handler_init(&haclog_handler, "/dev/null", "w");
        haclog_handler_set_level((haclog_handler_t *)&haclog_handler, HACLOG_LEVEL_DEBUG);
        haclog_context_add_handler((haclog_handler_t *)&haclog_handler);
        haclog_backend_run();
        haclog_initialized = true;
    }

    haclog_thread_context_init();

    // warmup
    for (int i = 0; i < 1000; i++)
        HACLOG_INFO("warmup %d", i);

    // 测试1: 简单字符串
    {
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++) {
            auto t1 = bench_clock::now();
            HACLOG_INFO("Hello world");
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("haclog", "simple string", times);
    }

    // 测试2: 整数+字符串
    {
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++) {
            auto t1 = bench_clock::now();
            HACLOG_INFO("int: %d, str: %s", i, "hello");
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("haclog", "int + const char*", times);
    }

    haclog_thread_context_cleanup();
}

// ============================================================
// quill
// ============================================================
static quill::Logger* quill_logger = nullptr;

static void bench_quill()
{
    if (!quill_logger) {
        quill::Backend::start();
        auto sink = quill::Frontend::create_or_get_sink<quill::FileSink>(
            "/dev/null",
            quill::FileSinkConfig{},
            quill::FileEventNotifier{});
        quill_logger = quill::Frontend::create_or_get_logger("bench", sink);
    }

    // warmup
    for (int i = 0; i < 1000; i++)
        QUILL_LOG_INFO(quill_logger, "warmup {}", i);

    // 测试1: 简单字符串
    {
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++) {
            auto t1 = bench_clock::now();
            QUILL_LOG_INFO(quill_logger, "Hello world");
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("quill", "simple string", times);
    }

    // 测试2: 整数+字符串
    {
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++) {
            auto t1 = bench_clock::now();
            QUILL_LOG_INFO(quill_logger, "int: {}, str: {}", i, "hello");
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("quill", "int + const char*", times);
    }

    // 测试3: std::string 参数
    {
        std::string str_arg = "hello";
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++) {
            auto t1 = bench_clock::now();
            QUILL_LOG_INFO(quill_logger, "int: {}, str: {}", i, str_arg);
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("quill", "int + std::string", times);
    }
}

// ============================================================
// reckless
// ============================================================
using reckless_log_t = reckless::severity_log<
    reckless::indent<4>,
    ' ',
    reckless::severity_field,
    reckless::timestamp_field
>;

static reckless::file_writer* reckless_writer = nullptr;
static reckless_log_t* reckless_log = nullptr;

static void bench_reckless()
{
    if (!reckless_log) {
        reckless_writer = new reckless::file_writer("/dev/null");
        // 使用 4MB 输入缓冲区(默认64KB太小, 容易满阻塞)
        reckless_log = new reckless_log_t(reckless_writer, 4 * 1024 * 1024, 64 * 1024);
    }

    // warmup
    for (int i = 0; i < 1000; i++)
        reckless_log->info("warmup %d", i);

    // 测试1: 简单字符串
    {
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++) {
            auto t1 = bench_clock::now();
            reckless_log->info("Hello world");
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("reckless", "simple string", times);
    }

    // 测试2: 整数+字符串(const char*)
    {
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++) {
            auto t1 = bench_clock::now();
            reckless_log->info("int: %d, str: %s", i, "hello");
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("reckless", "int + const char*", times);
    }

    // 测试3: std::string 参数
    {
        std::string str_arg = "hello";
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++) {
            auto t1 = bench_clock::now();
            reckless_log->info("int: %d, str: %s", i, str_arg);
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("reckless", "int + std::string", times);
    }
}

// ============================================================
// xtr
// ============================================================
static xtr::logger* xtr_logger_ptr = nullptr;
static xtr::sink xtr_sink;

static void bench_xtr()
{
    if (!xtr_logger_ptr) {
        FILE* fp = std::fopen("/dev/null", "w");
        xtr_logger_ptr = new xtr::logger(fp);
        xtr_sink = xtr_logger_ptr->get_sink("bench");
    }

    // warmup
    for (int i = 0; i < 1000; i++)
        XTR_LOG(xtr_sink, "warmup {}", i);

    // 测试1: 简单字符串
    {
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++) {
            auto t1 = bench_clock::now();
            XTR_LOG(xtr_sink, "Hello world");
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("xtr", "simple string", times);
    }

    // 测试2: 整数+字符串
    {
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++) {
            auto t1 = bench_clock::now();
            XTR_LOG(xtr_sink, "int: {}, str: {}", i, "hello");
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("xtr", "int + const char*", times);
    }

    // 测试3: std::string 参数
    {
        std::string str_arg = "hello";
        std::vector<double> times;
        times.reserve(g_iterations);
        for (int i = 0; i < g_iterations; i++) {
            auto t1 = bench_clock::now();
            XTR_LOG(xtr_sink, "int: {}, str: {}", i, str_arg);
            auto t2 = bench_clock::now();
            times.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
        }
        print_result("xtr", "int + std::string", times);
    }
}

// ============================================================
// main
// ============================================================
int main(int argc, char* argv[])
{
    if (argc > 1) g_iterations = std::atoi(argv[1]);
    if (g_iterations <= 0) g_iterations = DEFAULT_ITERATIONS;

    std::printf("\n=== 异步日志库热路径延迟基准测试 ===\n");
    std::printf("迭代次数: %d\n", g_iterations);
    std::printf("输出目标: /dev/null\n");
    std::printf("测试线程: 1 (单线程热路径延迟)\n\n");

    std::printf("| %-10s | %-20s | %7s | %7s | %7s | %7s | %7s | %10s |\n",
                "Library", "Test", "avg(ns)", "min(ns)", "p50(ns)", "p99(ns)", "max(ns)", "msg/sec");
    std::printf("|%s|%s|%s|%s|%s|%s|%s|%s|\n",
                "----------", "--------------------", "-------", "-------", "-------", "-------", "-------", "----------");

    bench_haclog();
    bench_quill();
    bench_reckless();
    bench_xtr();

    std::printf("\n");

    // 清理 (让后端线程有时间消费完缓冲区)
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    return 0;
}
