#include "../log.hpp"
#include "test_sinks.hpp"
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdlib>
#include <new>
#include <string>
#include <string_view>

// Step 05B 异步格式化快速路径的分配契约：
// 内置 Pattern 使用栈上有界格式化缓冲（1024B）+ 后端队列已有内存，
// 预热后在稳态不应为 256/1024/1025/2048/8192 字节消息产生堆分配。
// 与 21/29 分配测试一样，ASan 接管分配器时跳过分 配计数用例。
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kAllocCountingSupported = false;
#else
constexpr bool kAllocCountingSupported = true;
#endif

namespace
{

std::atomic<long long> g_alloc_count {0};
thread_local bool g_track_allocations = false;

class NullSinkForAsyncAlloc
{
public:
    template <LogLevel Level>
    void write(const FormattedMsg&, ErrorHandler) noexcept
    {}

    void write(const FormattedMsg&, ErrorHandler) noexcept {}

    void flush(ErrorHandler) noexcept {}
};

long long count_allocations(auto&& emit)
{
    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocations = true;
    emit();
    g_track_allocations = false;
    return g_alloc_count.load(std::memory_order_relaxed);
}

} // namespace

#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
void* operator new(std::size_t size)
{
    if (g_track_allocations) { g_alloc_count.fetch_add(1, std::memory_order_relaxed); }
    if (void* p = std::malloc(size)) { return p; }
    throw std::bad_alloc {};
}
void* operator new[](std::size_t size)
{
    if (g_track_allocations) { g_alloc_count.fetch_add(1, std::memory_order_relaxed); }
    if (void* p = std::malloc(size)) { return p; }
    throw std::bad_alloc {};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
#endif

TEST_CASE("Async format fast path sanity survives sanitizer builds",
          "[async][format][step05b]")
{
    std::string captured;
    auto logger = async_logger<"async_alloc_sanity">() | ManualPump{} | MinimalPattern {} |
                  StringSink {captured};
    const std::string payload(2048, 'q');
    LOG_INFO(logger, "{}", std::string_view {payload});
    logger.flush();
    REQUIRE(captured.ends_with("...<truncated>\n"));
    REQUIRE(captured.size() == FormattedMsg::BUFFER_SIZE - 1);
}

TEST_CASE("Async bounded format path has no heap allocation after warmup",
          "[async][alloc][step05b]")
{
    auto logger = async_logger<"async_alloc">() | ManualPump{} | MinimalPattern {} |
                  NullSinkForAsyncAlloc {};

    // 预热：物化 ThreadContext、snapshot 缓存和 sink 状态。
    LOG_INFO(logger, "{}", std::string_view {"warm"});
    logger.flush();

    if (!kAllocCountingSupported) { SKIP("allocation counting is incompatible with ASAN/TSAN"); }

    for (const std::size_t len : {std::size_t {10}, std::size_t {256}, std::size_t {1023},
                                  std::size_t {1024}, std::size_t {1025}, std::size_t {2048},
                                  std::size_t {8192}})
    {
        const std::string payload(len, 'a');
        const auto allocs = count_allocations(
            [&]
            {
                LOG_INFO(logger, "{}", std::string_view {payload});
                logger.flush();
            });
        REQUIRE(allocs == 0);
        REQUIRE(logger.poll() == false);
    }
}
