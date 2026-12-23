#include "../log.hpp"
#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>

TEST_CASE("SyncLogger benchmark", "[bench][sync]")
{
    auto st_logger = sync_logger<ThreadSafe::False, "bench_st">() | MinimalPattern {} |
                     ConsoleSink {ConsoleSink::ColorMode::Never};
    auto mt_logger = sync_logger<ThreadSafe::True, "bench_mt">() | MinimalPattern {} |
                     ConsoleSink {ConsoleSink::ColorMode::Never};

    BENCHMARK("SyncLogger ST - simple message")
    { LOG_INFO(st_logger, "bench message"); };

    BENCHMARK("SyncLogger ST - int argument")
    { LOG_INFO(st_logger, "value: {}", 42); };

    BENCHMARK("SyncLogger ST - string argument")
    { LOG_INFO(st_logger, "str: {}", std::string("hello")); };

    BENCHMARK("SyncLogger ST - mixed arguments")
    { LOG_INFO(st_logger, "a={} b={} c={}", 1, 2.0, "three"); };

    BENCHMARK("SyncLogger MT - simple message")
    { LOG_INFO(mt_logger, "bench message"); };

    BENCHMARK("SyncLogger MT - int argument")
    { LOG_INFO(mt_logger, "value: {}", 42); };
}

TEST_CASE("SyncLogger pattern benchmark", "[bench][sync][pattern]")
{
    auto min_logger = sync_logger<ThreadSafe::False, "bench_min">() | MinimalPattern {} |
                      ConsoleSink {ConsoleSink::ColorMode::Never};
    auto def_logger = sync_logger<ThreadSafe::False, "bench_def">() | DefaultPattern {} |
                      ConsoleSink {ConsoleSink::ColorMode::Never};
    auto full_logger = sync_logger<ThreadSafe::False, "bench_full">() | FullPattern {} |
                       ConsoleSink {ConsoleSink::ColorMode::Never};

    BENCHMARK("SyncLogger MinimalPattern")
    { LOG_INFO(min_logger, "min pattern"); };

    BENCHMARK("SyncLogger DefaultPattern")
    { LOG_INFO(def_logger, "default pattern"); };

    BENCHMARK("SyncLogger FullPattern")
    { LOG_INFO(full_logger, "full pattern"); };
}

TEST_CASE("TimeFormatter benchmark", "[bench][time]")
{
    BENCHMARK("TimeFormatter::format_to")
    {
        char buf[64];
        TimeFormatter::format_to(buf, std::chrono::system_clock::now());
    };

    BENCHMARK("TimeFormatter::format_to (cached)")
    {
        char buf[64];
        TimeFormatter::format_to(buf, std::chrono::system_clock::now());
        TimeFormatter::format_to(buf, std::chrono::system_clock::now());
    };
}
