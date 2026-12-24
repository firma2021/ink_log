#include "../log.hpp"
#include "test_sinks.hpp"
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef INK_LOG_MIRRORED_MAPPING_TEST_HOOKS
namespace
{
struct HookGuard
{
    HookGuard()
    {
        ink_log_mapping_test_hook::clear_failure();
        ink_log_mapping_test_hook::clear_granularity_override();
        ink_log_mapping_test_hook::clear_diagnostic_alloc_failure();
    }
    ~HookGuard()
    {
        ink_log_mapping_test_hook::clear_failure();
        ink_log_mapping_test_hook::clear_granularity_override();
        ink_log_mapping_test_hook::clear_diagnostic_alloc_failure();
    }
};

void require_clean_resources()
{
    REQUIRE(ink_log_mapping_test_hook::live() == 0);
    REQUIRE(ink_log_mapping_test_hook::acquired() == ink_log_mapping_test_hook::released());
}

void require_error_details(const std::string& message,
                           const char* platform,
                           std::string_view api_substring,
                           std::size_t q,
                           std::size_t m,
                           std::string_view native_prefix)
{
    INFO("error message: " << message);
    REQUIRE(message.find(std::string("platform=") + platform) != std::string::npos);
    REQUIRE(message.find("api=") != std::string::npos);
    REQUIRE(message.find(api_substring) != std::string::npos);
    REQUIRE(message.find("Q=" + std::to_string(q)) != std::string::npos);
    REQUIRE(message.find("M=" + std::to_string(m)) != std::string::npos);
    REQUIRE(message.find(native_prefix) != std::string::npos);
}

void verify_failure_point(ink_log_mapping_test_hook::FailurePoint point,
                          const char* platform,
                          std::string_view api_substring,
                          std::string_view native_prefix,
                          std::size_t q = 4096)
{
    ink_log_mapping_test_hook::clear_failure();
    std::size_t expected_view = 0;
    {
        MirroredMemoryMapping probe(q);
        REQUIRE(probe.is_mirrored());
        expected_view = probe.view_length();
        REQUIRE(probe.view_length() >= q);
    }
    REQUIRE(ink_log_mapping_test_hook::live() == 0);
    ink_log_mapping_test_hook::reset_stats();

    ink_log_mapping_test_hook::set_failure(point);
    std::string message;
    bool threw = false;
    try
    {
        SpscRingBuffer failed(q);
        (void)failed;
    }
    catch (const std::runtime_error& e)
    {
        threw = true;
        message = e.what();
    }
    REQUIRE(threw);
    require_error_details(message, platform, api_substring, q, expected_view, native_prefix);
    require_clean_resources();

    ink_log_mapping_test_hook::clear_failure();
    ink_log_mapping_test_hook::reset_stats();
    {
        SpscRingBuffer recovered(q);
        REQUIRE(recovered.is_mirrored());
        REQUIRE(recovered.capacity() == q);
        REQUIRE(recovered.view_length() == expected_view);
        auto span = recovered.write_span(32);
        REQUIRE_FALSE(span.empty());
        std::memset(span.data(), 0x66, 32);
        recovered.commit(32);
        auto read = recovered.read_span();
        REQUIRE(read.size() >= 32);
        REQUIRE(read.data()[0] == std::byte {0x66});
        recovered.consume(32);
        recovered.commit_read();
    }
    require_clean_resources();
}

#if defined(__linux__)
std::size_t count_linux_open_fds()
{
    std::size_t count = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd", ec))
    {
        (void)entry;
        ++count;
    }
    REQUIRE_FALSE(ec);
    return count;
}

std::size_t count_linux_mirror_maps()
{
    std::ifstream maps("/proc/self/maps");
    REQUIRE(maps.good());
    std::string line;
    std::size_t count = 0;
    while (std::getline(maps, line))
    {
        if (line.find("ink_log_mirror_") != std::string::npos) { ++count; }
    }
    return count;
}
#endif

void verify_diagnostic_failure_point(ink_log_mapping_test_hook::FailurePoint point)
{
    ink_log_mapping_test_hook::clear_failure();
    ink_log_mapping_test_hook::clear_diagnostic_alloc_failure();
    REQUIRE(ink_log_mapping_test_hook::live() == 0);
    ink_log_mapping_test_hook::reset_stats();
#if defined(__linux__)
    const auto fds_before = count_linux_open_fds();
    const auto maps_before = count_linux_mirror_maps();
#endif
    ink_log_mapping_test_hook::set_failure(point);
    ink_log_mapping_test_hook::fail_next_diagnostic_alloc_once();
    bool caught_bad_alloc = false;
    try
    {
        SpscRingBuffer failed(4096);
        (void)failed;
    }
    catch (const std::bad_alloc&)
    {
        caught_bad_alloc = true;
    }
    catch (...)
    {
    }
    REQUIRE(caught_bad_alloc);
    ink_log_mapping_test_hook::clear_failure();
    ink_log_mapping_test_hook::clear_diagnostic_alloc_failure();
    require_clean_resources();
#if defined(__linux__)
    REQUIRE(count_linux_open_fds() == fds_before);
    REQUIRE(count_linux_mirror_maps() == maps_before);
#endif

    ink_log_mapping_test_hook::reset_stats();
    {
        SpscRingBuffer recovered(4096);
        REQUIRE(recovered.is_mirrored());
        REQUIRE(recovered.capacity() == 4096);
        auto span = recovered.write_span(32);
        REQUIRE_FALSE(span.empty());
        std::memset(span.data(), 0x5a, 32);
        recovered.commit(32);
        auto read = recovered.read_span();
        REQUIRE(read.size() >= 32);
        REQUIRE(read.data()[0] == std::byte {0x5a});
        recovered.consume(32);
        recovered.commit_read();
    }
    require_clean_resources();
}
} // namespace
#endif

TEST_CASE("mapping failure points report detailed errors and release resources",
          "[spsc][mapping][failure]")
{
#ifdef INK_LOG_MIRRORED_MAPPING_TEST_HOOKS
    HookGuard guard;
    REQUIRE(ink_log_mapping_test_hook::live() == 0);
    ink_log_mapping_test_hook::reset_stats();
#if defined(__linux__)
    verify_failure_point(ink_log_mapping_test_hook::FailurePoint::linux_shm_open,
                         "Linux",
                         "shm_open",
                         "errno=");
    verify_failure_point(ink_log_mapping_test_hook::FailurePoint::linux_shm_unlink,
                         "Linux",
                         "shm_unlink",
                         "errno=");
    verify_failure_point(ink_log_mapping_test_hook::FailurePoint::linux_ftruncate,
                         "Linux",
                         "ftruncate",
                         "errno=");
    verify_failure_point(ink_log_mapping_test_hook::FailurePoint::linux_reserve,
                         "Linux",
                         "mmap(reserve)",
                         "errno=");
    verify_failure_point(ink_log_mapping_test_hook::FailurePoint::linux_map_primary,
                         "Linux",
                         "mmap(primary",
                         "errno=");
    verify_failure_point(ink_log_mapping_test_hook::FailurePoint::linux_map_mirror,
                         "Linux",
                         "mmap(mirror",
                         "errno=");
#elif defined(_WIN32)
    verify_failure_point(ink_log_mapping_test_hook::FailurePoint::win_reserve,
                         "Windows",
                         "VirtualAlloc2",
                         "winerror=");
    verify_failure_point(ink_log_mapping_test_hook::FailurePoint::win_split,
                         "Windows",
                         "VirtualFree",
                         "winerror=");
    verify_failure_point(ink_log_mapping_test_hook::FailurePoint::win_create_section,
                         "Windows",
                         "CreateFileMappingW",
                         "winerror=");
    verify_failure_point(ink_log_mapping_test_hook::FailurePoint::win_map_first,
                         "Windows",
                         "MapViewOfFile3(primary)",
                         "winerror=");
    verify_failure_point(ink_log_mapping_test_hook::FailurePoint::win_map_second,
                         "Windows",
                         "MapViewOfFile3(mirror)",
                         "winerror=");
#elif defined(__APPLE__)
    verify_failure_point(ink_log_mapping_test_hook::FailurePoint::mac_allocate,
                         "macOS",
                         "mach_vm_allocate",
                         "kr=");
    verify_failure_point(ink_log_mapping_test_hook::FailurePoint::mac_remap,
                         "macOS",
                         "mach_vm_remap",
                         "kr=");
#else
    FAIL("unsupported platform for mirrored mapping failure test");
#endif

    ink_log_mapping_test_hook::set_granularity_override(3);
    std::string override_message;
    bool override_threw = false;
    try
    {
        SpscRingBuffer invalid_layout(4096);
        (void)invalid_layout;
    }
    catch (const std::runtime_error& e)
    {
        override_threw = true;
        override_message = e.what();
    }
    REQUIRE(override_threw);
    INFO("override message: " << override_message);
    REQUIRE(override_message.find("platform=") != std::string::npos);
    REQUIRE(override_message.find("api=test granularity override") != std::string::npos);
    REQUIRE(override_message.find("Q=4096") != std::string::npos);
    REQUIRE(override_message.find("override=3") != std::string::npos);
    ink_log_mapping_test_hook::clear_granularity_override();
    REQUIRE(ink_log_mapping_test_hook::live() == 0);
    {
        SpscRingBuffer ok(4096);
        REQUIRE(ok.is_mirrored());
    }
    REQUIRE(ink_log_mapping_test_hook::live() == 0);
#else
    SUCCEED("mapping test hooks disabled; failure injection requires INK_LOG_MIRRORED_MAPPING_TEST_HOOKS");
#endif
}

TEST_CASE("lazy context creation propagates mapping failure without Drop or half registration",
          "[spsc][mapping][failure][lazy]")
{
#ifdef INK_LOG_MIRRORED_MAPPING_TEST_HOOKS
    HookGuard guard;
    REQUIRE(ink_log_mapping_test_hook::live() == 0);
    ink_log_mapping_test_hook::reset_stats();
#if defined(__linux__)
    ink_log_mapping_test_hook::set_failure(
        ink_log_mapping_test_hook::FailurePoint::linux_map_primary);
#elif defined(_WIN32)
    ink_log_mapping_test_hook::set_failure(
        ink_log_mapping_test_hook::FailurePoint::win_map_first);
#else
    ink_log_mapping_test_hook::set_failure(
        ink_log_mapping_test_hook::FailurePoint::mac_remap);
#endif

    {
        std::string buffer;
        std::vector<std::string> errors;
        auto logger = async_logger<"lazy_failure", 4096>() | ManualPump{} | MinimalPattern {} |
                      StringSink {buffer};
        logger.set_error_handler([&](std::string_view message)
                                 { errors.emplace_back(message); });

        std::string first_error;
        bool threw = false;
        try
        {
            LOG_INFO(logger, "first");
        }
        catch (const std::runtime_error& e)
        {
            threw = true;
            first_error = e.what();
        }
        REQUIRE(threw);
        REQUIRE(first_error.find("MirroredMemoryMapping[") != std::string::npos);
        REQUIRE(errors.empty());
        REQUIRE(buffer.empty());

        // No half-registered context: poll/flush must finish promptly and not emit Drop.
        REQUIRE_FALSE(logger.poll());
        logger.flush();
        REQUIRE(buffer.empty());
        REQUIRE(errors.empty());

        ink_log_mapping_test_hook::clear_failure();
        LOG_INFO(logger, "second");
        while (logger.poll()) {}
        logger.flush();
        REQUIRE(buffer == "INFO: second\n");
        REQUIRE(errors.empty());
    }
    require_clean_resources();

    // Background mode: failed first use must not leave flush/stop waiting on a
    // nonexistent producer context, and recovery must still work.
    ink_log_mapping_test_hook::reset_stats();
#if defined(__linux__)
    ink_log_mapping_test_hook::set_failure(
        ink_log_mapping_test_hook::FailurePoint::linux_reserve);
#elif defined(_WIN32)
    ink_log_mapping_test_hook::set_failure(
        ink_log_mapping_test_hook::FailurePoint::win_reserve);
#else
    ink_log_mapping_test_hook::set_failure(
        ink_log_mapping_test_hook::FailurePoint::mac_allocate);
#endif
    {
        std::string buffer;
        std::vector<std::string> errors;
        auto logger = async_logger<"lazy_bg_failure", 4096>() | MinimalPattern {} |
                      StringSink {buffer};
        logger.set_error_handler([&](std::string_view message)
                                 { errors.emplace_back(message); });
        REQUIRE_THROWS_AS(([&] { LOG_INFO(logger, "bad"); }()), std::runtime_error);
        REQUIRE(errors.empty());
        REQUIRE(buffer.empty());
        logger.flush();
        REQUIRE(buffer.empty());
        ink_log_mapping_test_hook::clear_failure();
        LOG_INFO(logger, "good");
        logger.flush();
        REQUIRE(buffer == "INFO: good\n");
        REQUIRE(errors.empty());
    }
    require_clean_resources();
#else
    SUCCEED("mapping test hooks disabled; lazy failure test skipped");
#endif
}

TEST_CASE("concurrent first-use mirrored mapping creation succeeds with unique resources",
          "[spsc][mapping][concurrency]")
{
#ifdef INK_LOG_MIRRORED_MAPPING_TEST_HOOKS
    HookGuard guard;
    REQUIRE(ink_log_mapping_test_hook::live() == 0);
    ink_log_mapping_test_hook::reset_stats();
    constexpr int thread_count = 4;
    std::vector<std::string> outputs(static_cast<std::size_t>(thread_count));
    std::vector<std::thread> threads;
    threads.reserve(static_cast<std::size_t>(thread_count));
    for (int i = 0; i < thread_count; ++i)
    {
        threads.emplace_back(
            [&, i]
            {
                auto logger = async_logger<"concurrent_first_use", 4096>() | ManualPump{} |
                              MinimalPattern {} | StringSink {outputs[static_cast<std::size_t>(i)]};
                LOG_INFO(logger, "thread {}", i);
                while (logger.poll()) {}
                logger.flush();
            });
    }
    for (auto& thread : threads) { thread.join(); }
    for (int i = 0; i < thread_count; ++i)
    {
        REQUIRE(outputs[static_cast<std::size_t>(i)] == std::format("INFO: thread {}\n", i));
    }
    require_clean_resources();
#else
    SUCCEED("mapping test hooks disabled; concurrency test skipped");
#endif
}


TEST_CASE("diagnostic allocation failure during mapping error construction releases all resources",
          "[spsc][mapping][failure][diagnostic_alloc]")
{
#ifdef INK_LOG_MIRRORED_MAPPING_TEST_HOOKS
    HookGuard guard;
    REQUIRE(ink_log_mapping_test_hook::live() == 0);
    ink_log_mapping_test_hook::reset_stats();
#if defined(__linux__)
    verify_diagnostic_failure_point(ink_log_mapping_test_hook::FailurePoint::linux_shm_open);
    verify_diagnostic_failure_point(ink_log_mapping_test_hook::FailurePoint::linux_shm_unlink);
    verify_diagnostic_failure_point(ink_log_mapping_test_hook::FailurePoint::linux_ftruncate);
    verify_diagnostic_failure_point(ink_log_mapping_test_hook::FailurePoint::linux_reserve);
    verify_diagnostic_failure_point(ink_log_mapping_test_hook::FailurePoint::linux_map_primary);
    verify_diagnostic_failure_point(ink_log_mapping_test_hook::FailurePoint::linux_map_mirror);
#elif defined(_WIN32)
    verify_diagnostic_failure_point(ink_log_mapping_test_hook::FailurePoint::win_reserve);
    verify_diagnostic_failure_point(ink_log_mapping_test_hook::FailurePoint::win_split);
    verify_diagnostic_failure_point(ink_log_mapping_test_hook::FailurePoint::win_create_section);
    verify_diagnostic_failure_point(ink_log_mapping_test_hook::FailurePoint::win_map_first);
    verify_diagnostic_failure_point(ink_log_mapping_test_hook::FailurePoint::win_map_second);
#elif defined(__APPLE__)
    verify_diagnostic_failure_point(ink_log_mapping_test_hook::FailurePoint::mac_allocate);
    verify_diagnostic_failure_point(ink_log_mapping_test_hook::FailurePoint::mac_remap);
#else
    FAIL("unsupported platform for diagnostic allocation failure test");
#endif
#else
    SUCCEED("mapping test hooks disabled; diagnostic allocation failure test skipped");
#endif
}
