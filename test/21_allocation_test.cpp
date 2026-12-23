#include "../log.hpp"
#include "test_sinks.hpp"
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstdlib>
#include <new>
#include <string>
#include <string_view>
#include <thread>

// 热路径零分配是异步 logger 的核心性能契约：
// 业务线程只做序列化 + 入队，不应触发任何堆分配。
//
// 这里用全局 operator new 计数验证。count > 0 说明有意外拷贝
// （历史问题：std::string 左值曾被捕获进 lambda，每条一次分配）。

// 本测试替换全局 operator new/delete 来计数。ASAN/UBSAN 会自行接管分配器，
// 二者叠加会产生 alloc-dealloc-mismatch，因此在这些构建下跳过。
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kAllocCountingSupported = false;
#else
constexpr bool kAllocCountingSupported = true;
#endif

namespace {

std::atomic<long long> g_alloc_count {0};
thread_local bool g_track = false;
thread_local std::thread::id g_owner_thread {};

// 只统计「调用线程」的分配。后端消费线程在格式化时产生分配是正常的
// （thread_local msg_buf、std::format 内部缓冲），不属于前端热路径成本。
bool should_count()
{
    return g_track && std::this_thread::get_id() == g_owner_thread;
}

struct NullSinkForAlloc
{
    void write(FormattedMsg const&, ErrorHandler) noexcept {}
    void flush(ErrorHandler) noexcept {}
};

} // namespace

#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
void* operator new(std::size_t size)
{
    if (should_count()) { g_alloc_count.fetch_add(1, std::memory_order_relaxed); }
    if (void* p = std::malloc(size)) { return p; }
    throw std::bad_alloc {};
}
void* operator new[](std::size_t size)
{
    if (should_count()) { g_alloc_count.fetch_add(1, std::memory_order_relaxed); }
    if (void* p = std::malloc(size)) { return p; }
    throw std::bad_alloc {};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
#endif

namespace {

// 预热：首次日志会创建线程上下文与 Sink 构造，这些一次性分配不计入热路径。
template <typename Logger>
void warm_up(Logger& logger)
{
    LOG_INFO(logger, "warm up {}", 0);
    logger.flush();
}

template <typename Emit>
long long count_hot_path_allocations(Emit&& emit)
{
    g_owner_thread = std::this_thread::get_id();
    g_alloc_count = 0;
    g_track = true;
    emit();
    g_track = false;
    return g_alloc_count.load();
}

} // namespace

TEST_CASE("Async hot path: int argument allocates nothing", "[async][alloc]")
{
    auto logger = async_logger<"alloc_int">() | MinimalPattern {} | NullSinkForAlloc {};
    logger.set_error_handler([](std::string_view) {});
    warm_up(logger);

    if (!kAllocCountingSupported) { SKIP("allocation counting is incompatible with ASAN/TSAN"); }

    const auto allocs = count_hot_path_allocations(
        [&]
        {
            for (int i = 0; i < 100; ++i) { LOG_INFO(logger, "value {}", i); }
        });
    logger.flush();

    REQUIRE(allocs == 0);
}

TEST_CASE("Async hot path: std::string lvalue is copied into ring buffer, not heap",
          "[async][alloc][regression]")
{
    auto logger = async_logger<"alloc_str">() | MinimalPattern {} | NullSinkForAlloc {};
    logger.set_error_handler([](std::string_view) {});
    warm_up(logger);

    // 超过 SSO 的字符串：如果被捕获进 lambda，每次都会堆分配
    const std::string payload(64, 'x');

    if (!kAllocCountingSupported) { SKIP("allocation counting is incompatible with ASAN/TSAN"); }

    const auto allocs = count_hot_path_allocations(
        [&]
        {
            for (int i = 0; i < 100; ++i) { LOG_INFO(logger, "value {}", payload); }
        });
    logger.flush();

    REQUIRE(allocs == 0);
}

TEST_CASE("Async hot path: string_view and const char* allocate nothing",
          "[async][alloc]")
{
    auto logger = async_logger<"alloc_sv">() | MinimalPattern {} | NullSinkForAlloc {};
    logger.set_error_handler([](std::string_view) {});
    warm_up(logger);

    const std::string backing(64, 'y');
    const std::string_view view {backing};

    if (!kAllocCountingSupported) { SKIP("allocation counting is incompatible with ASAN/TSAN"); }

    const auto allocs = count_hot_path_allocations(
        [&]
        {
            for (int i = 0; i < 100; ++i)
            {
                LOG_INFO(logger, "a {} b {}", view, "literal");
            }
        });
    logger.flush();

    REQUIRE(allocs == 0);
}

TEST_CASE("Async std::string argument survives after the source is destroyed",
          "[async][alloc][lifetime]")
{
    // 内容写入环形缓冲区后，调用方的 string 可以立即销毁。
    std::string buffer;
    auto logger = async_logger<"alloc_lifetime">() | MinimalPattern {} | StringSink {buffer};

    {
        std::string temporary {"this string dies before flush"};
        LOG_INFO(logger, "payload={}", temporary);
    } // temporary 析构

    logger.flush();
    REQUIRE(buffer.find("this string dies before flush") != std::string::npos);
}
