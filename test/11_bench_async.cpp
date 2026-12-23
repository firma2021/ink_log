#include "../log.hpp"
#include <atomic>
#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>
#include <thread>

TEST_CASE("AsyncLogger single-thread benchmark", "[bench][async]")
{
    auto logger = async_logger<"bench_async">() | MinimalPattern {} | ConsoleSink {};

    BENCHMARK("AsyncLogger - simple message")
    { LOG_INFO(logger, "bench async message"); };

    BENCHMARK("AsyncLogger - int argument")
    { LOG_INFO(logger, "value: {}", 42); };

    BENCHMARK("AsyncLogger - const char* argument")
    { LOG_INFO(logger, "str: {}", "hello"); };

    BENCHMARK("AsyncLogger - std::string argument")
    {
        std::string s = "world";
        LOG_INFO(logger, "str: {}", s);
    };

    BENCHMARK("AsyncLogger - string_view argument")
    {
        std::string_view sv = "view";
        LOG_INFO(logger, "sv: {}", sv);
    };

    BENCHMARK("AsyncLogger - mixed arguments")
    { LOG_INFO(logger, "a={} b={} c={}", 1, "two", std::string_view("three")); };
}

TEST_CASE("AsyncLogger pattern benchmark", "[bench][async][pattern]")
{
    auto min_logger = async_logger<"bench_async_min">() | MinimalPattern {} | ConsoleSink {};
    auto def_logger = async_logger<"bench_async_def">() | DefaultPattern {} | ConsoleSink {};
    auto full_logger = async_logger<"bench_async_full">() | FullPattern {} | ConsoleSink {};

    BENCHMARK("AsyncLogger MinimalPattern")
    { LOG_INFO(min_logger, "min pattern"); };

    BENCHMARK("AsyncLogger DefaultPattern")
    { LOG_INFO(def_logger, "default pattern"); };

    BENCHMARK("AsyncLogger FullPattern")
    { LOG_INFO(full_logger, "full pattern"); };
}

TEST_CASE("AsyncLogger throughput benchmark", "[bench][async][throughput]")
{
    auto logger = async_logger<"bench_tp">() | MinimalPattern {} | ConsoleSink {};
    BENCHMARK("AsyncLogger 1000 msgs single thread")
    {
        for (int i = 0; i < 1000; ++i) { LOG_INFO(logger, "throughput {}", i); }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    };
}

TEST_CASE("Sync vs Async comparison benchmark", "[bench][comparison]")
{
    auto sync_log =
        sync_logger<ThreadSafe::False, "bench_cmp_sync">() | MinimalPattern {} | ConsoleSink {};
    auto async_log = async_logger<"bench_cmp_async">() | MinimalPattern {} | ConsoleSink {};

    BENCHMARK("SyncLogger - hot path latency")
    { LOG_INFO(sync_log, "latency test"); };

    BENCHMARK("AsyncLogger - hot path latency")
    { LOG_INFO(async_log, "latency test"); };
}
