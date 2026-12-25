#include "../log.hpp"
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{

struct PolicyState
{
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::string content;
    std::vector<std::string> errors;
    std::size_t writes = 0;

    [[nodiscard]] std::size_t total_reported_drops() const
    {
        std::scoped_lock lk(mutex);
        std::size_t total = 0;
        for (const auto& line : errors)
        {
            std::size_t value = 0;
            const auto [ptr, ec] = std::from_chars(line.data(), line.data() + line.size(), value);
            if (ec == std::errc {} && line.find("dropped") != std::string::npos)
            {
                total += value;
            }
        }
        return total;
    }
};

class PolicySink
{
public:
    PolicySink() : state_(nullptr) {}
    explicit PolicySink(PolicyState* state) : state_(state) {}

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

    void flush(ErrorHandler) {}

private:
    PolicyState* state_;
};

template <typename Logger>
void attach_error_handler(Logger& logger, PolicyState& state)
{
    logger.set_error_handler(
        [&state](std::string_view message)
        {
            {
                std::scoped_lock lk(state.mutex);
                state.errors.emplace_back(message);
            }
            state.cv.notify_all();
        });
}

struct GateState
{
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::string content;
    std::size_t writes = 0;
    bool gate_enabled = false;
    bool pause_consumed = false;
    bool paused = false;
    bool release = false;
};

class GateSink
{
public:
    GateSink() : state_(nullptr) {}
    explicit GateSink(GateState* state) : state_(state) {}

    void write(const FormattedMsg& msg, ErrorHandler)
    {
        if (state_ == nullptr) { return; }
        std::unique_lock lk(state_->mutex);
        if (state_->gate_enabled && !state_->pause_consumed)
        {
            state_->pause_consumed = true;
            state_->paused = true;
            state_->cv.notify_all();
            state_->cv.wait(lk, [this] { return state_->release; });
        }
        ++state_->writes;
        state_->content.append(msg.view());
        state_->cv.notify_all();
    }

    void flush(ErrorHandler) {}

private:
    GateState* state_;
};

struct BlockSignal
{
    std::mutex mutex;
    std::condition_variable cv;
    bool fired = false;
};

std::atomic<BlockSignal*> g_block_signal {nullptr};

void block_wait_hook()
{
    auto* signal = g_block_signal.load(std::memory_order_acquire);
    if (signal == nullptr) { return; }
    {
        std::scoped_lock lk(signal->mutex);
        signal->fired = true;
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
        g_block_signal.store(nullptr, std::memory_order_release);
    }
};

template <QueueFullPolicy Policy>
std::size_t measure_empty_string_frame()
{
    using SinkType = SinkList<PolicySink>;
    using Logger = AsyncLogger<MinimalPattern, SinkType, "frame_boundary", 1024, Policy>;
    using Backend = ink_log::SharedBackend<SinkType>;

    PolicyState state;
    typename Backend::Core::BackendConfig config {.manual_pump = true};
    Backend backend {config, PolicySink {&state}};
    Logger logger {backend.core()};
    auto* ctx = backend.core()->get_local_context(1024);
    LOG_INFO(logger, "{}", std::string {});
    const auto frame_size = ctx->ring_buf.read_span().size();
    while (backend.poll()) {}
    return frame_size;
}

template <QueueFullPolicy Policy>
std::size_t measure_post_formatted_frame()
{
    using SinkType = SinkList<PolicySink>;
    using Logger = AsyncLogger<MinimalPattern, SinkType, "post_formatted_frame", 1024, Policy>;
    using Backend = ink_log::SharedBackend<SinkType>;

    PolicyState state;
    typename Backend::Core::BackendConfig config {.manual_pump = true};
    Backend backend {config, PolicySink {&state}};
    Logger logger {backend.core()};
    auto* ctx = backend.core()->get_local_context(1024);
    logger.info(FormatWithLocation {std::string_view {"plain text"}});
    const auto frame_size = ctx->ring_buf.read_span().size();
    while (backend.poll()) {}
    return frame_size;
}

template <QueueFullPolicy Policy>
std::size_t measure_short_ok_frame()
{
    using SinkType = SinkList<PolicySink>;
    using Logger = AsyncLogger<MinimalPattern, SinkType, "short_ok_frame", 1024, Policy>;
    using Backend = ink_log::SharedBackend<SinkType>;

    PolicyState state;
    typename Backend::Core::BackendConfig config {.manual_pump = true};
    Backend backend {config, PolicySink {&state}};
    Logger logger {backend.core()};
    auto* ctx = backend.core()->get_local_context(1024);
    LOG_INFO(logger, "ok");
    const auto frame_size = ctx->ring_buf.read_span().size();
    while (backend.poll()) {}
    return frame_size;
}

std::string expected_lines(const char* prefix, int count)
{
    std::string expected;
    for (int i = 0; i < count; ++i)
    {
        expected += std::format("INFO: {} {}\n", prefix, i);
    }
    return expected;
}

} // namespace

TEST_CASE("Block rejects an oversized frame and delivers the next message",
          "[async][policy][block][overflow]")
{
    PolicyState state;
    {
        auto logger = async_logger<"oversize_block", 4096, QueueFullPolicy::Block>() |
                      MinimalPattern {} | PolicySink {&state};
        attach_error_handler(logger, state);

        const std::string oversized(4097, 'a');
        REQUIRE_THROWS_AS(
            ([&] { logger.info("{}", oversized); }()),
            std::length_error);

        LOG_INFO(logger, "ok");
        logger.flush();

        std::scoped_lock lk(state.mutex);
        REQUIRE(state.errors.empty());
        REQUIRE(state.writes == 1);
        REQUIRE(state.content == "INFO: ok\n");
    }
}

TEST_CASE("Block rejects oversize for post_formatted and delivers next message",
          "[async][policy][block][overflow][plain]")
{
    {
        SpscRingBuffer probe(64);
        REQUIRE(probe.is_mirrored());
        REQUIRE(probe.capacity() == 64);
        REQUIRE(probe.view_length() > probe.capacity());
    }
    const bool plain_oversized_at_64 =
        measure_post_formatted_frame<QueueFullPolicy::Block>() > 64;
    const bool short_ok_fits_64 = measure_short_ok_frame<QueueFullPolicy::Block>() <= 64;
    PolicyState state;
    if (plain_oversized_at_64)
    {
        auto logger = async_logger<"plain_block_overflow", 64, QueueFullPolicy::Block>() |
                      MinimalPattern {} | PolicySink {&state};
        attach_error_handler(logger, state);

        REQUIRE_THROWS_AS(
            ([&]
             { logger.info(FormatWithLocation {std::string_view {"plain text"}}); }()),
            std::length_error);
        logger.flush();

        if (short_ok_fits_64)
        {
            LOG_INFO(logger, "ok");
            logger.flush();
            std::scoped_lock lk(state.mutex);
            REQUIRE(state.errors.empty());
            REQUIRE(state.writes == 1);
            REQUIRE(state.content == "INFO: ok\n");
        }
        else
        {
            // MSVC closure layout can make even the shortest macro frame larger than
            // a 64B logical queue; verify rejection left no Drop/half state, then
            // verify next-message recovery on a queue that can hold its frame.
            REQUIRE(measure_short_ok_frame<QueueFullPolicy::Block>() <= 256);
            {
                std::scoped_lock lk(state.mutex);
                REQUIRE(state.errors.empty());
                REQUIRE(state.writes == 0);
                REQUIRE(state.content.empty());
            }
            PolicyState recovered;
            {
                auto recovery =
                    async_logger<"plain_block_recover", 256, QueueFullPolicy::Block>() |
                    MinimalPattern {} | PolicySink {&recovered};
                attach_error_handler(recovery, recovered);
                LOG_INFO(recovery, "ok");
                recovery.flush();
                std::scoped_lock lk(recovered.mutex);
                REQUIRE(recovered.errors.empty());
                REQUIRE(recovered.writes == 1);
                REQUIRE(recovered.content == "INFO: ok\n");
            }
        }
    }
    else
    {
        // libc++ layout: the post_formatted frame is exactly 64B and fits the 64B
        // logical queue, so rejection must be tested on a smaller (32B) queue.
        REQUIRE(measure_post_formatted_frame<QueueFullPolicy::Block>() > 32);
        auto rejection_logger =
            async_logger<"plain_block_reject32", 32, QueueFullPolicy::Block>() |
            MinimalPattern {} | PolicySink {&state};
        attach_error_handler(rejection_logger, state);
        REQUIRE_THROWS_AS(
            ([&]
             {
                 rejection_logger.info(
                     FormatWithLocation {std::string_view {"plain text"}});
             }()),
            std::length_error);
        rejection_logger.flush();
        {
            std::scoped_lock lk(state.mutex);
            REQUIRE(state.errors.empty());
            REQUIRE(state.writes == 0);
            REQUIRE(state.content.empty());
        }

        // Separate 64B delivery check; this is not same-queue recovery of the 32B
        // rejection queue (no frame in this layout fits 32B).
        PolicyState delivered;
        {
            auto delivery =
                async_logger<"plain_block_deliver64", 64, QueueFullPolicy::Block>() |
                MinimalPattern {} | PolicySink {&delivered};
            attach_error_handler(delivery, delivered);
            LOG_INFO(delivery, "ok");
            delivery.flush();
            std::scoped_lock lk(delivered.mutex);
            REQUIRE(delivered.errors.empty());
            REQUIRE(delivered.writes == 1);
            REQUIRE(delivered.content == "INFO: ok\n");
        }
    }
}

TEST_CASE("ManualPump Drop reports pure oversized drop on flush",
          "[async][policy][drop][overflow][manual]")
{
    PolicyState state;
    const std::string oversized(4097, 'a');
    {
        auto logger = async_logger<"manual_drop_pure", 4096>() | ManualPump{} |
                      MinimalPattern {} | PolicySink {&state};
        attach_error_handler(logger, state);

        logger.info("{}", oversized);
        logger.flush();
        {
            std::scoped_lock lk(state.mutex);
            REQUIRE(state.writes == 0);
            REQUIRE(state.content.empty());
            REQUIRE(state.errors.size() == 1);
        }
        REQUIRE(state.total_reported_drops() == 1);

        LOG_INFO(logger, "ok");
        logger.flush();
        {
            std::scoped_lock lk(state.mutex);
            REQUIRE(state.writes == 1);
            REQUIRE(state.content == "INFO: ok\n");
        }
        REQUIRE(state.total_reported_drops() == 1);
    }
}

TEST_CASE("Manual core flush_all reports pure oversized drop",
          "[async][policy][drop][overflow][manual]")
{
    PolicyState state;
    const std::string oversized(4097, 'a');
    {
        using Backend = ink_log::SharedBackend<SinkList<PolicySink>>;
        using Logger = AsyncLogger<MinimalPattern, SinkList<PolicySink>, "flushall_drop", 4096>;
        typename Backend::Core::BackendConfig config {.manual_pump = true};
        Backend backend {config, PolicySink {&state}};
        Logger logger {backend.core()};
        attach_error_handler(logger, state);

        logger.info("{}", oversized);
        backend.core()->flush_async();
        {
            std::scoped_lock lk(state.mutex);
            REQUIRE(state.writes == 0);
            REQUIRE(state.content.empty());
            REQUIRE(state.errors.size() == 1);
        }
        REQUIRE(state.total_reported_drops() == 1);

        LOG_INFO(logger, "ok");
        backend.core()->flush_async();
        {
            std::scoped_lock lk(state.mutex);
            REQUIRE(state.writes == 1);
            REQUIRE(state.content == "INFO: ok\n");
        }
        REQUIRE(state.total_reported_drops() == 1);
    }
}

TEST_CASE("Drop post_formatted oversized frame is observable before later success",
          "[async][policy][drop][overflow][plain]")
{
    {
        SpscRingBuffer probe(64);
        REQUIRE(probe.is_mirrored());
        REQUIRE(probe.capacity() == 64);
        REQUIRE(probe.view_length() > probe.capacity());
    }
    const bool plain_oversized_at_64 =
        measure_post_formatted_frame<QueueFullPolicy::Drop>() > 64;
    const bool short_ok_fits_64 = measure_short_ok_frame<QueueFullPolicy::Drop>() <= 64;
    PolicyState state;
    if (plain_oversized_at_64)
    {
        auto logger = async_logger<"plain_drop_overflow", 64>() | MinimalPattern {} |
                      PolicySink {&state};
        attach_error_handler(logger, state);

        logger.info(FormatWithLocation {std::string_view {"plain text"}});
        logger.flush();
        {
            std::scoped_lock lk(state.mutex);
            REQUIRE(state.writes == 0);
            REQUIRE(state.content.empty());
            REQUIRE(state.errors.size() == 1);
        }
        REQUIRE(state.total_reported_drops() == 1);

        if (short_ok_fits_64)
        {
            LOG_INFO(logger, "ok");
            logger.flush();
            {
                std::scoped_lock lk(state.mutex);
                REQUIRE(state.writes == 1);
                REQUIRE(state.content == "INFO: ok\n");
            }
            REQUIRE(state.total_reported_drops() == 1);
        }
        else
        {
            // See Block variant: on MSVC a 64B queue cannot hold the shortest frame.
            REQUIRE(measure_short_ok_frame<QueueFullPolicy::Drop>() <= 256);
            logger.flush();
            {
                std::scoped_lock lk(state.mutex);
                REQUIRE(state.writes == 0);
                REQUIRE(state.content.empty());
                REQUIRE(state.errors.size() == 1);
            }
            REQUIRE(state.total_reported_drops() == 1);
            PolicyState recovered;
            {
                auto recovery = async_logger<"plain_drop_recover", 256>() | MinimalPattern {} |
                                PolicySink {&recovered};
                attach_error_handler(recovery, recovered);
                LOG_INFO(recovery, "ok");
                recovery.flush();
                std::scoped_lock lk(recovered.mutex);
                REQUIRE(recovered.errors.empty());
                REQUIRE(recovered.writes == 1);
                REQUIRE(recovered.content == "INFO: ok\n");
            }
            REQUIRE(recovered.total_reported_drops() == 0);
        }
    }
    else
    {
        // libc++ layout: the post_formatted frame is exactly 64B and fits the 64B
        // logical queue, so drop rejection is verified on a smaller (32B) queue.
        REQUIRE(measure_post_formatted_frame<QueueFullPolicy::Drop>() > 32);
        auto rejection_logger = async_logger<"plain_drop_reject32", 32>() | MinimalPattern {} |
                                PolicySink {&state};
        attach_error_handler(rejection_logger, state);
        rejection_logger.info(FormatWithLocation {std::string_view {"plain text"}});
        rejection_logger.flush();
        {
            std::scoped_lock lk(state.mutex);
            REQUIRE(state.writes == 0);
            REQUIRE(state.content.empty());
            REQUIRE(state.errors.size() == 1);
        }
        REQUIRE(state.total_reported_drops() == 1);

        // Separate 64B delivery check; this is not same-queue recovery of the 32B
        // rejection queue (no frame in this layout fits 32B).
        PolicyState delivered;
        {
            auto delivery =
                async_logger<"plain_drop_deliver64", 64>() | MinimalPattern {} |
                PolicySink {&delivered};
            attach_error_handler(delivery, delivered);
            LOG_INFO(delivery, "ok");
            delivery.flush();
            std::scoped_lock lk(delivered.mutex);
            REQUIRE(delivered.errors.empty());
            REQUIRE(delivered.writes == 1);
            REQUIRE(delivered.content == "INFO: ok\n");
        }
        REQUIRE(delivered.total_reported_drops() == 0);
    }
}

TEST_CASE("Drop accepts exact-capacity and below-boundary frames, drops above",
          "[async][policy][drop][boundary]")
{
    constexpr std::size_t capacity = 1024;
    constexpr std::size_t alignment = alignof(std::max_align_t);
    const std::size_t base_frame = measure_empty_string_frame<QueueFullPolicy::Drop>();
    REQUIRE(base_frame > alignment);
    REQUIRE(base_frame + alignment < capacity);

    const std::size_t exact_length = capacity - base_frame;
    const std::size_t below_length = capacity - alignment - base_frame;
    const std::size_t above_length = capacity - base_frame + alignment;
    REQUIRE(exact_length + 8 < FormattedMsg::BUFFER_SIZE);
    REQUIRE(below_length + 8 < FormattedMsg::BUFFER_SIZE);

    const std::string exact_payload(exact_length, 'e');
    const std::string below_payload(below_length, 'b');
    const std::string above_payload(above_length, 'a');
    const std::string expected = std::format("INFO: {}\nINFO: {}\nINFO: ok\n",
                                             exact_payload, below_payload);

    PolicyState state;
    {
        auto logger = async_logger<"frame_boundary", capacity>() | MinimalPattern {} |
                      PolicySink {&state};
        attach_error_handler(logger, state);

        LOG_INFO(logger, "{}", exact_payload);
        logger.flush();
        LOG_INFO(logger, "{}", below_payload);
        logger.flush();
        LOG_INFO(logger, "{}", above_payload);
        logger.flush();
        REQUIRE(state.total_reported_drops() == 1);
        LOG_INFO(logger, "ok");
        logger.flush();

        std::scoped_lock lk(state.mutex);
        REQUIRE(state.writes == 3);
        REQUIRE(state.content == expected);
    }
    REQUIRE(state.total_reported_drops() == 1);
}

TEST_CASE("Background Block recovers in order after paused consumer is released",
          "[async][policy][block][gate][recovery]")
{
    constexpr int count = 300;
    GateState gate;
    gate.gate_enabled = true;
    GateState* gate_ptr = &gate;
    const std::string expected = expected_lines("item", count);

    bool paused_seen = false;
    bool blocked_seen = false;
    bool producer_completed = false;
    bool all_written = false;
    std::string observed_content;
    std::size_t observed_writes = 0;

    {
        HookGuard guard;
        BlockSignal block_signal;
        g_block_signal.store(&block_signal, std::memory_order_release);
        ink_log_test_hook::on_block_wait_enter.store(&block_wait_hook,
                                                     std::memory_order_release);

        auto logger = async_logger<"bg_gate_recover", 4096, QueueFullPolicy::Block>() |
                      MinimalPattern {} | GateSink {gate_ptr};

        std::mutex producer_mutex;
        std::condition_variable producer_cv;

        std::thread producer(
            [&]
            {
                for (int i = 0; i < count; ++i) { LOG_INFO(logger, "item {}", i); }
                {
                    std::scoped_lock lk(producer_mutex);
                    producer_completed = true;
                }
                producer_cv.notify_all();
            });

        {
            std::unique_lock lk(gate.mutex);
            paused_seen = gate.cv.wait_for(lk, std::chrono::seconds(5),
                                           [&] { return gate.paused; });
        }
        {
            std::unique_lock lk(block_signal.mutex);
            blocked_seen = block_signal.cv.wait_for(lk, std::chrono::seconds(5),
                                                    [&] { return block_signal.fired; });
        }
        {
            std::scoped_lock lk(gate.mutex);
            gate.release = true;
        }
        gate.cv.notify_all();

        {
            std::unique_lock lk(producer_mutex);
            producer_cv.wait_for(lk, std::chrono::seconds(5),
                                 [&] { return producer_completed; });
        }
        producer.join();
        logger.flush();

        {
            std::scoped_lock lk(gate.mutex);
            all_written = gate.writes == static_cast<std::size_t>(count);
            observed_writes = gate.writes;
            observed_content = gate.content;
        }
    }

    REQUIRE(paused_seen);
    REQUIRE(blocked_seen);
    REQUIRE(producer_completed);
    REQUIRE(all_written);
    REQUIRE(observed_writes == static_cast<std::size_t>(count));
    REQUIRE(observed_content == expected);
}

TEST_CASE("ManualPump supports external consumer recovery with Block",
          "[async][policy][block][manual][recovery]")
{
    constexpr int count = 300;
    GateState gate;
    gate.gate_enabled = true;
    GateState* gate_ptr = &gate;
    const std::string expected = expected_lines("manual", count);

    bool paused_seen = false;
    bool blocked_seen = false;
    bool producer_completed = false;
    bool all_written = false;
    std::string observed_content;
    std::size_t observed_writes = 0;

    {
        HookGuard guard;
        BlockSignal block_signal;
        g_block_signal.store(&block_signal, std::memory_order_release);
        ink_log_test_hook::on_block_wait_enter.store(&block_wait_hook,
                                                     std::memory_order_release);

        auto logger = async_logger<"manual_gate_recover", 4096, QueueFullPolicy::Block>() |
                      ManualPump {} | MinimalPattern {} | GateSink {gate_ptr};
        logger.ensure_materialized();

        std::atomic<bool> stop_consumer {false};
        std::thread consumer(
            [&]
            {
                while (!stop_consumer.load(std::memory_order_acquire))
                {
                    if (!logger.poll()) { std::this_thread::yield(); }
                }
            });

        std::mutex producer_mutex;
        std::condition_variable producer_cv;
        std::thread producer(
            [&]
            {
                for (int i = 0; i < count; ++i) { LOG_INFO(logger, "manual {}", i); }
                {
                    std::scoped_lock lk(producer_mutex);
                    producer_completed = true;
                }
                producer_cv.notify_all();
            });

        {
            std::unique_lock lk(gate.mutex);
            paused_seen = gate.cv.wait_for(lk, std::chrono::seconds(5),
                                           [&] { return gate.paused; });
        }
        {
            std::unique_lock lk(block_signal.mutex);
            blocked_seen = block_signal.cv.wait_for(lk, std::chrono::seconds(5),
                                                    [&] { return block_signal.fired; });
        }
        {
            std::scoped_lock lk(gate.mutex);
            gate.release = true;
        }
        gate.cv.notify_all();

        {
            std::unique_lock lk(producer_mutex);
            producer_cv.wait_for(lk, std::chrono::seconds(5),
                                 [&] { return producer_completed; });
        }
        producer.join();

        {
            std::unique_lock lk(gate.mutex);
            all_written = gate.cv.wait_for(lk, std::chrono::seconds(5),
                                           [&] { return gate.writes == static_cast<std::size_t>(count); });
        }
        stop_consumer.store(true, std::memory_order_release);
        consumer.join();
        logger.flush();

        {
            std::scoped_lock lk(gate.mutex);
            observed_writes = gate.writes;
            observed_content = gate.content;
        }
    }

    REQUIRE(paused_seen);
    REQUIRE(blocked_seen);
    REQUIRE(producer_completed);
    REQUIRE(all_written);
    REQUIRE(observed_writes == static_cast<std::size_t>(count));
    REQUIRE(observed_content == expected);
}
