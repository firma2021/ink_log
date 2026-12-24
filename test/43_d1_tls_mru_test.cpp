#include "../log.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

struct NoopSink
{
    void write(const FormattedMsg&, const ErrorHandler&) {}
    void flush(const ErrorHandler&) {}
};

template <>
struct SinkRequirementsTrait<NoopSink>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_producer_event_time = false,
        .needs_producer_thread = false,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

namespace
{

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    #define INK_LOG_TEST43_SKIP_ALLOC_TRACKING 1
constexpr bool kAllocCountingSupported = false;
#else
    #define INK_LOG_TEST43_SKIP_ALLOC_TRACKING 0
constexpr bool kAllocCountingSupported = true;
#endif

struct AllocTracker
{
    static inline std::atomic<long long> live_bytes {0};
    static inline std::atomic<long long> alloc_calls {0};
    static inline std::atomic<long long> free_calls {0};
};

thread_local bool g_track_alloc = false;
thread_local std::thread::id g_owner_thread {};

bool should_track_alloc()
{
    return g_track_alloc && std::this_thread::get_id() == g_owner_thread;
}

struct State
{
    std::atomic<std::uint64_t> writes {0};
    std::atomic<std::uint64_t> bytes {0};
};

class NullRenderedSink final : public ink_log::RuntimeSink
{
public:
    explicit NullRenderedSink(std::shared_ptr<State> state) : state_(std::move(state)) {}

    [[nodiscard]] SinkRequirements requirements() const noexcept override
    {
        return SinkRequirements {
            .fields = 0,
            .mode = SinkMode::rendered_text,
            .time_source = TimeSource::none,
            .needs_producer_event_time = false,
            .needs_producer_thread = false,
            .needs_multiline_metadata = true,
            .adds_color = false,
            .min_level = LogLevel::trace,
            .known = true,
        };
    }

    void write_record(const LogRecordView&, const ErrorHandler&) override {}
    void write_line(const RenderedLine& line, const ErrorHandler&) override
    {
        state_->writes.fetch_add(1, std::memory_order_relaxed);
        state_->bytes.fetch_add(line.size, std::memory_order_relaxed);
    }
    void flush(const ErrorHandler&) override {}
    void sync(const ErrorHandler& handler) override { flush(handler); }

private:
    std::shared_ptr<State> state_;
};

struct alignas(std::max_align_t) AllocHeader
{
    std::size_t size;
};
static_assert(sizeof(AllocHeader) % alignof(std::max_align_t) == 0);

void* tracked_new(std::size_t size)
{
    if (should_track_alloc())
    {
        AllocTracker::alloc_calls.fetch_add(1, std::memory_order_relaxed);
    }
    void* raw = std::malloc(size + sizeof(AllocHeader));
    if (!raw) { throw std::bad_alloc {}; }
    auto* header = static_cast<AllocHeader*>(raw);
    header->size = size;
    AllocTracker::live_bytes.fetch_add(static_cast<long long>(size), std::memory_order_relaxed);
    return static_cast<char*>(raw) + sizeof(AllocHeader);
}

void tracked_delete(void* ptr) noexcept
{
    if (!ptr) { return; }
    auto* raw = static_cast<char*>(ptr) - sizeof(AllocHeader);
    auto* header = reinterpret_cast<AllocHeader*>(raw);
    if (should_track_alloc())
    {
        AllocTracker::free_calls.fetch_add(1, std::memory_order_relaxed);
    }
    AllocTracker::live_bytes.fetch_sub(static_cast<long long>(header->size),
                                       std::memory_order_relaxed);
    std::free(raw);
}

constexpr int kCoreCounts[] = {1, 4, 16, 64, 256};

} // namespace

#if !INK_LOG_TEST43_SKIP_ALLOC_TRACKING
void* operator new(std::size_t size) { return tracked_new(size); }
void* operator new[](std::size_t size) { return tracked_new(size); }
void operator delete(void* ptr) noexcept { tracked_delete(ptr); }
void operator delete[](void* ptr) noexcept { tracked_delete(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { tracked_delete(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { tracked_delete(ptr); }
#endif

TEST_CASE("D1 fast slot switches between live cores and avoids stale core_id hits",
          "[step11][d1][tls]")
{
    using Core = AsyncLoggerCore<SinkList<NoopSink>>;
    auto core_a = std::make_unique<Core>();
    auto core_b = std::make_unique<Core>();
    REQUIRE(core_a->id() != core_b->id());

    // A -> B -> A -> B 在同一线程：交错命中快速槽与线性扫描，始终返回各自 live context。
    ThreadContext* ctx_a = core_a->get_local_context(16 * 1024);
    ThreadContext* ctx_b = core_b->get_local_context(16 * 1024);
    REQUIRE(ctx_a != nullptr);
    REQUIRE(ctx_b != nullptr);
    REQUIRE(ctx_a != ctx_b);
    REQUIRE(core_a->get_local_context(16 * 1024) == ctx_a);
    REQUIRE(core_b->get_local_context(16 * 1024) == ctx_b);
    REQUIRE(core_a->get_local_context(16 * 1024) == ctx_a);

    // Core 析构后创建新 Core：单调 core_id 不同，快速槽不会把旧悬空 context
    // 误命中给新 Core；新 context 必须可用（ASan 下若返回旧指针会立即报错）。
    const auto old_id = core_a->id();
    core_a.reset();
    auto core_c = std::make_unique<Core>();
    REQUIRE(core_c->id() != old_id);
    ThreadContext* ctx_c = core_c->get_local_context(16 * 1024);
    REQUIRE(ctx_c != nullptr);
    REQUIRE(ctx_c->active.load(std::memory_order_acquire));
    REQUIRE(core_c->get_local_context(16 * 1024) == ctx_c);
}

TEST_CASE("D1 sequential Runtimes 1/4/16/64/256 deliver unchanged bytes with zero steady alloc",
          "[step11][d1][runtime]")
{
    constexpr int N = 200;
    const char* tag = "seq";
    // 在独立线程中运行，确保顺序短 Core 使用同一生产者线程 TLS 缓存。
    std::thread worker(
        [&]
        {
            for (const int runtime_count : kCoreCounts)
            {
                ink_log::AsyncOptions opts;
                opts.queue_capacity = 32 * 1024;
                opts.overflow = ink_log::Overflow::block;
                opts.pattern = ink_log::PatternPreset::minimal_pattern;
                opts.manual_pump = true;
                const std::string payload(8, 'a');
                const std::string_view payload_view {payload};
                for (int i = 0; i < runtime_count; ++i)
                {
                    auto state = std::make_shared<State>();
                    ink_log::Runtime runtime(
                        opts,
                        {ink_log::runtime_sink(std::make_shared<NullRenderedSink>(state))});
                    auto log = runtime.async_logger("short");
                    LOG_INFO(log, "{}", payload_view);
                    while (log.poll()) {}
                    log.flush();
                    REQUIRE(state->writes.load(std::memory_order_relaxed) == 1);
                    REQUIRE(state->bytes.load(std::memory_order_relaxed) == 15);
                    runtime.stop();
                }

                auto state = std::make_shared<State>();
                ink_log::Runtime runtime(
                    opts,
                    {ink_log::runtime_sink(std::make_shared<NullRenderedSink>(state))});
                auto log = runtime.async_logger("final");
                // 预热一次创建线程上下文（不计入稳态分配）。
                LOG_INFO(log, "{}", payload_view);
                while (log.poll()) {}
                log.flush();
                state->writes.store(0, std::memory_order_relaxed);
                state->bytes.store(0, std::memory_order_relaxed);

                g_owner_thread = std::this_thread::get_id();
                AllocTracker::alloc_calls.store(0, std::memory_order_relaxed);
                g_track_alloc = true;
                for (int i = 0; i < N; ++i) { LOG_INFO(log, "{}", payload_view); }
                g_track_alloc = false;
                const auto hot_allocs = AllocTracker::alloc_calls.load(std::memory_order_relaxed);
                while (log.poll()) {}
                log.flush();
                REQUIRE(hot_allocs == 0);
                REQUIRE(state->writes.load(std::memory_order_relaxed) == N);
                REQUIRE(state->bytes.load(std::memory_order_relaxed) ==
                        static_cast<std::uint64_t>(N) * 15);
                runtime.stop();
            }
        });
    worker.join();
}

TEST_CASE("D1 thread exit releases TLS cache memory and steady path allocates nothing",
          "[step11][d1][tls][memory]")
{
    ink_log::AsyncOptions opts;
    opts.queue_capacity = 32 * 1024;
    opts.overflow = ink_log::Overflow::block;
    opts.pattern = ink_log::PatternPreset::minimal_pattern;
    opts.manual_pump = true;
    const std::string payload(8, 'b');
    const std::string_view payload_view {payload};

    if (kAllocCountingSupported)
    {
        constexpr int runtime_count = 64;
        const long long before = AllocTracker::live_bytes.load(std::memory_order_acquire);
        std::thread producer(
            [&]
            {
                for (int i = 0; i < runtime_count; ++i)
                {
                    auto state = std::make_shared<State>();
                    ink_log::Runtime runtime(
                        opts,
                        {ink_log::runtime_sink(std::make_shared<NullRenderedSink>(state))});
                    auto log = runtime.async_logger("tmp");
                    LOG_INFO(log, "{}", payload_view);
                    while (log.poll()) {}
                    log.flush();
                }
            });
        producer.join();
        const long long after = AllocTracker::live_bytes.load(std::memory_order_acquire);
        REQUIRE(after == before);
    }
    else
    {
        // Sanitizer 构建跳过自定义分配器计数，但仍运行多 Core 功能路径。
        std::thread producer(
            [&]
            {
                for (int i = 0; i < 16; ++i)
                {
                    auto state = std::make_shared<State>();
                    ink_log::Runtime runtime(
                        opts,
                        {ink_log::runtime_sink(std::make_shared<NullRenderedSink>(state))});
                    auto log = runtime.async_logger("tmp");
                    LOG_INFO(log, "{}", payload_view);
                    while (log.poll()) {}
                    log.flush();
                }
            });
        producer.join();
        SUCCEED("allocation tracking skipped under ASan");
    }
}
