#pragma once

#ifndef INK_LOG_ENABLE_TLS_MRU_FASTPATH
    #define INK_LOG_ENABLE_TLS_MRU_FASTPATH 1
#endif

#include "common.hpp"
#include "dispatch_plan.hpp"
#include "format.hpp"
#include "memory.hpp"
#include "serialize.hpp"
#include "signal.hpp"
#include "sink_list.hpp"
#include "time.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#ifdef __linux__
    #include <pthread.h>
    #include <sched.h>
#endif
// ==========================================
// ThreadContext：每线程 SPSC 队列（借鉴 Quill）
// 多线程共用 AsyncLogger 时，每个线程写入自己的 SPSC 队列
// 后端线程轮询所有 ThreadContext 的队列，将 MPMC 转化为 N×SPSC
// ==========================================
class ThreadContext
{
public:
    explicit ThreadContext(std::size_t capacity = 256 * 1024,
                           MirroredMemoryMapping::HugePagesPolicy huge_pages =
                               MirroredMemoryMapping::HugePagesPolicy::Try)
        : ring_buf(capacity, huge_pages)
    {}

    SpscRingBuffer ring_buf;
    std::atomic<std::size_t> dropped_count {0};
    std::atomic<bool> active {true};
    // flush 目标水位（绝对写位置）：控制面发布，消费者按此判断是否排空到边界。
    alignas(64) std::atomic<std::size_t> flush_target {0};

    std::size_t read_dropped() noexcept
    {
        if (dropped_count.load(std::memory_order_relaxed) == 0) { return 0; }
        return dropped_count.exchange(0, std::memory_order_relaxed);
    }
};

// 线程本地缓存项：Core 编号 + 该线程的 context。
// 只保存裸指针，所有权归 Core 的 contexts 容器。条目不会跨 Core 清除，
// 而是靠单调递增 core_id 校验归属，旧 Core 销毁后不会误命中新 Core 的 context；
// 条目保留到生产者线程退出。
struct ThreadLocalEntry
{
    std::uint64_t core_id;
    ThreadContext* ctx;
};

// ==========================================
// AsyncLoggerCore：消费者线程核心
// 每个 Core 拥有独立的 ThreadContext 注册表
// 轮询所有本 Core 管理的 ThreadContext 的 SPSC 队列
// ==========================================

// std::atomic<std::shared_ptr<T>> 是 C++20 标准接口，但 libc++ 尚未实现
// （Apple libc++ 与 Ubuntu libc++ 21 都会落入主模板的 trivially_copyable
// static_assert）。存在该特性宏时保持原生 std::atomic 无锁路径；缺失时用
// 互斥量保护 shared_ptr，保持相同的配置期发布/读取语义。error_handler 只在
// 设置阶段与每批/控制路径读取快照，不处于每消息热路径。
#if defined(__cpp_lib_atomic_shared_ptr) && __cpp_lib_atomic_shared_ptr >= 201711L
template <typename T>
using AtomicSharedPtr = std::atomic<std::shared_ptr<T>>;
#else
template <typename T>
class AtomicSharedPtr
{
public:
    [[nodiscard]] std::shared_ptr<T> load(
        std::memory_order = std::memory_order_seq_cst) const
    {
        std::lock_guard lock(mutex_);
        return value_;
    }

    void store(std::shared_ptr<T> value,
               std::memory_order = std::memory_order_seq_cst)
    {
        std::lock_guard lock(mutex_);
        value_ = std::move(value);
    }

private:
    mutable std::mutex mutex_;
    std::shared_ptr<T> value_;
};
#endif

template <typename SinksType = DefaultSinks>
class AsyncLoggerCore
{
    using SinksTuple = SinkTuple_t<SinksType>;
    static constexpr bool kWithEventTime =
        SinkListProducerMetadataTrait<SinksType>::needs_event_time;
    static constexpr bool kWithProducerThread =
        SinkListProducerMetadataTrait<SinksType>::needs_producer_thread;
    static constexpr bool kUsesRecordMetadata = kWithEventTime || kWithProducerThread;
    static constexpr bool kNeedsRenderedLine = sink_list_uses_rendered_line_v<SinksType>;
    static constexpr bool kUniversalRuntimeBridge = sink_list_runtime_plan_aware_v<SinksType>;
    struct NoRuntimeDispatchFlags
    {};
    using RuntimeFlagsStorage = std::conditional_t<kUniversalRuntimeBridge,
                                                   RuntimeDispatchFlags,
                                                   NoRuntimeDispatchFlags>;

    enum class LifecycleState : std::uint8_t
    {
        Created,
        RunningBackground,
        RunningManual,
        Stopping,
        Stopped,
    };

public:
    AsyncLoggerCore() : core_id_(next_core_id()) {}

    // 从 Sink 值构造
    template <typename... Args>
    requires (sizeof...(Args) == std::tuple_size_v<SinksTuple>)
    explicit AsyncLoggerCore(Args&&... args)
        : sink_tuple(std::forward<Args>(args)...), core_id_(next_core_id())
    {
        if constexpr (kUniversalRuntimeBridge)
        {
            runtime_flags_storage_ =
                SinkListRuntimePlanAware<SinksType>::flags_from_sinks(sink_tuple);
        }
    }

    AsyncLoggerCore(const AsyncLoggerCore&) = delete;
    AsyncLoggerCore& operator=(const AsyncLoggerCore&) = delete;

    ~AsyncLoggerCore() { stop(); }

    // 进程内唯一标识：线程本地缓存用它判断 Core 是否仍然有效，
    // 避免 Core 销毁后新对象复用同一地址导致缓存命中悬垂的 ThreadContext。
    [[nodiscard]] std::uint64_t id() const noexcept { return core_id_; }

    // 后端线程配置（来自 Quill）
    struct BackendConfig
    {
        int cpu_affinity = -1;    // CPU 亲和性绑定，-1 = 不绑定
        bool manual_pump = false; // true = 不创建后台线程，由调用方 poll()
    };

    void start() { start(BackendConfig {}); }

    void start(BackendConfig config)
    {
        std::unique_lock lk(lifecycle_mutex);
        if (lifecycle_state_ == LifecycleState::RunningBackground ||
            lifecycle_state_ == LifecycleState::RunningManual ||
            lifecycle_state_ == LifecycleState::Stopping)
        {
            return;
        }
        manual_pump_.store(config.manual_pump, std::memory_order_release);
        running.store(true, std::memory_order_release);
        if (config.manual_pump)
        {
            lifecycle_state_ = LifecycleState::RunningManual;
            return;
        }
        lifecycle_state_ = LifecycleState::RunningBackground;
        backend_thread = std::thread(&AsyncLoggerCore::consume_loop, this);
        // CPU 亲和性绑定：减少调度延迟和缓存失效（来自 Quill）
        if (config.cpu_affinity >= 0) { bind_backend_thread(config.cpu_affinity); }
    }

    // 手动驱动：消费当前所有可见消息，返回是否消费到数据。
    //
    // 约定：只在 BackendConfig::manual_pump == true 时由调用方使用。
    // 同一时间只允许一个 poll_once 在消费；在 shared backend / 外部消费者场景下，
    // consumer_mutex 串行化 poll、flush_all 与 sink flush。
    bool poll()
    {
        if (!manual_pump_.load(std::memory_order_acquire)) { return false; }
        std::scoped_lock lk(consumer_mutex);
        if (!running.load(std::memory_order_acquire)) { return false; }
        return poll_once();
    }

    [[nodiscard]] bool is_manual_pump() const noexcept
    { return manual_pump_.load(std::memory_order_acquire); }

    [[nodiscard]] bool is_stopped()
    {
        std::scoped_lock lk(lifecycle_mutex);
        return lifecycle_state_ == LifecycleState::Stopped;
    }

    // Step 06A：后端批次共享时间是否需要采集。
    // 直接构造 Core 时默认 true（保守兼容）；AsyncLogger 按 PatternRequirements
    // 设置精确值；SharedBackend 初始 false，共享 logger 按 OR 升级。
    void set_shared_time_required(bool required) noexcept
    { needs_shared_time_.store(required, std::memory_order_release); }

    void require_shared_time_if_needed(bool required) noexcept
    {
        if (required) { needs_shared_time_.store(true, std::memory_order_release); }
    }

    [[nodiscard]] bool shared_time_required() const noexcept
    { return needs_shared_time_.load(std::memory_order_acquire); }

#ifdef INK_LOG_ASYNC_TEST_HOOKS
    void test_set_flush_ticket_counters(std::uint64_t value) noexcept
    {
        flush_request.store(value, std::memory_order_relaxed);
        flush_done.store(value, std::memory_order_relaxed);
    }

    [[nodiscard]] static bool test_ticket_reached(std::uint64_t done, std::uint64_t ticket) noexcept
    { return ticket_reached(done, ticket); }
#endif

private:
    void bind_backend_thread(int cpu) noexcept
    {
#ifdef __linux__
        cpu_set_t cpuset;
        CPU_ZERO(&cpuset);
        CPU_SET(static_cast<std::size_t>(cpu), &cpuset);
        ::pthread_setaffinity_np(backend_thread.native_handle(), sizeof(cpuset), &cpuset);
#else
        (void)cpu;
#endif
    }

public:
    void stop()
    {
        std::thread thread_to_join;
        {
            std::unique_lock lk(lifecycle_mutex);
            if (lifecycle_state_ == LifecycleState::Stopping)
            {
                lifecycle_cv.wait(lk,
                                  [this] { return lifecycle_state_ != LifecycleState::Stopping; });
                return;
            }
            if (lifecycle_state_ == LifecycleState::Stopped)
            {
                // Step 07B：stop() 已完成排空/刷新；幂等重复 stop 不再重复触发 Sink。
                return;
            }

            lifecycle_state_ = LifecycleState::Stopping;
            running.store(false, std::memory_order_release);
            wake_counter.fetch_add(1, std::memory_order_release);
            wake_counter.notify_one();
            if (backend_thread.joinable()) { thread_to_join = std::move(backend_thread); }
        }
#ifdef INK_LOG_ASYNC_TEST_HOOKS
        ink_log_test_hook::invoke(ink_log_test_hook::on_stop_begin);
#endif
        if (thread_to_join.joinable()) { thread_to_join.join(); }

        // 后端线程已收回：先排空并刷新 Sink，再结算所有等待中的 flush 票据，
        // 保证等待者返回时刷新已经真实完成；consumer_mutex 与手动 poll/flush 串行化。
        flush_all();
        const auto outstanding = flush_request.load(std::memory_order_acquire);
        settle_flush_done_to(outstanding);
        {
            // 停止期间到达的 sync 请求也必须完成并唤醒等待者。
            std::scoped_lock lk(consumer_mutex);
            service_pending_sink_sync();
        }

        {
            std::scoped_lock lk(lifecycle_mutex);
            lifecycle_state_ = LifecycleState::Stopped;
        }
        lifecycle_cv.notify_all();
    }

    // 获取/创建当前线程在本 Core 中的 ThreadContext
    ThreadContext* get_local_context(std::size_t capacity = 256 * 1024)
    {
        auto& cache = get_tl_cache();
#if INK_LOG_ENABLE_TLS_MRU_FASTPATH
        if (cache.last_core_id == core_id_ && cache.last_ctx != nullptr) [[likely]]
        {
            return cache.last_ctx;
        }
        for (auto& [core_id, ctx] : cache.entries)
        {
            if (core_id == core_id_ && ctx) [[likely]]
            {
                cache.last_core_id = core_id_;
                cache.last_ctx = ctx;
                return ctx;
            }
        }
#else
        for (auto& [core_id, ctx] : cache)
        {
            if (core_id == core_id_ && ctx) [[likely]] { return ctx; }
        }
#endif

        // 先用 unique_ptr 持有，emplace_back 抛异常时自动释放，避免泄漏裸指针
        auto owned_ctx = std::make_unique<ThreadContext>(capacity);
        ThreadContext* ctx = owned_ctx.get();
        {
            std::scoped_lock lk(contexts_mutex);
            contexts.emplace_back(std::move(owned_ctx));
        }
        contexts_version.fetch_add(1, std::memory_order_release);
        // 通知消费者线程：新线程注册，需要刷新线程列表快照
        wake_counter.fetch_add(1, std::memory_order_release);
        wake_counter.notify_one();

#if INK_LOG_ENABLE_TLS_MRU_FASTPATH
        cache.entries.push_back({core_id_, ctx});
        cache.last_core_id = core_id_;
        cache.last_ctx = ctx;
#else
        cache.push_back({core_id_, ctx});
#endif
        return ctx;
    }

    // 唤醒消费者线程（来自 Quill 的 atomic notify 模式，替代 condition_variable）
    void notify()
    {
        wake_counter.fetch_add(1, std::memory_order_release);
        wake_counter.notify_one();
#ifdef INK_LOG_ASYNC_TEST_HOOKS
        ink_log_test_hook::invoke(ink_log_test_hook::after_wake_notify);
#endif
    }

    // 阻塞 flush：请求后端排空到调用时的全局写位置边界并刷新 Sink。
    // 边界在发票前按线程上下文捕获；持续写入不会阻止票据完成。
    void flush_async()
    {
        std::uint64_t ticket = 0;
        bool issued = false;
        bool already_stopped = false;
        {
            std::unique_lock lk(lifecycle_mutex);
            while (lifecycle_state_ == LifecycleState::Stopping)
            {
                lifecycle_cv.wait(lk,
                                  [this] { return lifecycle_state_ != LifecycleState::Stopping; });
            }
            if (lifecycle_state_ == LifecycleState::RunningBackground)
            {
                // 先捕获目标再发布票据：消费者看到票据时边界已可见。
                capture_flush_targets();
                ticket = flush_request.fetch_add(1, std::memory_order_acq_rel) + 1;
                issued = true;
            }
            else if (lifecycle_state_ == LifecycleState::Stopped) { already_stopped = true; }
        }
        if (!issued)
        {
            // ManualPump / 未启动：当前线程直接排空并刷新，与手动消费串行。
            // 已 Stopped 的 Core 在 stop() 中已完成排空/刷新，重复 flush 不再触发 Sink。
            if (already_stopped) { return; }
            flush_all();
            return;
        }

        notify();
#ifdef INK_LOG_ASYNC_TEST_HOOKS
        ink_log_test_hook::invoke(ink_log_test_hook::after_flush_ticket);
#endif

        auto seen = flush_done.load(std::memory_order_acquire);
        while (!ticket_reached(seen, ticket))
        {
            flush_done.wait(seen, std::memory_order_acquire);
            seen = flush_done.load(std::memory_order_acquire);
        }
    }

    // Step 07A：先按 flush 语义等待目标消息被消费并刷新用户态缓冲，再请求
    // Sink::sync()（文件 Sink 为 flush + fsync/_commit，其他 Sink 默认退化为 flush）。
    // 后台消费模式下 sync 由后端消费线程执行，避免与 Sink 写出并发竞争。
    void sync_sinks()
    {
        flush_async();

        std::uint64_t ticket = 0;
        bool issued = false;
        {
            std::unique_lock lk(lifecycle_mutex);
            while (lifecycle_state_ == LifecycleState::Stopping)
            {
                lifecycle_cv.wait(lk,
                                  [this] { return lifecycle_state_ != LifecycleState::Stopping; });
            }
            if (lifecycle_state_ == LifecycleState::RunningBackground)
            {
                ticket = sink_sync_request.fetch_add(1, std::memory_order_acq_rel) + 1;
                issued = true;
            }
        }
        if (!issued)
        {
            std::scoped_lock lk(consumer_mutex);
            auto snapshot = error_handler.load(std::memory_order_acquire);
            sync_all_sinks(sink_tuple, deref_handler(snapshot));
            return;
        }

        notify();
        auto seen = sink_sync_done.load(std::memory_order_acquire);
        while (!ticket_reached(seen, ticket))
        {
            sink_sync_done.wait(seen, std::memory_order_acquire);
            seen = sink_sync_done.load(std::memory_order_acquire);
        }
    }

    // 设置自动刷新阈值：消费到 >= threshold 的消息后立即 flush Sink。
    void set_flush_on(std::optional<LogLevel> threshold) noexcept
    { flush_on.store(threshold, std::memory_order_relaxed); }

    // 设置按条数刷新：每消费满 count 条 flush 一次。0 表示关闭。
    void set_flush_every(std::size_t count) noexcept
    { flush_every.store(count, std::memory_order_relaxed); }

    // 仅刷新 Sink（不消费队列）。手动驱动模式下排空后调用。
    void flush_sinks_now()
    {
        std::scoped_lock lk(consumer_mutex);
        // 持有快照，保证引用的对象在调用期间存活
        auto snapshot = error_handler.load(std::memory_order_acquire);
        flush_all_sinks(sink_tuple, deref_handler(snapshot));
    }

    // 获取 sink_tuple 引用（供 trampoline 等使用）
    SinksTuple& get_sinks() noexcept { return sink_tuple; }

    // Universal Public Bridge：配置阶段发布到 Core 的不可变计划标志；
    // 旧 API 模板不读取，返回静态默认值且无额外成员。
    [[nodiscard]] const RuntimeDispatchFlags& runtime_dispatch_flags() const noexcept
    {
        if constexpr (kUniversalRuntimeBridge) { return runtime_flags_storage_; }
        else
        {
            static constexpr RuntimeDispatchFlags defaults {};
            return defaults;
        }
    }

    // 设置错误处理回调（线程安全：后台消费端可能正在读取）
    void set_error_handler(ErrorHandler handler)
    {
        error_handler.store(std::make_shared<const ErrorHandler>(std::move(handler)),
                            std::memory_order_release);
    }

    // 安装信号处理器：崩溃时自动 flush 异步日志
    // 设计来自 Quill (alarm 超时保底) + Reckless (SA_RESETHAND/sigfillset)
    // 注意：同一进程内只需对同一个 Core 调用一次
    void install_signal_handler() { install_signal_handler(SignalHandler::Config {}); }

    void install_signal_handler(SignalHandler::Config config)
    {
        // 捕获 this 指针用于静态回调
        static AsyncLoggerCore* signal_handler_core = this;
        SignalHandler::install(
            []()
            {
                if (signal_handler_core) { signal_handler_core->flush_all(); }
            },
            config);
    }

    // 空 handler 的稳定引用：避免每条消息构造临时 std::function
    static const ErrorHandler& empty_error_handler() noexcept
    {
        static const ErrorHandler instance {};
        return instance;
    }

    // 读取当前错误处理器（不拷贝）。调用方必须持有 handler_snapshot 保证其存活。
    [[nodiscard]] static const ErrorHandler& deref_handler(
        const std::shared_ptr<const ErrorHandler>& snapshot) noexcept
    { return snapshot ? *snapshot : empty_error_handler(); }


    // 报告错误（内部使用）
    void report_error(std::string_view msg) noexcept
    {
        // 读取快照：即使并发调用 set_error_handler，也只会看到完整构造的 function。
        auto handler = error_handler.load(std::memory_order_acquire);
        if (handler && *handler) { (*handler)(msg); }
        else
        {
            default_error_handler(msg);
        }
    }

private:
    struct ThreadLocalEntry
    {
        std::uint64_t core_id;
        ThreadContext* ctx;
    };

#if INK_LOG_ENABLE_TLS_MRU_FASTPATH
    // MRU 快速槽与 entries 属于同一生产者线程的 TLS 状态；快速槽只保存
    // (core_id, ctx) 快照，不拥有 ThreadContext，不增加堆分配/锁/shared_ptr。
    // 命中条件严格同时检查单调 core_id 与 ctx 非空，Core 销毁后旧 core_id 不会
    // 匹配新 Core，因此不会返回旧 Core 的悬空 ThreadContext。
    struct ThreadLocalCache
    {
        std::uint64_t last_core_id = 0;
        ThreadContext* last_ctx = nullptr;
        std::vector<ThreadLocalEntry> entries;
    };

    static ThreadLocalCache& get_tl_cache()
    {
        static thread_local ThreadLocalCache cache;
        return cache;
    }
#else
    static std::vector<ThreadLocalEntry>& get_tl_cache()
    {
        static thread_local std::vector<ThreadLocalEntry> cache;
        return cache;
    }
#endif

    // 版本号快照：稳态下必须完全无锁，只在有新线程注册/注销时才加锁重建。
    //
    // 正确性要点：local_ver 记录的是「持锁后重读」的版本号。若在加锁前读版本，
    // 另一线程可能在读与加锁之间注册，导致 local_ver 记成旧值，此后永远认为
    // 快照最新，新线程队列永远不会被消费。
    const std::vector<ThreadContext*>& get_snapshot()
    {
        // 快速路径：无锁。稳态下每轮消费只走这里。
        auto ver = contexts_version.load(std::memory_order_acquire);
        if (ver == local_ver && !local_cache.empty()) { return local_cache; }

        std::scoped_lock lk(contexts_mutex);
        // 锁内重读：覆盖「读版本之后、拿到锁之前」发生的注册
        ver = contexts_version.load(std::memory_order_relaxed);
        std::erase_if(contexts, [](const auto& ctx) { return !ctx->active.load(); });
        local_cache.clear();
        local_cache.reserve(contexts.size());
        for (const auto& ctx : contexts) { local_cache.push_back(ctx.get()); }
        local_ver = ver;
        return local_cache;
    }

    // 消费者主循环：轮询所有线程的 SPSC 队列，反序列化并格式化输出
    // 流程: get_snapshot() 获取活跃线程列表 → 遍历各线程的 read_span →
    //       读取 DispatchFunction 指针调用 trampoline → write_all_sinks_runtime 输出 →
    //       consume 提交读取 → 每轮结束 commit_read 刷新未提交读取
    void consume_loop()
    {
#ifdef INK_LOG_ASYNC_TEST_HOOKS
        // 测试钩子：后台线程入口触发一次，用于验证惰性物化与后端线程数量，
        // 不依赖进程级 /proc/self/task 统计（避免混入 TSan 内部线程）。
        ink_log_test_hook::invoke(ink_log_test_hook::on_backend_thread_start);
#endif
        while (running.load(std::memory_order_relaxed) || has_pending_data())
        {
            const bool any_data = poll_once();
            service_pending_sink_sync();

            if (!any_data)
            {
#ifdef INK_LOG_ASYNC_TEST_HOOKS
                ink_log_test_hook::invoke(ink_log_test_hook::after_idle_poll);
#endif
                // 有未结算的 flush 请求时不能无限期阻塞：flush 的语义是
                // “排空已提交消息”，生产者可能仍在并发提交。
                // 这里不能用 wake_counter.wait：它只在新数据到达时递增，
                // flush 请求未必伴随新数据，纯 wait 会永久阻塞。
                // 用短睡眠轮询替代 yield 忙等：既让出 CPU，又能及时重试。
                if (ticket_before(flush_done.load(std::memory_order_acquire),
                                  flush_request.load(std::memory_order_acquire)))
                {
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                    continue;
                }

                // C++20 atomic wait/notify
#ifdef INK_LOG_ASYNC_TEST_HOOKS
                ink_log_test_hook::invoke(ink_log_test_hook::before_idle_wake_load);
#endif
                // 先取得唤醒计数快照，再做睡眠前的最终检查。通知若发生在快照之前，
                // 其 release 增量与这里的 acquire 加载同步，最终检查能看到新数据或票据；
                // 若发生在快照之后，wait 会因计数不同于快照而立即返回或收到 notify。
                const auto expected = wake_counter.load(std::memory_order_acquire);
                if (running.load(std::memory_order_acquire) &&
                    !ticket_before(flush_done.load(std::memory_order_acquire),
                                   flush_request.load(std::memory_order_acquire)) &&
                    !ticket_before(sink_sync_done.load(std::memory_order_acquire),
                                   sink_sync_request.load(std::memory_order_acquire)) &&
                    !has_pending_data())
                {
                    wake_counter.wait(expected, std::memory_order_acquire);
                }
            }
        }
    }

    void service_pending_sink_sync() noexcept
    {
        const auto requested = sink_sync_request.load(std::memory_order_acquire);
        if (!ticket_before(sink_sync_done.load(std::memory_order_acquire), requested)) { return; }
        auto snapshot = error_handler.load(std::memory_order_acquire);
        sync_all_sinks(sink_tuple, deref_handler(snapshot));
        sink_sync_done.store(requested, std::memory_order_release);
        sink_sync_done.notify_all();
    }

    [[nodiscard]] bool should_collect_shared_time() const noexcept
    { return needs_shared_time_.load(std::memory_order_acquire); }

    std::chrono::system_clock::time_point collect_shared_time_point() noexcept
    {
#ifdef INK_LOG_ASYNC_TEST_HOOKS
        ink_log_test_hook::invoke(ink_log_test_hook::on_shared_time_collect);
#endif
        return std::chrono::system_clock::now();
    }

    // 手动驱动：消费当前所有可见消息并返回是否消费到数据。
    // 供 poll() 使用，与后台线程共用同一份消费逻辑。
    bool poll_once()
    {
        FormattedMsg msg;
        [[maybe_unused]] RecordMetadataView record_metadata {};
        [[maybe_unused]] LogRecordView record_view {};

        bool any_data = false;
        bool need_flush = false;
        std::size_t consumed = 0;
        const auto flush_threshold = flush_on.load(std::memory_order_relaxed);
        const auto flush_period = flush_every.load(std::memory_order_relaxed);

        // 仅当 Pattern 需要 time 字段（或未知自定义 Field 保守需要）时，
        // 每轮取一次共享时间戳；MinimalPattern 等无时间需求路径完全跳过 now()。
        std::chrono::system_clock::time_point batch_time {};
        const std::chrono::system_clock::time_point* shared_time = nullptr;
        if (should_collect_shared_time())
        {
            batch_time = collect_shared_time_point();
            shared_time = &batch_time;
        }

        // 每轮只取一次错误处理器快照：避免每条消息构造 std::function 副本。
        const auto handler_snapshot = error_handler.load(std::memory_order_acquire);
        const auto& handler = deref_handler(handler_snapshot);
        const auto& contexts = get_snapshot();

        for (auto* ctx : contexts)
        {
            if (!ctx->active.load(std::memory_order_acquire)) { continue; }
            auto span = ctx->ring_buf.read_span();
            if (span.empty())
            {
                report_dropped(ctx);
                continue;
            }
            any_data = true;

            // 所有成功队列都拥有真实双镜像；span 可跨越 buffer_end（第二段
            // 虚拟映射）。每帧结束后由 ring 归一化回第一段视图，保证非平凡
            // 闭包在同一虚拟地址构造/析构，且只析构一次。
            constexpr std::size_t dispatch_fn_size = sizeof(DispatchFunction<SinksType>);
            std::size_t remaining = span.size();
            std::byte* pos = span.data();
            while (remaining > 0)
            {
                if (remaining < dispatch_fn_size)
                {
                    // 防御性检查：损坏帧/空尾部不计入日志；正常镜像协议不存在填充。
                    remaining = 0;
                    break;
                }
                DispatchFunction<SinksType> fptr;
                std::memcpy(&fptr, pos, dispatch_fn_size);
                if (fptr == nullptr)
                {
                    // 防御性检查：正常协议不再发布空分发指针/跳尾标记。
                    remaining = 0;
                    break;
                }
                try
                {
                    std::byte* next = nullptr;
                    if constexpr (kUsesRecordMetadata)
                    {
                        record_metadata = RecordMetadataView {};
                        next = fptr(msg, pos, *this, shared_time, &record_metadata, &record_view);
                    }
                    else
                    {
                        next = fptr(msg, pos, *this, shared_time, nullptr, &record_view);
                    }
                    RenderedLine rendered_line {};
                    if constexpr (kNeedsRenderedLine)
                    {
                        if constexpr (kUniversalRuntimeBridge)
                        {
                            if (runtime_flags_storage_.needs_rendered_line)
                            {
                                rendered_line = make_rendered_line(msg);
                            }
                        }
                        else
                        {
                            rendered_line = make_rendered_line(msg);
                        }
                    }
                    dispatch_all_sinks_async(sink_tuple,
                                             msg,
                                             rendered_line,
                                             record_view,
                                             record_metadata,
                                             handler,
                                             [this](std::string_view text) { report_error(text); });
                    ++consumed;
                    if (flush_threshold.has_value() && msg.level >= *flush_threshold)
                    {
                        need_flush = true;
                    }
                    const auto advance = static_cast<std::size_t>(next - pos);
                    if (advance == 0 || advance > remaining)
                    {
                        remaining = 0;
                        break;
                    }
                    remaining -= advance;
                    pos = ctx->ring_buf.normalize_position(next);
                }
                catch (const std::exception& e)
                {
                    report_error(e.what());
                    // 跳过此帧：读取 frame_size 继续消费
                    const auto frame_size = load_scalar<std::uint32_t>(pos + dispatch_fn_size);
                    if (frame_size == 0 || frame_size > remaining)
                    {
                        remaining = 0;
                        break;
                    }
                    remaining -= frame_size;
                    pos = ctx->ring_buf.normalize_position(pos + frame_size);
                    continue;
                }
                catch (...)
                {
                    report_error("AsyncLoggerCore: unknown exception during dispatch");
                    const auto frame_size = load_scalar<std::uint32_t>(pos + dispatch_fn_size);
                    if (frame_size == 0 || frame_size > remaining)
                    {
                        remaining = 0;
                        break;
                    }
                    remaining -= frame_size;
                    pos = ctx->ring_buf.normalize_position(pos + frame_size);
                    continue;
                }
            }

            ctx->ring_buf.consume(span.size() - remaining);
            report_dropped(ctx);
        }

        // 每轮循环结束强制提交所有已读数据
        // 确保生产者能及时看到空间释放，避免缓冲区假满
        for (auto* ctx : contexts) { ctx->ring_buf.commit_read(); }

        // 本轮处理开始前观察票据，刷新期间新到的票据留待后续轮次。
        const auto pending_flush = flush_request.load(std::memory_order_acquire);
        const auto completed_flush = flush_done.load(std::memory_order_acquire);

        // 本轮出现过达到阈值的消息，或累计条数到达周期：
        // 批量 flush 一次，避免每条都刷盘。
        if (flush_period != 0 && consumed != 0)
        {
            written_since_flush += consumed;
            if (written_since_flush >= flush_period)
            {
                written_since_flush = 0;
                need_flush = true;
            }
        }
        if (need_flush) { flush_all_sinks(sink_tuple, handler); }

        // 已排空到本轮观察到的票据对应的全局写位置边界即可结算，
        // 不要求队列完全空闲；持续并发写入不会使 flush 饥饿。
        if (ticket_before(completed_flush, pending_flush) && all_flush_targets_reached())
        {
            if (!need_flush) { flush_all_sinks(sink_tuple, handler); }
            flush_done.store(pending_flush, std::memory_order_release);
            flush_done.notify_all();
        }

        return any_data;
    }

    // 票据使用单调 64 位序号；半区间有符号差保证 64 位回绕仍可正确比较先后。
    static constexpr bool ticket_before(std::uint64_t lhs, std::uint64_t rhs) noexcept
    { return static_cast<std::int64_t>(lhs - rhs) < 0; }

    static constexpr bool ticket_reached(std::uint64_t done, std::uint64_t ticket) noexcept
    { return !ticket_before(done, ticket); }

    void capture_flush_targets()
    {
        std::scoped_lock lk(contexts_mutex);
        for (auto& owned_ctx : contexts)
        {
            if (!owned_ctx->active.load(std::memory_order_acquire)) { continue; }
            const auto target = owned_ctx->ring_buf.write_position_snapshot();
            auto& slot = owned_ctx->flush_target;
            auto previous = slot.load(std::memory_order_relaxed);
            while (target > previous && !slot.compare_exchange_weak(previous,
                                                                    target,
                                                                    std::memory_order_release,
                                                                    std::memory_order_relaxed))
            {}
        }
    }

    bool all_flush_targets_reached()
    {
        const auto& contexts = get_snapshot();
        for (auto* ctx : contexts)
        {
            if (!ctx->active.load(std::memory_order_acquire)) { continue; }
            if (ctx->ring_buf.read_position_snapshot() <
                ctx->flush_target.load(std::memory_order_acquire))
            {
                return false;
            }
        }
        return true;
    }

    void settle_flush_done_to(std::uint64_t desired) noexcept
    {
        auto seen = flush_done.load(std::memory_order_acquire);
        while (ticket_before(seen, desired))
        {
            if (flush_done.compare_exchange_weak(seen,
                                                 desired,
                                                 std::memory_order_release,
                                                 std::memory_order_acquire))
            {
                break;
            }
        }
        flush_done.notify_all();
    }

    void report_dropped(ThreadContext* ctx)
    {
        const std::size_t dropped = ctx->read_dropped();
        if (dropped > 0)
        {
            report_error(std::format("{} messages dropped due to buffer overflow", dropped));
        }
    }

    bool has_pending_data()
    {
        const auto& contexts = get_snapshot();
        for (auto* ctx : contexts)
        {
            if (ctx->active.load(std::memory_order_acquire) && !ctx->ring_buf.read_span().empty())
            {
                return true;
            }
        }
        return false;
    }

    struct FlushTarget
    {
        ThreadContext* ctx;
        std::size_t position;
    };

    std::vector<FlushTarget> capture_context_targets()
    {
        std::vector<FlushTarget> targets;
        std::scoped_lock lk(contexts_mutex);
        targets.reserve(contexts.size());
        for (auto& owned_ctx : contexts)
        {
            if (!owned_ctx->active.load(std::memory_order_acquire)) { continue; }
            targets.push_back({owned_ctx.get(), owned_ctx->ring_buf.write_position_snapshot()});
        }
        return targets;
    }

    void flush_all()
    {
        std::scoped_lock lk(consumer_mutex);
        flush_all_locked();
    }

    void flush_all_locked()
    {
        auto targets = capture_context_targets();
        FormattedMsg msg;
        [[maybe_unused]] RecordMetadataView record_metadata {};
        [[maybe_unused]] LogRecordView record_view {};
        std::chrono::system_clock::time_point batch_time {};
        const std::chrono::system_clock::time_point* shared_time = nullptr;
        if (should_collect_shared_time())
        {
            batch_time = collect_shared_time_point();
            shared_time = &batch_time;
        }
        const auto handler_snapshot = error_handler.load(std::memory_order_acquire);
        const auto& handler = deref_handler(handler_snapshot);
        constexpr std::size_t dispatch_fn_size = sizeof(DispatchFunction<SinksType>);

        while (true)
        {
            bool all_reached = true;
            for (auto& target : targets)
            {
                auto* ctx = target.ctx;
                if (ctx->ring_buf.read_position_snapshot() >= target.position) { continue; }
                all_reached = false;

                auto span = ctx->ring_buf.read_span();
                if (!span.empty())
                {
                    std::size_t remaining = span.size();
                    std::byte* pos = span.data();
                    while (remaining > 0)
                    {
                        if (remaining < dispatch_fn_size)
                        {
                            remaining = 0;
                            break;
                        }
                        DispatchFunction<SinksType> fptr;
                        std::memcpy(&fptr, pos, dispatch_fn_size);
                        if (fptr == nullptr)
                        {
                            remaining = 0;
                            break;
                        }
                        try
                        {
                            std::byte* next = nullptr;
                            if constexpr (kUsesRecordMetadata)
                            {
                                record_metadata = RecordMetadataView {};
                                next = fptr(msg,
                                            pos,
                                            *this,
                                            shared_time,
                                            &record_metadata,
                                            &record_view);
                            }
                            else
                            {
                                next = fptr(msg, pos, *this, shared_time, nullptr, &record_view);
                            }
                            RenderedLine rendered_line {};
                            if constexpr (kNeedsRenderedLine)
                            {
                                if constexpr (kUniversalRuntimeBridge)
                                {
                                    if (runtime_flags_storage_.needs_rendered_line)
                                    {
                                        rendered_line = make_rendered_line(msg);
                                    }
                                }
                                else
                                {
                                    rendered_line = make_rendered_line(msg);
                                }
                            }
                            dispatch_all_sinks_async(sink_tuple,
                                                     msg,
                                                     rendered_line,
                                                     record_view,
                                                     record_metadata,
                                                     handler,
                                                     [this](std::string_view text)
                                                     { report_error(text); });
                            const auto advance = static_cast<std::size_t>(next - pos);
                            if (advance == 0 || advance > remaining)
                            {
                                remaining = 0;
                                break;
                            }
                            remaining -= advance;
                            pos = ctx->ring_buf.normalize_position(next);
                        }
                        catch (const std::exception& e)
                        {
                            report_error(e.what());
                            const auto frame_size =
                                load_scalar<std::uint32_t>(pos + dispatch_fn_size);
                            if (frame_size == 0 || frame_size > remaining)
                            {
                                remaining = 0;
                                break;
                            }
                            remaining -= frame_size;
                            pos = ctx->ring_buf.normalize_position(pos + frame_size);
                            continue;
                        }
                        catch (...)
                        {
                            report_error("AsyncLoggerCore: unknown exception during flush");
                            const auto frame_size =
                                load_scalar<std::uint32_t>(pos + dispatch_fn_size);
                            if (frame_size == 0 || frame_size > remaining)
                            {
                                remaining = 0;
                                break;
                            }
                            remaining -= frame_size;
                            pos = ctx->ring_buf.normalize_position(pos + frame_size);
                            continue;
                        }
                    }
                    ctx->ring_buf.consume(span.size() - remaining);
                }
                ctx->ring_buf.commit_read();
            }
            if (all_reached) { break; }
        }

        for (auto& target : targets) { report_dropped(target.ctx); }
        flush_all_sinks(sink_tuple, handler);
    }

    static std::uint64_t next_core_id() noexcept
    {
        static std::atomic<std::uint64_t> next {1};
        return next.fetch_add(1, std::memory_order_relaxed);
    }

    SinksTuple sink_tuple;
    std::uint64_t core_id_;
    // 原子替换，读写双方都不会看到半构造的 std::function
    AtomicSharedPtr<const ErrorHandler> error_handler;
    std::thread backend_thread;
    std::atomic<bool> running {false};
    std::atomic<bool> manual_pump_ {false};
    std::atomic<bool> needs_shared_time_ {true};

    LifecycleState lifecycle_state_ = LifecycleState::Created;
    std::mutex lifecycle_mutex;
    std::condition_variable lifecycle_cv;
    std::mutex consumer_mutex;

    std::vector<std::unique_ptr<ThreadContext>> contexts;
    std::mutex contexts_mutex;
    std::atomic<std::size_t> contexts_version {0};

    std::size_t local_ver = 0;
    std::vector<ThreadContext*> local_cache;

    // 仅 Universal Public Bridge 实例化保存；旧模板 API 为空类型无额外开销。
    [[no_unique_address]] RuntimeFlagsStorage runtime_flags_storage_ {};

    // 唤醒计数器：单调递增，生产者 release 递增 + notify_one，消费者 acquire 等待
    // 替代 condition_variable + mutex，更轻量（来自 Quill/Chronicle）
    alignas(64) std::atomic<std::uint32_t> wake_counter {0};

    // 阻塞 flush 的请求/完成计数（见 flush_async）；64 位 + 半区间比较处理回绕
    std::atomic<std::uint64_t> flush_request {0};
    std::atomic<std::uint64_t> flush_done {0};

    // Step 07A sync 请求/完成计数（由后端消费线程执行 Sink::sync）
    std::atomic<std::uint64_t> sink_sync_request {0};
    std::atomic<std::uint64_t> sink_sync_done {0};

    // 自动刷新阈值：消费端按消息级别决定是否立即 flush Sink
    std::atomic<std::optional<LogLevel>> flush_on {std::nullopt};
    std::atomic<std::size_t> flush_every {0};
    // 仅后端线程访问
    std::size_t written_since_flush = 0;
};
