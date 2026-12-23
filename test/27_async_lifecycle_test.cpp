#include "../log.hpp"
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{

struct CountState
{
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::string content;
    std::size_t writes = 0;
    std::size_t flushes = 0;
};

class CountSink
{
public:
    CountSink() : state_(nullptr) {}
    explicit CountSink(CountState* state) : state_(state) {}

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
            std::scoped_lock lk(state_->mutex);
            ++state_->flushes;
        }
        state_->cv.notify_all();
    }

private:
    CountState* state_;
};

struct GateState
{
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::string content;
    std::size_t writes = 0;
    std::size_t flushes = 0;

    bool pause_first = false;
    bool pause_hold = false;
    bool first_consumed = false;
    bool first_paused = false;
    bool release_first = false;
    bool hold_consumed = false;
    bool hold_paused = false;
    bool release_hold = false;
};

class GateSink
{
public:
    GateSink() : state_(nullptr) {}
    explicit GateSink(GateState* state) : state_(state) {}

    void write(const FormattedMsg& msg, ErrorHandler)
    {
        if (state_ == nullptr) { return; }
        const std::string_view text = msg.view();
        std::unique_lock lk(state_->mutex);
        if (state_->pause_first && !state_->first_consumed)
        {
            state_->first_consumed = true;
            state_->first_paused = true;
            state_->cv.notify_all();
            state_->cv.wait(lk, [this] { return state_->release_first; });
        }
        if (state_->pause_hold && text.find("HOLD") != std::string_view::npos &&
            !state_->hold_consumed)
        {
            state_->hold_consumed = true;
            state_->hold_paused = true;
            state_->cv.notify_all();
            state_->cv.wait(lk, [this] { return state_->release_hold; });
        }
        ++state_->writes;
        state_->content.append(text);
        state_->cv.notify_all();
    }

    void flush(ErrorHandler)
    {
        if (state_ == nullptr) { return; }
        {
            std::scoped_lock lk(state_->mutex);
            ++state_->flushes;
        }
        state_->cv.notify_all();
    }

private:
    GateState* state_;
};

struct FlushSignal
{
    std::mutex mutex;
    std::condition_variable cv;
    std::size_t tickets = 0;
};

struct StopSignal
{
    std::mutex mutex;
    std::condition_variable cv;
    bool begun = false;
};

std::atomic<FlushSignal*> g_flush_signal {nullptr};
std::atomic<StopSignal*> g_stop_signal {nullptr};

void flush_ticket_hook()
{
    auto* signal = g_flush_signal.load(std::memory_order_acquire);
    if (signal == nullptr) { return; }
    {
        std::scoped_lock lk(signal->mutex);
        ++signal->tickets;
    }
    signal->cv.notify_all();
}

void stop_hook()
{
    auto* signal = g_stop_signal.load(std::memory_order_acquire);
    if (signal == nullptr) { return; }
    {
        std::scoped_lock lk(signal->mutex);
        signal->begun = true;
    }
    signal->cv.notify_all();
}

struct HookGuard
{
    ~HookGuard()
    {
        ink_log_test_hook::after_idle_poll.store(nullptr, std::memory_order_release);
        ink_log_test_hook::before_idle_wake_load.store(nullptr, std::memory_order_release);
        ink_log_test_hook::after_wake_notify.store(nullptr, std::memory_order_release);
        ink_log_test_hook::on_block_wait_enter.store(nullptr, std::memory_order_release);
        ink_log_test_hook::after_flush_ticket.store(nullptr, std::memory_order_release);
        ink_log_test_hook::on_stop_begin.store(nullptr, std::memory_order_release);
        g_flush_signal.store(nullptr, std::memory_order_release);
        g_stop_signal.store(nullptr, std::memory_order_release);
    }
};

using TestCore = AsyncLoggerCore<SinkList<CountSink>>;

template <typename Logger>
void log_numbered(Logger& logger, const char* prefix, int count)
{
    for (int i = 0; i < count; ++i) { LOG_INFO(logger, "{} {}", prefix, i); }
}

std::string expected_numbered(const char* prefix, int count)
{
    std::string expected;
    for (int i = 0; i < count; ++i)
    {
        expected += std::format("INFO: {} {}\n", prefix, i);
    }
    return expected;
}

} // namespace

TEST_CASE("Flush ticket comparison is safe across uint64 wraparound", "[async][flush][wrap]")
{
    constexpr auto max_ticket = std::numeric_limits<std::uint64_t>::max();
    REQUIRE(TestCore::test_ticket_reached(10, 10));
    REQUIRE_FALSE(TestCore::test_ticket_reached(9, 10));
    REQUIRE_FALSE(TestCore::test_ticket_reached(5, 6));
    REQUIRE(TestCore::test_ticket_reached(max_ticket, max_ticket - 1));
    REQUIRE_FALSE(TestCore::test_ticket_reached(max_ticket, 0));
    REQUIRE(TestCore::test_ticket_reached(0, max_ticket));
    REQUIRE(TestCore::test_ticket_reached(1, max_ticket));
    REQUIRE_FALSE(TestCore::test_ticket_reached(0, 1));
}

TEST_CASE("Seeded flush tickets wrap and still drain exactly once", "[async][flush][wrap]")
{
    CountState state;
    constexpr auto max_ticket = std::numeric_limits<std::uint64_t>::max();
    {
        auto core = std::make_shared<TestCore>(CountSink {&state});
        core->test_set_flush_ticket_counters(max_ticket - 1);
        core->start();

        using Logger = AsyncLogger<MinimalPattern, SinkList<CountSink>, "ticket_wrap", 4096>;
        Logger logger {core};

        LOG_INFO(logger, "one");
        core->flush_async();
        {
            std::scoped_lock lk(state.mutex);
            REQUIRE(state.content == "INFO: one\n");
            REQUIRE(state.flushes == 1);
        }

        LOG_INFO(logger, "two");
        core->flush_async();
        {
            std::scoped_lock lk(state.mutex);
            REQUIRE(state.content == "INFO: one\nINFO: two\n");
            REQUIRE(state.flushes == 2);
        }

        LOG_INFO(logger, "three");
        core->flush_async();
        {
            std::scoped_lock lk(state.mutex);
            REQUIRE(state.content == "INFO: one\nINFO: two\nINFO: three\n");
            REQUIRE(state.flushes == 3);
        }

        core->stop();
    }
}

TEST_CASE("Flush boundary excludes contexts registered after target capture",
          "[async][flush][boundary]")
{
    GateState gate;
    gate.pause_first = true;
    gate.pause_hold = true;

    bool first_paused = false;
    bool ticket_issued = false;
    bool hold_posted = false;
    bool hold_paused = false;
    bool flusher_completed = false;
    bool flusher_completed_after_release = false;
    std::string observed_content;
    std::size_t observed_writes = 0;
    std::size_t observed_flushes = 0;

    {
        HookGuard guard;
        FlushSignal flush_signal;
        g_flush_signal.store(&flush_signal, std::memory_order_release);
        ink_log_test_hook::after_flush_ticket.store(&flush_ticket_hook,
                                                    std::memory_order_release);

        using Core = AsyncLoggerCore<SinkList<GateSink>>;
        using Logger = AsyncLogger<MinimalPattern, SinkList<GateSink>, "boundary_hold", 4096>;
        auto core = std::make_shared<Core>(GateSink {&gate});
        core->start();
        Logger logger {core};

        std::mutex done_mutex;
        std::condition_variable done_cv;
        bool flusher_done = false;

        LOG_INFO(logger, "A");
        {
            std::unique_lock lk(gate.mutex);
            first_paused = gate.cv.wait_for(lk, std::chrono::seconds(5),
                                            [&] { return gate.first_paused; });
        }

        std::thread flusher(
            [&]
            {
                core->flush_async();
                {
                    std::scoped_lock lk(done_mutex);
                    flusher_done = true;
                }
                done_cv.notify_all();
            });

        {
            std::unique_lock lk(flush_signal.mutex);
            ticket_issued = flush_signal.cv.wait_for(
                lk, std::chrono::seconds(5), [&] { return flush_signal.tickets >= 1; });
        }

        std::mutex post_mutex;
        std::condition_variable post_cv;
        std::thread second_context(
            [&]
            {
                LOG_INFO(logger, "HOLD");
                {
                    std::scoped_lock lk(post_mutex);
                    hold_posted = true;
                }
                post_cv.notify_all();
            });
        {
            std::unique_lock lk(post_mutex);
            post_cv.wait_for(lk, std::chrono::seconds(5), [&] { return hold_posted; });
        }
        second_context.join();

        {
            std::scoped_lock lk(gate.mutex);
            gate.release_first = true;
        }
        gate.cv.notify_all();

        {
            std::unique_lock lk(done_mutex);
            flusher_completed = done_cv.wait_for(lk, std::chrono::seconds(5),
                                                 [&] { return flusher_done; });
        }
        {
            std::unique_lock lk(gate.mutex);
            hold_paused = gate.cv.wait_for(lk, std::chrono::seconds(5),
                                           [&] { return gate.hold_paused; });
            gate.release_hold = true;
        }
        gate.cv.notify_all();

        if (!flusher_completed)
        {
            std::unique_lock lk(done_mutex);
            flusher_completed_after_release =
                done_cv.wait_for(lk, std::chrono::seconds(5), [&] { return flusher_done; });
        }
        flusher.join();
        core->stop();

        {
            std::scoped_lock lk(gate.mutex);
            observed_content = gate.content;
            observed_writes = gate.writes;
            observed_flushes = gate.flushes;
        }
    }

    REQUIRE(first_paused);
    REQUIRE(ticket_issued);
    REQUIRE(flusher_completed);
    REQUIRE(hold_paused);
    REQUIRE(observed_writes == 2);
    REQUIRE(observed_content == "INFO: A\nINFO: HOLD\n");
    REQUIRE(observed_flushes >= 1);
    if (!flusher_completed) { REQUIRE(flusher_completed_after_release); }
}

TEST_CASE("Concurrent stop wakes flush waiters only after sink flush completed",
          "[async][lifecycle][flush][stop]")
{
    GateState gate;
    gate.pause_first = true;
    constexpr int kFlushers = 4;
    std::vector<bool> returned(kFlushers, false);
    std::vector<bool> observed_flush(kFlushers, false);
    bool first_paused = false;
    bool tickets_issued = false;
    bool stop_begun = false;
    bool stop_finished = false;
    bool all_returned = false;
    std::string observed_content;
    std::size_t observed_writes = 0;
    std::size_t observed_flushes = 0;

    {
        HookGuard guard;
        FlushSignal flush_signal;
        StopSignal stop_signal;
        g_flush_signal.store(&flush_signal, std::memory_order_release);
        g_stop_signal.store(&stop_signal, std::memory_order_release);
        ink_log_test_hook::after_flush_ticket.store(&flush_ticket_hook,
                                                    std::memory_order_release);
        ink_log_test_hook::on_stop_begin.store(&stop_hook, std::memory_order_release);

        using Core = AsyncLoggerCore<SinkList<GateSink>>;
        using Logger = AsyncLogger<MinimalPattern, SinkList<GateSink>, "stop_flush", 4096>;
        auto core = std::make_shared<Core>(GateSink {&gate});
        core->start();
        Logger logger {core};

        LOG_INFO(logger, "held");
        {
            std::unique_lock lk(gate.mutex);
            first_paused = gate.cv.wait_for(lk, std::chrono::seconds(5),
                                            [&] { return gate.first_paused; });
        }

        std::mutex result_mutex;
        std::condition_variable result_cv;
        std::vector<std::thread> flushers;
        flushers.reserve(kFlushers);
        for (int i = 0; i < kFlushers; ++i)
        {
            flushers.emplace_back(
                [&, i]
                {
                    core->flush_async();
                    {
                        std::scoped_lock lk(gate.mutex);
                        observed_flush[static_cast<std::size_t>(i)] = gate.flushes >= 1;
                    }
                    {
                        std::scoped_lock lk(result_mutex);
                        returned[static_cast<std::size_t>(i)] = true;
                    }
                    result_cv.notify_all();
                });
        }

        {
            std::unique_lock lk(flush_signal.mutex);
            tickets_issued = flush_signal.cv.wait_for(
                lk, std::chrono::seconds(5),
                [&] { return flush_signal.tickets == kFlushers; });
        }

        std::thread stopper(
            [&]
            {
                core->stop();
                {
                    std::scoped_lock lk(result_mutex);
                    stop_finished = true;
                }
                result_cv.notify_all();
            });

        {
            std::unique_lock lk(stop_signal.mutex);
            stop_begun = stop_signal.cv.wait_for(
                lk, std::chrono::seconds(5), [&] { return stop_signal.begun; });
        }
        {
            std::scoped_lock lk(gate.mutex);
            gate.release_first = true;
        }
        gate.cv.notify_all();

        {
            std::unique_lock lk(result_mutex);
            all_returned = result_cv.wait_for(
                lk, std::chrono::seconds(5),
                [&]
                {
                    if (!stop_finished) { return false; }
                    for (bool done : returned)
                    {
                        if (!done) { return false; }
                    }
                    return true;
                });
        }
        stopper.join();
        for (auto& worker : flushers) { worker.join(); }

        {
            std::scoped_lock lk(gate.mutex);
            observed_content = gate.content;
            observed_writes = gate.writes;
            observed_flushes = gate.flushes;
        }
    }

    REQUIRE(first_paused);
    REQUIRE(tickets_issued);
    REQUIRE(stop_begun);
    REQUIRE(stop_finished);
    REQUIRE(all_returned);
    for (int i = 0; i < kFlushers; ++i)
    {
        REQUIRE(returned[static_cast<std::size_t>(i)]);
        REQUIRE(observed_flush[static_cast<std::size_t>(i)]);
    }
    REQUIRE(observed_writes == 1);
    REQUIRE(observed_content == "INFO: held\n");
    REQUIRE(observed_flushes >= 1);
}

TEST_CASE("ManualPump concurrent poll and flush serialize consumption",
          "[async][manual][lifecycle][concurrency]")
{
    constexpr int count = 200;
    CountState state;
    const std::string expected = expected_numbered("manual", count);

    {
        using Core = AsyncLoggerCore<SinkList<CountSink>>;
        using Logger = AsyncLogger<MinimalPattern, SinkList<CountSink>, "manual_concurrent", 32768>;
        auto core = std::make_shared<Core>(CountSink {&state});
        core->start({.manual_pump = true});
        Logger logger {core};

        log_numbered(logger, "manual", count);

        std::atomic<bool> go {false};
        std::atomic<bool> stop_consumers {false};
        std::vector<std::thread> workers;
        workers.emplace_back(
            [&]
            {
                while (!go.load(std::memory_order_acquire)) { std::this_thread::yield(); }
                for (int i = 0; i < 16; ++i) { core->flush_async(); }
            });
        for (int i = 0; i < 3; ++i)
        {
            workers.emplace_back(
                [&]
                {
                    while (!go.load(std::memory_order_acquire)) { std::this_thread::yield(); }
                    while (!stop_consumers.load(std::memory_order_acquire))
                    {
                        if (!core->poll()) { std::this_thread::yield(); }
                    }
                });
        }
        go.store(true, std::memory_order_release);

        {
            std::unique_lock lk(state.mutex);
            state.cv.wait_for(lk, std::chrono::seconds(5),
                              [&] { return state.writes == static_cast<std::size_t>(count); });
        }
        stop_consumers.store(true, std::memory_order_release);
        for (auto& worker : workers) { worker.join(); }

        {
            std::scoped_lock lk(state.mutex);
            REQUIRE(state.writes == static_cast<std::size_t>(count));
            REQUIRE(state.content == expected);
        }
        core->stop();
    }
    REQUIRE(state.writes == static_cast<std::size_t>(count));
    REQUIRE(state.content == expected);
}

TEST_CASE("Concurrent stop and flush orchestration preserves exactly-once output",
          "[async][lifecycle][stop][concurrency]")
{
    constexpr int count = 30;
    constexpr int kFlushers = 3;
    for (int iteration = 0; iteration < 10; ++iteration)
    {
        CountState state;
        const std::string expected = expected_numbered("stress", count);
        using Core = AsyncLoggerCore<SinkList<CountSink>>;
        using Logger = AsyncLogger<MinimalPattern, SinkList<CountSink>, "stress", 4096>;
        {
            auto core = std::make_shared<Core>(CountSink {&state});
            core->start();
            Logger logger {core};
            log_numbered(logger, "stress", count);

            std::mutex start_mutex;
            std::condition_variable start_cv;
            int ready = 0;
            bool go = false;
            std::vector<std::thread> workers;
            for (int i = 0; i < kFlushers; ++i)
            {
                workers.emplace_back(
                    [&]
                    {
                        {
                            std::unique_lock lk(start_mutex);
                            ++ready;
                            if (ready == kFlushers + 1) { go = true; }
                            start_cv.notify_all();
                            start_cv.wait(lk, [&] { return go; });
                        }
                        core->flush_async();
                    });
            }
            workers.emplace_back(
                [&]
                {
                    {
                        std::unique_lock lk(start_mutex);
                        ++ready;
                        if (ready == kFlushers + 1) { go = true; }
                        start_cv.notify_all();
                        start_cv.wait(lk, [&] { return go; });
                    }
                    core->stop();
                });
            for (auto& worker : workers) { worker.join(); }

            {
                std::scoped_lock lk(state.mutex);
                REQUIRE(state.writes == static_cast<std::size_t>(count));
                REQUIRE(state.content == expected);
            }
        }
    }
}
