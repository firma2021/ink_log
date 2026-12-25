#include "../log.hpp"
#include "test_sinks.hpp"
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstdlib>
#include <format>
#include <new>
#include <string>
#include <string_view>

// Step 05A 同步格式化快速路径的分配契约：
// - 宏路径格式化到调用线程栈上固定缓冲，消息 <= FormattedMsg::BUFFER_SIZE
//   时不产生堆分配（包括 int+double、短文本、64B/256B 字符串）。
// - 无宏纯文本路径直接复用调用方视图，不构造临时 std::string。
// 与 21_allocation_test.cpp 一样，ASan 接管分配器时跳过。
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kAllocCountingSupported = false;
#else
constexpr bool kAllocCountingSupported = true;
#endif

namespace
{

std::atomic<long long> g_alloc_count {0};
thread_local bool g_track_allocations = false;

struct NullSinkForSyncAlloc
{
    std::size_t writes = 0;

    template <LogLevel Level>
    void write(const FormattedMsg&, ErrorHandler) noexcept
    { ++writes; }

    void write(const FormattedMsg& msg, ErrorHandler handler) noexcept
    { write<LogLevel::info>(msg, handler); }

    void flush(ErrorHandler) noexcept {}
};

template <typename Emit>
long long count_allocations(Emit&& emit)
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

TEST_CASE("Sync format fast path output sanity survives sanitizer builds",
          "[sync][format][step05]")
{
    // 确保该测试目标在 ASan 下跳过分配计数时仍有真实断言（Catch2 全 skip 会返回非 0）
    std::string macro_buf;
    std::string free_buf;
    auto macro_logger = sync_logger<ThreadSafe::False, "sanity_macro">() | MinimalPattern {} |
                        StringSink {macro_buf};
    auto free_logger = sync_logger<ThreadSafe::False, "sanity_free">() | MinimalPattern {} |
                       StringSink {free_buf};

    const std::string long_payload(2048, 'q');
    LOG_INFO(macro_logger, "{}", long_payload);
    free_logger.info("{}", long_payload);
    REQUIRE(macro_buf == free_buf);
    REQUIRE(macro_buf.ends_with("...<truncated>\n"));
}

TEST_CASE("Sync macro path formats <= 1024B messages without heap allocation",
          "[sync][alloc][step05]")
{
    auto logger = sync_logger<ThreadSafe::False, "sync_alloc">() | MinimalPattern {} |
                  NullSinkForSyncAlloc {};

    const std::string payload64(64, 'x');
    const std::string payload256(256, 'y');

    // 预热：捕获管道惰性物化的 call_once/make_shared 等一次性分配
    LOG_INFO(logger, "warm up {}", 0);
    LOG_INFO(logger, "{}", std::string_view {payload256});
    logger.flush();

    if (!kAllocCountingSupported) { SKIP("allocation counting is incompatible with ASAN/TSAN"); }

    const auto int_allocs = count_allocations(
        [&]
        {
            for (int i = 0; i < 100; ++i) { LOG_INFO(logger, "value {}", i); }
        });
    REQUIRE(int_allocs == 0);

    const auto double_allocs = count_allocations(
        [&]
        {
            for (int i = 0; i < 100; ++i)
            {
                LOG_INFO(logger, "value {} {}", 123456789, 1.25);
            }
        });
#if defined(_LIBCPP_VERSION)
    // libc++ 的 std::formatter<double> 在默认精度下会为临时浮点缓冲区分配
    // 堆内存（其实现内部使用 1390B 需求超过 1024B 栈缓冲）；这是 libc++ 标准库
    // 自身的分配，不是 ink_log 的包装开销。直接调用同一 std::format_to_n 作为
    // 基线，断言日志路径不产生任何超出标准库基线的额外分配。
    const auto double_baseline = count_allocations(
        [&]
        {
            for (int i = 0; i < 100; ++i)
            {
                char baseline_buf[FormattedMsg::BUFFER_SIZE];
                const auto baseline_result = std::format_to_n(
                    baseline_buf,
                    static_cast<std::ptrdiff_t>(sizeof(baseline_buf)),
                    "value {} {}",
                    123456789,
                    1.25);
                (void)baseline_result;
            }
        });
    REQUIRE(double_allocs == double_baseline);
#else
    REQUIRE(double_allocs == 0);
#endif

    const auto literal_allocs = count_allocations(
        [&]
        {
            for (int i = 0; i < 100; ++i)
            {
                LOG_INFO(logger, "short literal message");
            }
        });
    REQUIRE(literal_allocs == 0);

    const auto str64_allocs = count_allocations(
        [&]
        {
            for (int i = 0; i < 100; ++i)
            {
                LOG_INFO(logger, "{}", std::string_view {payload64});
            }
        });
    REQUIRE(str64_allocs == 0);

    const auto str256_allocs = count_allocations(
        [&]
        {
            for (int i = 0; i < 100; ++i)
            {
                LOG_INFO(logger, "{}", std::string_view {payload256});
            }
        });
    REQUIRE(str256_allocs == 0);
}

TEST_CASE("Sync macro-free pure-text path avoids temporary std::string",
          "[sync][alloc][step05][macro_free]")
{
    auto logger = sync_logger<ThreadSafe::False, "free_text_alloc">() | MinimalPattern {} |
                  NullSinkForSyncAlloc {};

    const std::string payload64(64, 'x');
    const std::string payload256(256, 'y');
    const std::string extra_long(2048, 'z');

    logger.info("warm up");
    logger.info(FormatWithLocation {std::string_view {payload256}});
    logger.flush();

    if (!kAllocCountingSupported) { SKIP("allocation counting is incompatible with ASAN/TSAN"); }

    const auto text64_allocs = count_allocations(
        [&]
        {
            for (int i = 0; i < 100; ++i)
            {
                logger.info(FormatWithLocation {std::string_view {payload64}});
            }
        });
    REQUIRE(text64_allocs == 0);

    const auto text256_allocs = count_allocations(
        [&]
        {
            for (int i = 0; i < 100; ++i)
            {
                logger.info(FormatWithLocation {std::string_view {payload256}});
            }
        });
    REQUIRE(text256_allocs == 0);

    // 超长纯文本同样直接复用视图并交给既有截断策略，不产生临时字符串
    const auto long_allocs = count_allocations(
        [&]
        {
            for (int i = 0; i < 100; ++i)
            {
                logger.info(FormatWithLocation {std::string_view {extra_long}});
            }
        });
    REQUIRE(long_allocs == 0);
}
