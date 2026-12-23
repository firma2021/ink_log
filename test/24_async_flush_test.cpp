#include "../log.hpp"
#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{

struct CountingState
{
    mutable std::mutex mutex;
    std::condition_variable cv;

    std::size_t writes = 0;
    std::size_t flushes = 0;
    std::vector<std::size_t> writes_at_flush;
    std::string content;

    std::size_t hook_write_threshold = 0;
    std::size_t hook_idle_hits = 0;
    std::size_t idle_rounds = 0;

    bool pause_first_flush = false;
    bool first_flush_paused = false;
    bool release_first_flush = false;
    bool first_flush_pause_consumed = false;
};

class CountingSink
{
public:
    CountingSink() : state_(nullptr) {}
    explicit CountingSink(CountingState* state) : state_(state) {}

    void write(const FormattedMsg& msg, ErrorHandler)
    {
        if (state_ == nullptr) { return; }
        {
            std::scoped_lock lk(state_->mutex);
            ++state_->writes;
            state_->content.append(msg.view());
        }
        state_->cv.notify_all();
    }

    void flush(ErrorHandler)
    {
        if (state_ == nullptr) { return; }
        {
            std::unique_lock lk(state_->mutex);
            ++state_->flushes;
            state_->writes_at_flush.push_back(state_->writes);
            if (state_->pause_first_flush && !state_->first_flush_pause_consumed)
            {
                state_->first_flush_pause_consumed = true;
                state_->first_flush_paused = true;
                state_->cv.notify_all();
                state_->cv.wait(lk, [this] { return state_->release_first_flush; });
            }
        }
        state_->cv.notify_all();
    }

private:
    CountingState* state_;
};

std::atomic<CountingState*> g_hook_state {nullptr};

struct PauseGate
{
    std::mutex mutex;
    std::condition_variable cv;
    bool paused = false;
    bool release_pause = false;
    bool notified = false;
    bool done = false;
};

std::atomic<PauseGate*> g_pause_gate {nullptr};

struct NotifyCounter
{
    std::mutex mutex;
    std::condition_variable cv;
    std::size_t count = 0;
};

std::atomic<NotifyCounter*> g_notify_counter {nullptr};

void count_notify_hook()
{
    auto* counter = g_notify_counter.load(std::memory_order_acquire);
    if (counter == nullptr) { return; }
    {
        std::scoped_lock lk(counter->mutex);
        ++counter->count;
    }
    counter->cv.notify_all();
}

void idle_hook()
{
    auto* state = g_hook_state.load(std::memory_order_acquire);
    if (state == nullptr) { return; }
    {
        std::scoped_lock lk(state->mutex);
        ++state->idle_rounds;
        if (state->hook_write_threshold != 0 && state->writes >= state->hook_write_threshold)
        {
            ++state->hook_idle_hits;
        }
    }
    state->cv.notify_all();
}

void pause_hook()
{
    auto* gate = g_pause_gate.load(std::memory_order_acquire);
    if (gate == nullptr) { return; }
    std::unique_lock lk(gate->mutex);
    gate->paused = true;
    gate->cv.notify_all();
    gate->cv.wait(lk, [gate] { return gate->release_pause; });
}

void notified_hook()
{
    auto* gate = g_pause_gate.load(std::memory_order_acquire);
    if (gate == nullptr) { return; }
    {
        std::scoped_lock lk(gate->mutex);
        gate->notified = true;
    }
    gate->cv.notify_all();
}

struct HookGuard
{
    ~HookGuard()
    {
        ink_log_test_hook::after_idle_poll.store(nullptr, std::memory_order_release);
        ink_log_test_hook::before_idle_wake_load.store(nullptr, std::memory_order_release);
        ink_log_test_hook::after_wake_notify.store(nullptr, std::memory_order_release);
        g_hook_state.store(nullptr, std::memory_order_release);
        g_pause_gate.store(nullptr, std::memory_order_release);
        g_notify_counter.store(nullptr, std::memory_order_release);
    }
};

using TestCore = AsyncLoggerCore<SinkList<CountingSink>>;

bool flush_with_timeout(TestCore& core, std::chrono::milliseconds timeout)
{
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;

    std::thread flusher(
        [&]
        {
            core.flush_async();
            {
                std::scoped_lock lk(mutex);
                done = true;
            }
            cv.notify_all();
        });

    bool completed = false;
    {
        std::unique_lock lk(mutex);
        completed = cv.wait_for(lk, timeout, [&] { return done; });
    }
    if (!completed)
    {
        core.notify();
        std::unique_lock lk(mutex);
        cv.wait_for(lk, std::chrono::seconds(2), [&] { return done; });
    }
    flusher.join();
    return completed;
}

std::size_t count_token(std::string_view content, std::string_view token)
{
    std::size_t count = 0;
    std::size_t pos = 0;
    while ((pos = content.find(token, pos)) != std::string_view::npos)
    {
        ++count;
        pos += token.size();
    }
    return count;
}

} // namespace

TEST_CASE("Completed flush ticket stays idle without extra sink flushes",
          "[async][flush][regression]")
{
    CountingState state;
    bool first_flush_seen = false;
    bool second_write_seen = false;
    bool idle_after_second_seen = false;
    bool second_flush_seen = false;

    std::size_t idle_writes = 0;
    std::size_t idle_flushes = 0;
    std::size_t final_writes = 0;
    std::size_t final_flushes = 0;
    std::vector<std::size_t> idle_writes_at_flush;
    std::vector<std::size_t> final_writes_at_flush;
    std::string final_content;

    {
        HookGuard guard;
        g_hook_state.store(&state, std::memory_order_release);
        ink_log_test_hook::after_idle_poll.store(&idle_hook, std::memory_order_release);

        auto logger =
            async_logger<"flush_idle_count">() | MinimalPattern {} | CountingSink {&state};

        LOG_INFO(logger, "first");
        logger.flush();
        {
            std::unique_lock lk(state.mutex);
            first_flush_seen =
                state.cv.wait_for(lk, std::chrono::seconds(2),
                                  [&] { return state.writes >= 1 && state.flushes >= 1; });
            state.hook_write_threshold = 2;
            state.hook_idle_hits = 0;
        }

        LOG_INFO(logger, "second");
        {
            std::unique_lock lk(state.mutex);
            second_write_seen =
                state.cv.wait_for(lk, std::chrono::seconds(2), [&] { return state.writes >= 2; });
            idle_after_second_seen =
                state.cv.wait_for(lk, std::chrono::seconds(2),
                                  [&] { return state.hook_idle_hits > 0; });
            idle_writes = state.writes;
            idle_flushes = state.flushes;
            idle_writes_at_flush = state.writes_at_flush;
        }

        logger.flush();
        {
            std::unique_lock lk(state.mutex);
            second_flush_seen =
                state.cv.wait_for(lk, std::chrono::seconds(2),
                                  [&]
                                  {
                                      return state.flushes >= 2 && !state.writes_at_flush.empty() &&
                                             state.writes_at_flush.back() == 2;
                                  });
            final_writes = state.writes;
            final_flushes = state.flushes;
            final_writes_at_flush = state.writes_at_flush;
            final_content = state.content;
        }
    }

    REQUIRE(first_flush_seen);
    REQUIRE(second_write_seen);
    REQUIRE(idle_after_second_seen);
    REQUIRE(idle_writes == 2);
    REQUIRE(idle_flushes == 1);
    REQUIRE(idle_writes_at_flush == std::vector<std::size_t> {1});

    REQUIRE(second_flush_seen);
    REQUIRE(final_writes == 2);
    REQUIRE(final_flushes == 2);
    REQUIRE(final_writes_at_flush == std::vector<std::size_t> {1, 2});
    REQUIRE(count_token(final_content, "first") == 1);
    REQUIRE(count_token(final_content, "second") == 1);
}

TEST_CASE("Flush ticket issued in the sleep window still completes",
          "[async][flush][wakeup][regression]")
{
    CountingState state;
    bool paused = false;
    bool notified = false;
    bool completed_normally = false;
    bool completed_after_rescue = false;
    bool rescue_used = false;
    std::size_t observed_flushes = 0;

    {
        HookGuard guard;
        PauseGate gate;
        g_pause_gate.store(&gate, std::memory_order_release);
        ink_log_test_hook::before_idle_wake_load.store(&pause_hook, std::memory_order_release);
        ink_log_test_hook::after_wake_notify.store(&notified_hook, std::memory_order_release);

        TestCore core {CountingSink {&state}};
        core.start();

        {
            std::unique_lock lk(gate.mutex);
            paused = gate.cv.wait_for(lk, std::chrono::seconds(2), [&] { return gate.paused; });
            if (!paused)
            {
                gate.release_pause = true;
                gate.cv.notify_all();
            }
        }

        if (paused)
        {
            std::thread flusher(
                [&]
                {
                    core.flush_async();
                    {
                        std::scoped_lock lk(gate.mutex);
                        gate.done = true;
                    }
                    gate.cv.notify_all();
                });

            {
                std::unique_lock lk(gate.mutex);
                notified =
                    gate.cv.wait_for(lk, std::chrono::seconds(2), [&] { return gate.notified; });
                gate.release_pause = true;
                gate.cv.notify_all();
                completed_normally =
                    gate.cv.wait_for(lk, std::chrono::seconds(2), [&] { return gate.done; });
            }

            if (!completed_normally)
            {
                rescue_used = true;
                core.notify();
                std::unique_lock lk(gate.mutex);
                completed_after_rescue =
                    gate.cv.wait_for(lk, std::chrono::seconds(2), [&] { return gate.done; });
            }

            flusher.join();
            {
                std::scoped_lock lk(state.mutex);
                observed_flushes = state.flushes;
            }
        }
    }

    REQUIRE(paused);
    REQUIRE(notified);
    REQUIRE(completed_normally);
    if (rescue_used) { REQUIRE(completed_after_rescue); }
    REQUIRE(observed_flushes >= 1);
}

TEST_CASE("Consecutive explicit flushes on an empty queue each finish and refresh",
          "[async][flush]")
{
    CountingState state;
    bool first_ok = false;
    bool second_ok = false;
    std::size_t observed_flushes = 0;
    std::vector<std::size_t> observed_writes_at_flush;

    {
        TestCore core {CountingSink {&state}};
        core.start();
        first_ok = flush_with_timeout(core, std::chrono::seconds(2));
        second_ok = flush_with_timeout(core, std::chrono::seconds(2));
        {
            std::scoped_lock lk(state.mutex);
            observed_flushes = state.flushes;
            observed_writes_at_flush = state.writes_at_flush;
        }
    }

    REQUIRE(first_ok);
    REQUIRE(second_ok);
    REQUIRE(observed_flushes == 2);
    REQUIRE(observed_writes_at_flush == std::vector<std::size_t> {0, 0});
}

TEST_CASE("Concurrent flushes all return and deliver each message once",
          "[async][flush][concurrent]")
{
    constexpr int kWorkers = 4;
    constexpr int kPerWorker = 100;

    CountingState state;
    bool completed_normally = false;
    bool rescue_used = false;
    bool completed_after_rescue = false;
    std::size_t observed_writes = 0;
    std::vector<std::size_t> observed_writes_at_flush;
    std::string observed_content;

    {
        auto backend =
            ink_log::make_backend<SinkList<CountingSink>>(CountingSink {&state});
        {
            using Logger = AsyncLogger<MinimalPattern, SinkList<CountingSink>, "concurrent_flush">;
            Logger logger {backend.core()};

            std::mutex start_mutex;
            std::condition_variable start_cv;
            int ready = 0;
            bool start = false;

            std::mutex done_mutex;
            std::condition_variable done_cv;
            int finished = 0;

            std::vector<std::thread> threads;
            threads.reserve(kWorkers);
            for (int w = 0; w < kWorkers; ++w)
            {
                threads.emplace_back(
                    [&, w]
                    {
                        for (int i = 0; i < kPerWorker; ++i)
                        {
                            LOG_INFO(logger, "T{}_{};", w, i);
                        }
                        {
                            std::unique_lock lk(start_mutex);
                            ++ready;
                            if (ready == kWorkers) { start = true; }
                            start_cv.notify_all();
                            start_cv.wait(lk, [&] { return start; });
                        }
                        backend.flush();
                        {
                            std::scoped_lock lk(done_mutex);
                            ++finished;
                        }
                        done_cv.notify_all();
                    });
            }

            {
                std::unique_lock lk(done_mutex);
                completed_normally = done_cv.wait_for(lk, std::chrono::seconds(3),
                                                      [&] { return finished == kWorkers; });
            }
            if (!completed_normally)
            {
                rescue_used = true;
                for (int attempt = 0; !completed_after_rescue && attempt < 20; ++attempt)
                {
                    backend.core()->notify();
                    std::unique_lock lk(done_mutex);
                    completed_after_rescue =
                        done_cv.wait_for(lk, std::chrono::milliseconds(100),
                                         [&] { return finished == kWorkers; });
                }
            }
            for (auto& t : threads) { t.join(); }

            {
                std::scoped_lock lk(state.mutex);
                observed_writes = state.writes;
                observed_writes_at_flush = state.writes_at_flush;
                observed_content = state.content;
            }
        }
    }

    REQUIRE(completed_normally);
    REQUIRE_FALSE(rescue_used);
    if (rescue_used) { REQUIRE(completed_after_rescue); }
    REQUIRE(observed_writes == static_cast<std::size_t>(kWorkers * kPerWorker));
    REQUIRE_FALSE(observed_writes_at_flush.empty());

    for (int w = 0; w < kWorkers; ++w)
    {
        for (int i = 0; i < kPerWorker; ++i)
        {
            const std::string token = std::format("T{}_{};", w, i);
            REQUIRE(count_token(observed_content, token) == 1);
        }
    }
}

TEST_CASE("Paused first sink flush does not confirm the second flush ticket",
          "[async][flush][ordering][regression]")
{
    CountingState state;
    state.pause_first_flush = true;

    bool paused = false;
    bool second_notified = false;
    bool second_completed_early = false;
    bool completed_normally = false;
    bool rescue_used = false;
    bool completed_after_rescue = false;
    std::size_t observed_writes = 0;
    std::size_t observed_flushes = 0;
    std::vector<std::size_t> observed_writes_at_flush;
    std::string observed_content;

    {
        HookGuard guard;
        NotifyCounter notify_counter;
        g_notify_counter.store(&notify_counter, std::memory_order_release);
        ink_log_test_hook::after_wake_notify.store(&count_notify_hook, std::memory_order_release);

        auto backend =
            ink_log::make_backend<SinkList<CountingSink>>(CountingSink {&state});
        using Logger = AsyncLogger<MinimalPattern, SinkList<CountingSink>, "flush_ticket_order">;
        Logger logger {backend.core()};

        std::mutex done_mutex;
        std::condition_variable done_cv;
        bool first_done = false;
        bool second_done = false;

        LOG_INFO(logger, "first");
        std::thread flusher_first(
            [&]
            {
                backend.flush();
                {
                    std::scoped_lock lk(done_mutex);
                    first_done = true;
                }
                done_cv.notify_all();
            });

        {
            std::unique_lock lk(notify_counter.mutex);
            notify_counter.cv.wait_for(lk, std::chrono::seconds(2),
                                       [&] { return notify_counter.count >= 2; });
        }
        {
            std::unique_lock lk(state.mutex);
            paused = state.cv.wait_for(lk, std::chrono::seconds(2),
                                       [&] { return state.first_flush_paused; });
            if (!paused) { state.release_first_flush = true; }
        }
        if (!paused) { state.cv.notify_all(); }

        if (paused)
        {
            LOG_INFO(logger, "second");
            std::size_t base_notify = 0;
            {
                std::unique_lock lk(notify_counter.mutex);
                base_notify = notify_counter.count;
            }

            std::thread flusher_second(
                [&]
                {
                    backend.flush();
                    {
                        std::scoped_lock lk(done_mutex);
                        second_done = true;
                    }
                    done_cv.notify_all();
                });

            {
                std::unique_lock lk(notify_counter.mutex);
                second_notified = notify_counter.cv.wait_for(
                    lk, std::chrono::seconds(2),
                    [&] { return notify_counter.count > base_notify; });
            }
            {
                std::scoped_lock lk(done_mutex);
                second_completed_early = second_done;
            }
            {
                std::scoped_lock lk(state.mutex);
                state.release_first_flush = true;
            }
            state.cv.notify_all();

            {
                std::unique_lock lk(done_mutex);
                completed_normally = done_cv.wait_for(
                    lk, std::chrono::seconds(3), [&] { return first_done && second_done; });
            }
            if (!completed_normally)
            {
                rescue_used = true;
                for (int attempt = 0; !completed_after_rescue && attempt < 20; ++attempt)
                {
                    backend.core()->notify();
                    std::unique_lock lk(done_mutex);
                    completed_after_rescue =
                        done_cv.wait_for(lk, std::chrono::milliseconds(100),
                                         [&] { return first_done && second_done; });
                }
            }
            flusher_second.join();
        }
        else
        {
            bool first_done_normally = false;
            {
                std::unique_lock lk(done_mutex);
                first_done_normally =
                    done_cv.wait_for(lk, std::chrono::seconds(2), [&] { return first_done; });
            }
            if (!first_done_normally)
            {
                for (int attempt = 0; attempt < 20; ++attempt)
                {
                    backend.core()->notify();
                    std::unique_lock lk(done_mutex);
                    if (done_cv.wait_for(lk, std::chrono::milliseconds(100),
                                         [&] { return first_done; }))
                    {
                        break;
                    }
                }
            }
        }
        flusher_first.join();

        {
            std::scoped_lock lk(state.mutex);
            observed_writes = state.writes;
            observed_flushes = state.flushes;
            observed_writes_at_flush = state.writes_at_flush;
            observed_content = state.content;
        }
    }

    REQUIRE(paused);
    REQUIRE(second_notified);
    REQUIRE_FALSE(second_completed_early);
    REQUIRE(completed_normally);
    REQUIRE_FALSE(rescue_used);
    if (rescue_used) { REQUIRE(completed_after_rescue); }
    REQUIRE(observed_writes == 2);
    REQUIRE(observed_flushes == 2);
    REQUIRE(observed_writes_at_flush == std::vector<std::size_t> {1, 2});
    REQUIRE(count_token(observed_content, "first") == 1);
    REQUIRE(count_token(observed_content, "second") == 1);
}

TEST_CASE("FlushOn triggers independently with counting sink", "[async][flush][flush_on]")
{
    CountingState state;
    bool polled_info = false;
    bool polled_warn = false;
    std::size_t flushes_after_info = 0;
    std::size_t writes_after_info = 0;
    std::size_t flushes_after_warn = 0;
    std::size_t writes_after_warn = 0;

    {
        auto logger = async_logger<"count_flush_on">() | ManualPump{} | MinimalPattern {} |
                      FlushOn {LogLevel::warn} | CountingSink {&state};

        LOG_INFO(logger, "info line");
        polled_info = logger.poll();
        {
            std::scoped_lock lk(state.mutex);
            flushes_after_info = state.flushes;
            writes_after_info = state.writes;
        }

        LOG_WARN(logger, "warn line");
        polled_warn = logger.poll();
        {
            std::scoped_lock lk(state.mutex);
            flushes_after_warn = state.flushes;
            writes_after_warn = state.writes;
        }
    }

    REQUIRE(polled_info);
    REQUIRE(polled_warn);
    REQUIRE(writes_after_info == 1);
    REQUIRE(flushes_after_info == 0);
    REQUIRE(writes_after_warn == 2);
    REQUIRE(flushes_after_warn == 1);
}

TEST_CASE("FlushEvery triggers on controlled batches with counting sink",
          "[async][flush][flush_every]")
{
    CountingState state;
    std::vector<bool> polls;
    std::vector<std::size_t> flushes;
    std::size_t final_writes = 0;
    std::string content;

    {
        auto logger = async_logger<"count_flush_every">() | ManualPump{} | MinimalPattern {} |
                      FlushEvery {2} | CountingSink {&state};

        for (int i = 0; i < 4; ++i)
        {
            LOG_INFO(logger, "E{};", i);
            polls.push_back(logger.poll());
            std::scoped_lock lk(state.mutex);
            flushes.push_back(state.flushes);
        }
        {
            std::scoped_lock lk(state.mutex);
            final_writes = state.writes;
            content = state.content;
        }
    }

    REQUIRE(polls == std::vector<bool> {true, true, true, true});
    REQUIRE(flushes == std::vector<std::size_t> {0, 1, 1, 2});
    REQUIRE(final_writes == 4);
    for (int i = 0; i < 4; ++i)
    {
        REQUIRE(count_token(content, std::format("E{};", i)) == 1);
    }
}

TEST_CASE("ManualPump explicit flush drains and refreshes with counting sink",
          "[async][flush][manual]")
{
    CountingState state;
    bool poll_after_flush = true;
    std::size_t observed_writes = 0;
    std::size_t observed_flushes = 0;
    std::vector<std::size_t> observed_writes_at_flush;
    std::string observed_content;

    {
        auto logger = async_logger<"count_manual">() | ManualPump{} | MinimalPattern {} |
                      CountingSink {&state};
        for (int i = 0; i < 5; ++i) { LOG_INFO(logger, "M{};", i); }

        logger.flush();
        poll_after_flush = logger.poll();

        {
            std::scoped_lock lk(state.mutex);
            observed_writes = state.writes;
            observed_flushes = state.flushes;
            observed_writes_at_flush = state.writes_at_flush;
            observed_content = state.content;
        }
    }

    REQUIRE_FALSE(poll_after_flush);
    REQUIRE(observed_writes == 5);
    REQUIRE(observed_flushes == 1);
    REQUIRE(observed_writes_at_flush == std::vector<std::size_t> {5});
    for (int i = 0; i < 5; ++i)
    {
        REQUIRE(count_token(observed_content, std::format("M{};", i)) == 1);
    }
}

TEST_CASE("SharedBackend flush drains and refreshes with counting sink",
          "[async][flush][shared_backend]")
{
    CountingState state;
    bool completed = false;
    std::size_t observed_writes = 0;
    std::size_t observed_flushes = 0;
    std::string observed_content;

    {
        auto backend =
            ink_log::make_backend<SinkList<CountingSink>>(CountingSink {&state});
        using Logger = AsyncLogger<MinimalPattern, SinkList<CountingSink>, "shared_count">;
        Logger logger {backend.core()};
        for (int i = 0; i < 6; ++i) { LOG_INFO(logger, "S{};", i); }

        std::mutex done_mutex;
        std::condition_variable done_cv;
        bool done = false;
        std::thread flusher(
            [&]
            {
                backend.flush();
                {
                    std::scoped_lock lk(done_mutex);
                    done = true;
                }
                done_cv.notify_all();
            });
        {
            std::unique_lock lk(done_mutex);
            completed = done_cv.wait_for(lk, std::chrono::seconds(3), [&] { return done; });
        }
        if (!completed)
        {
            backend.core()->notify();
            std::unique_lock lk(done_mutex);
            done_cv.wait_for(lk, std::chrono::seconds(2), [&] { return done; });
        }
        flusher.join();

        {
            std::scoped_lock lk(state.mutex);
            observed_writes = state.writes;
            observed_flushes = state.flushes;
            observed_content = state.content;
        }
    }

    REQUIRE(completed);
    REQUIRE(observed_writes == 6);
    REQUIRE(observed_flushes == 1);
    for (int i = 0; i < 6; ++i)
    {
        REQUIRE(count_token(observed_content, std::format("S{};", i)) == 1);
    }
}
