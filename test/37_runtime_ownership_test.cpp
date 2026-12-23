#include "../log.hpp"
#include "test_temp_path.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{

std::string temp_path(const char* tag)
{ return ink_log_test::unique_temp_path(tag, tag); }

void remove_path(const std::string& path)
{
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
}

std::string read_file(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

SinkRequirements rendered_requirements()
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

SinkRequirements raw_requirements()
{
    return SinkRequirements {
        .fields = field_bit(LogField::time) | field_bit(LogField::message) |
                  field_bit(LogField::thread_name) | field_bit(LogField::thread_id),
        .mode = SinkMode::raw_record,
        .time_source = TimeSource::event_time,
        .needs_producer_event_time = true,
        .needs_producer_thread = true,
        .needs_multiline_metadata = false,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
}

struct ProbeState
{
    std::mutex mutex;
    std::string output;
    std::vector<std::string> events;
    std::vector<std::uint64_t> event_threads;

    std::atomic<std::size_t> requirements_calls {0};
    std::atomic<std::size_t> write_record_calls {0};
    std::atomic<std::size_t> write_line_calls {0};
    std::atomic<std::size_t> flush_calls {0};
    std::atomic<std::size_t> sync_calls {0};
    std::atomic<std::size_t> destructor_calls {0};

    std::atomic<int> active_callbacks {0};
    std::atomic<int> depth {0};
    std::atomic<int> max_active {0};
    std::atomic<int> max_depth {0};
    std::atomic<bool> violation {false};

    std::atomic<bool> throw_write_once {false};
    std::atomic<bool> throw_flush {false};
    std::atomic<bool> throw_flush_once {false};
    std::atomic<bool> throw_sync {false};
    std::atomic<bool> throw_sync_once {false};

    // 配置阶段阻塞用（用于确定性并发配置/析构测试）。
    bool block_requirements = false;
    bool requirements_entered = false;
    bool requirements_release = false;
    std::mutex req_mutex;
    std::condition_variable req_cv;

    std::string copy_output()
    {
        const std::lock_guard lk {mutex};
        return output;
    }

    std::vector<std::string> copy_events()
    {
        const std::lock_guard lk {mutex};
        return events;
    }

    std::vector<std::uint64_t> copy_event_threads()
    {
        const std::lock_guard lk {mutex};
        return event_threads;
    }

    void clear_events()
    {
        const std::lock_guard lk {mutex};
        events.clear();
        event_threads.clear();
    }
};

// 带线程安全/递归深度/事件顺序记录的可注入故障 RuntimeSink。
class ProbeSink final : public ink_log::RuntimeSink
{
public:
    ProbeSink(std::shared_ptr<ProbeState> state, SinkRequirements requirements)
        : state_(std::move(state)), requirements_(requirements)
    {}

    ~ProbeSink() override
    {
        state_->destructor_calls.fetch_add(1, std::memory_order_relaxed);
        if (state_->active_callbacks.load(std::memory_order_acquire) != 0)
        {
            state_->violation.store(true, std::memory_order_release);
        }
    }

    [[nodiscard]] SinkRequirements requirements() const noexcept override
    {
        state_->requirements_calls.fetch_add(1, std::memory_order_relaxed);
        if (state_->block_requirements)
        {
            std::unique_lock lk {state_->req_mutex};
            state_->requirements_entered = true;
            state_->req_cv.notify_all();
            state_->req_cv.wait(lk, [&] { return state_->requirements_release; });
        }
        return requirements_;
    }

    void write_record(const LogRecordView& record, const ErrorHandler&) override
    {
        CallbackGuard guard {*state_, "write_record"};
        state_->write_record_calls.fetch_add(1, std::memory_order_relaxed);
        if (state_->throw_write_once.exchange(false, std::memory_order_acq_rel))
        {
            throw std::runtime_error {"probe write_record boom"};
        }
        const std::lock_guard lk {state_->mutex};
        state_->output.append(record.message);
        state_->output.push_back('\n');
    }

    void write_line(const RenderedLine& line, const ErrorHandler&) override
    {
        CallbackGuard guard {*state_, "write_line"};
        state_->write_line_calls.fetch_add(1, std::memory_order_relaxed);
        if (state_->throw_write_once.exchange(false, std::memory_order_acq_rel))
        {
            throw std::runtime_error {"probe write_line boom"};
        }
        std::this_thread::yield();
        const std::lock_guard lk {state_->mutex};
        state_->output.append(line.view());
    }

    void flush(const ErrorHandler&) override
    {
        CallbackGuard guard {*state_, "flush"};
        state_->flush_calls.fetch_add(1, std::memory_order_relaxed);
        if (state_->throw_flush.load(std::memory_order_acquire) ||
            state_->throw_flush_once.exchange(false, std::memory_order_acq_rel))
        {
            throw std::runtime_error {"probe flush boom"};
        }
    }

    void sync(const ErrorHandler&) override
    {
        CallbackGuard guard {*state_, "sync"};
        state_->sync_calls.fetch_add(1, std::memory_order_relaxed);
        if (state_->throw_sync.load(std::memory_order_acquire) ||
            state_->throw_sync_once.exchange(false, std::memory_order_acq_rel))
        {
            throw std::runtime_error {"probe sync boom"};
        }
    }

private:
    struct CallbackGuard
    {
        ProbeState& state;

        CallbackGuard(ProbeState& s, const char* kind) : state(s)
        {
            if (state.active_callbacks.fetch_add(1, std::memory_order_acq_rel) != 0)
            {
                state.violation.store(true, std::memory_order_release);
            }
            int observed_max = state.max_active.load(std::memory_order_relaxed);
            const int now = state.active_callbacks.load(std::memory_order_relaxed);
            while (now > observed_max &&
                   !state.max_active.compare_exchange_weak(observed_max,
                                                           now,
                                                           std::memory_order_relaxed))
            {}
            const int depth = state.depth.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (depth > 1) { state.violation.store(true, std::memory_order_release); }
            observed_max = state.max_depth.load(std::memory_order_relaxed);
            while (depth > observed_max &&
                   !state.max_depth.compare_exchange_weak(observed_max,
                                                          depth,
                                                          std::memory_order_relaxed))
            {}
            {
                const std::lock_guard lk {state.mutex};
                state.events.emplace_back(kind);
                state.event_threads.push_back(thread_numeric_id());
            }
        }

        ~CallbackGuard()
        {
            state.depth.fetch_sub(1, std::memory_order_acq_rel);
            state.active_callbacks.fetch_sub(1, std::memory_order_acq_rel);
        }
    };

    std::shared_ptr<ProbeState> state_;
    SinkRequirements requirements_;
};

void wait_requirements_entered(const std::shared_ptr<ProbeState>& state)
{
    std::unique_lock lk {state->req_mutex};
    state->req_cv.wait(lk, [&] { return state->requirements_entered; });
}

} // namespace

TEST_CASE("Step07B SinkConfig copy/move and RuntimeSink unique binding",
          "[runtime_ownership][step07b]")
{
    const ink_log::AsyncOptions opts {.queue_capacity = 32 * 1024,
                                      .pattern = ink_log::PatternPreset::minimal_pattern,
                                      .manual_pump = true};

    auto state = std::make_shared<ProbeState>();
    auto sink = std::make_shared<ProbeSink>(state, rendered_requirements());
    auto cfg = ink_log::runtime_sink(sink);
    auto cfg_copy = cfg;
    auto cfg_moved = std::move(cfg_copy);
    REQUIRE(cfg_copy.empty());
    REQUIRE(!cfg_moved.empty());
    REQUIRE(cfg_moved.sink() == cfg.sink());
    REQUIRE(cfg_moved.sink().use_count() >= 3);

    // 同 Runtime 重复传同一 Sink 实例：配置阶段拒绝并回滚，不留下绑定。
    REQUIRE_THROWS_AS((ink_log::Runtime {
                          opts,
                          {cfg, cfg_moved}
    }),
                      LogError);
    // 无效选项在绑定前失败，Sink 仍可正常绑定。
    REQUIRE_THROWS_AS((ink_log::Runtime {ink_log::AsyncOptions {.queue_capacity = 0}, {cfg}}),
                      LogError);
    // 移动后的空 SinkConfig 不能绑定。
    REQUIRE_THROWS_AS((ink_log::Runtime {opts, {cfg_copy}}), LogError);

    // 第一次成功绑定。
    {
        ink_log::Runtime rt1 {opts, {cfg}};
        REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);
        auto log = rt1.async_logger("rt1");
        LOG_INFO(log, "rt1 {}", 1);
        rt1.flush();
        REQUIRE(state->copy_output() == "INFO: rt1 1\n");

        // 同一 SinkConfig 拷贝 / 同一 shared_ptr 包装的新配置都不能绑定到第二个 Runtime。
        REQUIRE_THROWS_AS((ink_log::Runtime {opts, {cfg_moved}}), LogError);
        REQUIRE_THROWS_AS((ink_log::Runtime {opts, {ink_log::SinkConfig {sink}}}), LogError);
        REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);
    }

    // Runtime 已销毁但 SinkConfig 仍持有同一 RuntimeSink：终身归属不可绑定第二个 Runtime。
    REQUIRE_THROWS_AS((ink_log::Runtime {opts, {cfg}}), LogError);
    REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);

    // 多 Sink 构造中途失败（第二个已绑定）必须回滚第一个 Sink 的 claim。
    auto state_busy = std::make_shared<ProbeState>();
    auto busy_sink = std::make_shared<ProbeSink>(state_busy, rendered_requirements());
    ink_log::Runtime busy_rt {opts, {ink_log::runtime_sink(busy_sink)}};
    auto state_free = std::make_shared<ProbeState>();
    auto free_sink = std::make_shared<ProbeSink>(state_free, rendered_requirements());
    REQUIRE_THROWS_AS((ink_log::Runtime {
                          opts,
                          {ink_log::runtime_sink(free_sink), ink_log::runtime_sink(busy_sink)}
    }),
                      LogError);
    REQUIRE(state_free->requirements_calls.load(std::memory_order_relaxed) == 0);
    // free_sink 的回滚使其可被新 Runtime 正常绑定。
    ink_log::Runtime free_rt {opts, {ink_log::runtime_sink(free_sink)}};
    REQUIRE(state_free->requirements_calls.load(std::memory_order_relaxed) == 1);
    auto free_log = free_rt.async_logger("free");
    LOG_INFO(free_log, "free {}", 2);
    free_rt.flush();
    REQUIRE(state_free->copy_output() == "INFO: free 2\n");
}

TEST_CASE("Step07B RuntimeState/DispatchPlan/Sink destruction order and lifetime",
          "[runtime_ownership][step07b]")
{
    const ink_log::AsyncOptions opts {.queue_capacity = 32 * 1024,
                                      .pattern = ink_log::PatternPreset::minimal_pattern,
                                      .manual_pump = true};

    auto state = std::make_shared<ProbeState>();
    auto sink = std::make_shared<ProbeSink>(state, rendered_requirements());
    std::weak_ptr<ink_log::RuntimeSink> weak_sink = sink;
    std::optional<ink_log::Logger> survivor;
    {
        std::unique_ptr<ink_log::Runtime> runtime;
        runtime = std::make_unique<ink_log::Runtime>(opts,
                                                     std::initializer_list<ink_log::SinkConfig> {
                                                         ink_log::runtime_sink(sink)});
        auto log = runtime->async_logger("survivor");
        survivor.emplace(log);
        sink.reset();
        REQUIRE(!weak_sink.expired());

        LOG_INFO(log, "before runtime dtor {}", 1);
        runtime.reset(); // Runtime 析构：停止/排空/刷新，但 DispatchPlan/Sink 由存活 Logger 保持
        REQUIRE(!weak_sink.expired());
        REQUIRE(state->destructor_calls.load(std::memory_order_relaxed) == 0);
        REQUIRE(state->copy_output() == "INFO: before runtime dtor 1\n");
        REQUIRE(state->flush_calls.load(std::memory_order_relaxed) >= 1);
        REQUIRE(!state->violation.load(std::memory_order_relaxed));
    }

    // Runtime 已销毁：存活 Logger 只能安全 no-op，flush/sync/stop 不访问已释放计划/Sink。
    survivor->info("ignored after runtime {}", 2);
    survivor->flush();
    survivor->sync();
    survivor->stop();
    REQUIRE(state->copy_output() == "INFO: before runtime dtor 1\n");
    REQUIRE(state->destructor_calls.load(std::memory_order_relaxed) == 0);
    survivor.reset();
    REQUIRE(weak_sink.expired());
    REQUIRE(state->destructor_calls.load(std::memory_order_relaxed) == 1);
    REQUIRE(!state->violation.load(std::memory_order_relaxed));
    REQUIRE(state->max_depth.load(std::memory_order_relaxed) <= 1);

    // 显式 stop + 析构路径不重复调用危险的 Sink flush/sync（Core 已 Stopped 幂等）。
    auto state2 = std::make_shared<ProbeState>();
    auto sink2 = std::make_shared<ProbeSink>(state2, rendered_requirements());
    {
        ink_log::Runtime runtime {opts, {ink_log::runtime_sink(sink2)}};
        auto log = runtime.async_logger("dup_stop");
        LOG_INFO(log, "pending {}", 3);
        runtime.stop();
        runtime.stop();
        runtime.flush();
        runtime.sync(); // stopped 后的 sync 仍可安全检查执行 Sink::sync
        REQUIRE(state2->flush_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(state2->sync_calls.load(std::memory_order_relaxed) == 1);
        runtime.stop();
    }
    REQUIRE(state2->flush_calls.load(std::memory_order_relaxed) == 1);
    REQUIRE(state2->sync_calls.load(std::memory_order_relaxed) == 1);
    REQUIRE(state2->copy_output() == "INFO: pending 3\n");

    // Runtime 析构与存活 Logger 的并发 flush/sync 交替执行：RuntimeState 由句柄保持，
    // 不会访问已释放 DispatchPlan/Sink，且 Sink 回调仍保持串行。
    auto state3 = std::make_shared<ProbeState>();
    auto sink3 = std::make_shared<ProbeSink>(state3, rendered_requirements());
    std::unique_ptr<ink_log::Runtime> runtime3;
    runtime3 = std::make_unique<ink_log::Runtime>(
        ink_log::AsyncOptions {.queue_capacity = 64 * 1024,
                               .overflow = ink_log::Overflow::block,
                               .pattern = ink_log::PatternPreset::minimal_pattern},
        std::initializer_list<ink_log::SinkConfig> {ink_log::runtime_sink(sink3)});
    auto log3 = runtime3->async_logger("concurrent_dtor");
    LOG_INFO(log3, "before concurrent dtor {}", 4);
    std::atomic<bool> worker_stop {false};
    std::thread worker(
        [&]
        {
            while (!worker_stop.load(std::memory_order_acquire))
            {
                log3.flush();
                log3.sync();
            }
        });
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    runtime3.reset();
    worker_stop.store(true, std::memory_order_release);
    worker.join();
    log3.stop();
    REQUIRE(state3->copy_output() == "INFO: before concurrent dtor 4\n");
    REQUIRE(state3->flush_calls.load(std::memory_order_relaxed) >= 1);
    REQUIRE(state3->max_active.load(std::memory_order_relaxed) == 1);
    REQUIRE(state3->max_depth.load(std::memory_order_relaxed) == 1);
    REQUIRE(!state3->violation.load(std::memory_order_relaxed));
    log3 = ink_log::Logger {};
    sink3.reset();
    REQUIRE(state3->destructor_calls.load(std::memory_order_relaxed) == 1);
}

TEST_CASE("Step07B concurrent Runtime configuration has one sink-config winner",
          "[runtime_ownership][step07b]")
{
    const ink_log::AsyncOptions opts {.queue_capacity = 32 * 1024,
                                      .pattern = ink_log::PatternPreset::minimal_pattern,
                                      .manual_pump = true};
    auto runtime = std::make_unique<ink_log::Runtime>(opts);

    auto blocking_state = std::make_shared<ProbeState>();
    blocking_state->block_requirements = true;
    auto blocking_cfg =
        ink_log::runtime_sink(std::make_shared<ProbeSink>(blocking_state, rendered_requirements()));
    std::optional<ink_log::Logger> winner;
    std::atomic<bool> winner_ok {false};
    std::atomic<bool> winner_unexpected {false};

    std::thread first(
        [&]
        {
            try
            {
                winner.emplace(runtime->async_logger("winner", {blocking_cfg}));
                winner_ok.store(true, std::memory_order_release);
            }
            catch (...)
            {
                winner_unexpected.store(true, std::memory_order_release);
            }
        });
    wait_requirements_entered(blocking_state);

    constexpr int kLosers = 6;
    std::vector<std::shared_ptr<ProbeState>> loser_states;
    std::vector<std::shared_ptr<ProbeSink>> loser_sinks;
    std::vector<ink_log::SinkConfig> loser_configs;
    std::vector<std::thread> losers;
    std::atomic<int> loser_log_errors {0};
    std::atomic<int> loser_other_errors {0};
    std::atomic<int> loser_started {0};

    loser_states.reserve(kLosers);
    loser_sinks.reserve(kLosers);
    loser_configs.reserve(kLosers);
    for (int i = 0; i < kLosers; ++i)
    {
        auto state = std::make_shared<ProbeState>();
        auto sink = std::make_shared<ProbeSink>(state, rendered_requirements());
        loser_states.push_back(state);
        loser_sinks.push_back(sink);
        loser_configs.push_back(ink_log::runtime_sink(sink));
    }
    for (int i = 0; i < kLosers; ++i)
    {
        losers.emplace_back(
            [&, i]
            {
                loser_started.fetch_add(1, std::memory_order_acq_rel);
                try
                {
                    auto l = runtime->async_logger("loser" + std::to_string(i),
                                                   {loser_configs[static_cast<std::size_t>(i)]});
                    (void)l;
                }
                catch (const LogError&)
                {
                    loser_log_errors.fetch_add(1, std::memory_order_relaxed);
                }
                catch (...)
                {
                    loser_other_errors.fetch_add(1, std::memory_order_relaxed);
                }
            });
    }
    while (loser_started.load(std::memory_order_acquire) < kLosers) { std::this_thread::yield(); }
    // 释放阻塞：winner 完成唯一配置，其余带 Sink 的并发调用稳定抛 LogError。
    {
        const std::lock_guard lk {blocking_state->req_mutex};
        blocking_state->requirements_release = true;
    }
    blocking_state->req_cv.notify_all();
    first.join();
    for (auto& t : losers) { t.join(); }

    REQUIRE(winner_ok.load(std::memory_order_acquire));
    REQUIRE(!winner_unexpected.load(std::memory_order_acquire));
    REQUIRE(winner.has_value());
    REQUIRE(loser_log_errors.load(std::memory_order_relaxed) == kLosers);
    REQUIRE(loser_other_errors.load(std::memory_order_relaxed) == 0);
    REQUIRE(blocking_state->requirements_calls.load(std::memory_order_relaxed) == 1);
    for (const auto& state : loser_states)
    {
        REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 0);
    }

    // 后续带 Sink 的调用稳定抛 LogError；不带 Sink 的调用共享已有配置。
    for (int i = 0; i < 4; ++i)
    {
        REQUIRE_THROWS_AS(runtime->async_logger("again", {loser_configs[0]}), LogError);
    }
    auto shared = runtime->async_logger("shared");
    REQUIRE(shared.valid());
    LOG_INFO(*winner, "winner {}", 1);
    LOG_INFO(shared, "shared {}", 2);
    runtime->flush();
    REQUIRE(blocking_state->copy_output() == "INFO: winner 1\nINFO: shared 2\n");
    REQUIRE(blocking_state->requirements_calls.load(std::memory_order_relaxed) == 1);
    REQUIRE(loser_sinks.front()->requirements().known); // loser sink 未被 claim，独立可查
}

TEST_CASE("Step07B concurrent stop and Runtime destructor with logger creation",
          "[runtime_ownership][step07b]")
{
    const ink_log::AsyncOptions opts {.queue_capacity = 32 * 1024,
                                      .pattern = ink_log::PatternPreset::minimal_pattern,
                                      .manual_pump = true};

    // A) stop() 与 async_logger(带 Sink 首次配置) 并发：已进入配置的调用先线性化，
    //    stop 等待配置锁后停止；不会返回半初始化 Logger。
    {
        auto runtime = std::make_unique<ink_log::Runtime>(opts);
        auto state = std::make_shared<ProbeState>();
        state->block_requirements = true;
        auto cfg =
            ink_log::runtime_sink(std::make_shared<ProbeSink>(state, rendered_requirements()));
        std::optional<ink_log::Logger> created;
        std::atomic<bool> create_ok {false};
        std::atomic<bool> create_error {false};
        std::thread creator(
            [&]
            {
                try
                {
                    created.emplace(runtime->async_logger("during_stop", {cfg}));
                    create_ok.store(true, std::memory_order_release);
                }
                catch (...)
                {
                    create_error.store(true, std::memory_order_release);
                }
            });
        wait_requirements_entered(state);
        std::thread stopper([&] { runtime->stop(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        {
            const std::lock_guard lk {state->req_mutex};
            state->requirements_release = true;
        }
        state->req_cv.notify_all();
        creator.join();
        stopper.join();

        REQUIRE(create_ok.load(std::memory_order_acquire));
        REQUIRE(!create_error.load(std::memory_order_acquire));
        REQUIRE(created.has_value());
        REQUIRE(created->valid());
        REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);
        // stop 已线性化在创建之后：新日志 no-op，后续创建被拒绝。
        LOG_INFO(*created, "ignored after stop {}", 1);
        created->flush();
        created->sync();
        created->stop();
        REQUIRE_THROWS_AS(runtime->async_logger("after_stop"), LogError);
        REQUIRE(state->copy_output().empty());
    }

    // B) Runtime 析构与 async_logger 并发：异步创建在配置锁内完成，析构等待 active
    //    调用退出后停止并释放状态；返回的 Logger 句柄仍有效且后续安全 no-op。
    {
        std::unique_ptr<ink_log::Runtime> runtime;
        runtime = std::make_unique<ink_log::Runtime>(opts);
        auto state = std::make_shared<ProbeState>();
        state->block_requirements = true;
        std::optional<ink_log::SinkConfig> cfg;
        cfg.emplace(ink_log::runtime_sink(std::make_shared<ProbeSink>(state,
                                                                      rendered_requirements())));
        std::optional<ink_log::Logger> created;
        std::atomic<bool> create_ok {false};
        std::atomic<bool> destroyer_entered {false};
        std::thread creator(
            [&]
            {
                try
                {
                    created.emplace(runtime->async_logger("during_dtor", {*cfg}));
                    create_ok.store(true, std::memory_order_release);
                }
                catch (...)
                {}
            });
        wait_requirements_entered(state);
        std::thread destroyer(
            [&]
            {
                destroyer_entered.store(true, std::memory_order_release);
                runtime.reset();
            });
        while (!destroyer_entered.load(std::memory_order_acquire)) { std::this_thread::yield(); }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        {
            const std::lock_guard lk {state->req_mutex};
            state->requirements_release = true;
        }
        state->req_cv.notify_all();
        creator.join();
        destroyer.join();

        REQUIRE(create_ok.load(std::memory_order_acquire));
        REQUIRE(created.has_value());
        REQUIRE(created->valid());
        REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);
        created->info("ignored after dtor {}", 2);
        created->flush();
        created->sync();
        created->stop();
        REQUIRE(state->copy_output().empty());
        created.reset();
        cfg.reset(); // 测试持有的最后一份 SinkConfig 释放后 Sink 才析构
        REQUIRE(state->destructor_calls.load(std::memory_order_relaxed) == 1);
    }

    // C) stop 与其他 async_logger 调用的竞争循环：结果只允许完整 Logger 或 LogError。
    for (int round = 0; round < 8; ++round)
    {
        auto state = std::make_shared<ProbeState>();
        auto sink = std::make_shared<ProbeSink>(state, rendered_requirements());
        ink_log::Runtime runtime {opts, {ink_log::runtime_sink(sink)}};
        std::atomic<bool> go {false};
        std::atomic<int> ready {0};
        std::vector<std::thread> threads;
        std::thread stopper(
            [&]
            {
                ready.fetch_add(1, std::memory_order_release);
                while (!go.load(std::memory_order_acquire)) { std::this_thread::yield(); }
                runtime.stop();
            });
        std::vector<std::thread> creators;
        std::vector<std::optional<ink_log::Logger>> logs(4);
        for (int i = 0; i < 4; ++i)
        {
            creators.emplace_back(
                [&, i]
                {
                    ready.fetch_add(1, std::memory_order_release);
                    while (!go.load(std::memory_order_acquire)) { std::this_thread::yield(); }
                    try
                    {
                        logs[static_cast<std::size_t>(i)].emplace(
                            runtime.async_logger("race" + std::to_string(i)));
                    }
                    catch (const LogError&)
                    {}
                });
        }
        while (ready.load(std::memory_order_acquire) < 5) { std::this_thread::yield(); }
        go.store(true, std::memory_order_release);
        stopper.join();
        for (auto& t : creators) { t.join(); }
        bool all_valid = true;
        for (auto& log : logs)
        {
            if (log)
            {
                if (!log->valid()) { all_valid = false; }
                log->info("after race");
                log->flush();
            }
        }
        REQUIRE(all_valid);
    }
}

TEST_CASE("Step07B stop/flush/sync concurrency isolates Sink exceptions and recovers",
          "[runtime_ownership][step07b]")
{
    const ink_log::AsyncOptions opts {.queue_capacity = 512 * 1024,
                                      .overflow = ink_log::Overflow::block,
                                      .pattern = ink_log::PatternPreset::minimal_pattern};
    auto healthy_state = std::make_shared<ProbeState>();
    auto faulty_state = std::make_shared<ProbeState>();
    auto healthy = std::make_shared<ProbeSink>(healthy_state, rendered_requirements());
    auto faulty = std::make_shared<ProbeSink>(faulty_state, rendered_requirements());
    faulty_state->throw_flush.store(true, std::memory_order_release);
    faulty_state->throw_sync.store(true, std::memory_order_release);

    ink_log::Runtime runtime {
        opts,
        {ink_log::runtime_sink(healthy), ink_log::runtime_sink(faulty)}
    };
    auto log = runtime.async_logger("exception_stop");
    std::mutex err_mutex;
    std::string errors;
    log.set_error_handler(
        [&](std::string_view text)
        {
            const std::lock_guard lk {err_mutex};
            errors.append(text);
            errors.push_back('\n');
        });

    constexpr int N = 100;
    for (int i = 0; i < N; ++i) { LOG_INFO(log, "exception payload {}", i); }

    std::vector<std::thread> control;
    for (int i = 0; i < 4; ++i)
    {
        control.emplace_back(
            [&]
            {
                for (int k = 0; k < 20; ++k) { log.flush(); }
            });
    }
    for (int i = 0; i < 3; ++i)
    {
        control.emplace_back(
            [&]
            {
                for (int k = 0; k < 10; ++k) { log.sync(); }
            });
    }
    for (int i = 0; i < 4; ++i)
    {
        control.emplace_back(
            [&]
            {
                log.stop();
                log.stop();
            });
    }
    for (auto& t : control) { t.join(); }
    log.flush();
    log.sync();
    log.stop();

    REQUIRE(healthy_state->write_line_calls.load(std::memory_order_relaxed) == N);
    REQUIRE(faulty_state->write_line_calls.load(std::memory_order_relaxed) == N);
    REQUIRE(healthy_state->flush_calls.load(std::memory_order_relaxed) >= 1);
    REQUIRE(healthy_state->sync_calls.load(std::memory_order_relaxed) >= 1);
    {
        const std::lock_guard lk {err_mutex};
        REQUIRE(errors.find("probe flush boom") != std::string::npos);
        REQUIRE(errors.find("probe sync boom") != std::string::npos);
    }
    REQUIRE(!healthy_state->violation.load(std::memory_order_relaxed));
    REQUIRE(!faulty_state->violation.load(std::memory_order_relaxed));

    // 故障 Sink 恢复（异常一次性）后，后续消息/flush/sync 与正常 Sink 都能继续。
    const ink_log::AsyncOptions manual_opts {.queue_capacity = 64 * 1024,
                                             .pattern = ink_log::PatternPreset::minimal_pattern,
                                             .manual_pump = true};
    auto rec_healthy = std::make_shared<ProbeState>();
    auto rec_faulty = std::make_shared<ProbeState>();
    rec_faulty->throw_write_once.store(true, std::memory_order_release);
    auto rec_healthy_sink = std::make_shared<ProbeSink>(rec_healthy, rendered_requirements());
    auto rec_faulty_sink = std::make_shared<ProbeSink>(rec_faulty, rendered_requirements());
    auto recovery = ink_log::async("recovery",
                                   {ink_log::runtime_sink(rec_healthy_sink),
                                    ink_log::runtime_sink(rec_faulty_sink)},
                                   manual_opts);
    std::string rec_errors;
    recovery.set_error_handler([&](std::string_view text) { rec_errors.append(text); });

    LOG_INFO(recovery, "first {}", 1);
    LOG_INFO(recovery, "second {}", 2);
    recovery.poll(); // 第一条 faulty write 抛异常但被捕获，healthy 正常写；第二条两者写
    REQUIRE(rec_healthy->copy_output() == "INFO: first 1\nINFO: second 2\n");
    REQUIRE(rec_faulty->copy_output() == "INFO: second 2\n");
    REQUIRE(rec_errors.find("probe write_line boom") != std::string::npos);

    rec_faulty->throw_flush_once.store(true, std::memory_order_release);
    recovery.flush(); // faulty flush 抛一次异常，healthy flush 不受影响
    REQUIRE(rec_healthy->flush_calls.load(std::memory_order_relaxed) >= 1);
    recovery.flush(); // 恢复后两者 flush
    const auto healthy_flush_before = rec_healthy->flush_calls.load(std::memory_order_relaxed);
    rec_faulty->throw_sync_once.store(true, std::memory_order_release);
    recovery.sync(); // 内部先 flush 后 sync；faulty sync 抛一次异常但被捕获
    recovery.sync(); // 恢复后两者 sync
    REQUIRE(rec_healthy->flush_calls.load(std::memory_order_relaxed) >= healthy_flush_before);
    REQUIRE(rec_healthy->sync_calls.load(std::memory_order_relaxed) >= 2);
    REQUIRE(rec_errors.find("probe flush boom") != std::string::npos);
    REQUIRE(rec_errors.find("probe sync boom") != std::string::npos);
    recovery.stop();
}

TEST_CASE("Step07B Sink callbacks are serialized and ordered within one Runtime",
          "[runtime_ownership][step07b]")
{
    const ink_log::AsyncOptions manual_opts {.queue_capacity = 64 * 1024,
                                             .pattern = ink_log::PatternPreset::minimal_pattern,
                                             .manual_pump = true};

    // 单线程 ManualPump 确定性顺序：write_line -> flush -> sync（sync 语义包含先 flush）。
    auto order_state = std::make_shared<ProbeState>();
    auto order_sink = std::make_shared<ProbeSink>(order_state, rendered_requirements());
    {
        auto log = ink_log::async("order", {ink_log::runtime_sink(order_sink)}, manual_opts);
        LOG_INFO(log, "one {}", 1);
        LOG_INFO(log, "two {}", 2);
        REQUIRE(order_state->copy_events().empty());
        REQUIRE(log.poll());
        REQUIRE(log.poll() == false);
        REQUIRE(order_state->copy_events() ==
                std::vector<std::string> {"write_line", "write_line"});
        log.flush();
        log.sync();
        const auto events = order_state->copy_events();
        REQUIRE(events.size() == 5);
        REQUIRE(events[0] == "write_line");
        REQUIRE(events[1] == "write_line");
        REQUIRE(events[2] == "flush");
        REQUIRE(events[3] == "flush");
        REQUIRE(events[4] == "sync");
        const auto event_threads = order_state->copy_event_threads();
        REQUIRE(event_threads.size() == 5);
        for (const auto tid : event_threads) { REQUIRE(tid == thread_numeric_id()); }
        REQUIRE(order_state->max_active.load(std::memory_order_relaxed) == 1);
        REQUIRE(order_state->max_depth.load(std::memory_order_relaxed) == 1);
        REQUIRE(!order_state->violation.load(std::memory_order_relaxed));
    }

    // raw + rendered 同记录顺序：每条记录先 write_record，再 write_line。
    auto mixed_state = std::make_shared<ProbeState>();
    auto raw_sink = std::make_shared<ProbeSink>(mixed_state, raw_requirements());
    auto line_sink = std::make_shared<ProbeSink>(mixed_state, rendered_requirements());
    {
        auto log =
            ink_log::async("mixed",
                           {ink_log::runtime_sink(raw_sink), ink_log::runtime_sink(line_sink)},
                           manual_opts);
        LOG_INFO(log, "mix {}", 1);
        LOG_INFO(log, "mix {}", 2);
        log.poll();
        REQUIRE(mixed_state->copy_events() == std::vector<std::string> {"write_record",
                                                                        "write_line",
                                                                        "write_record",
                                                                        "write_line"});
        REQUIRE(mixed_state->max_active.load(std::memory_order_relaxed) == 1);
        REQUIRE(mixed_state->max_depth.load(std::memory_order_relaxed) == 1);
        REQUIRE(!mixed_state->violation.load(std::memory_order_relaxed));
    }

    // 后台线程 + 多生产者 + 并发 flush/sync/stop：同一 Runtime 的 Sink 回调绝不并发/递归。
    auto serial_state = std::make_shared<ProbeState>();
    auto serial_sink = std::make_shared<ProbeSink>(serial_state, rendered_requirements());
    ink_log::Runtime runtime {
        ink_log::AsyncOptions {.queue_capacity = 512 * 1024,
                               .overflow = ink_log::Overflow::block,
                               .pattern = ink_log::PatternPreset::minimal_pattern},
        {ink_log::runtime_sink(serial_sink)}
    };
    auto log = runtime.async_logger("serial");
    constexpr int kProducers = 4;
    constexpr int kPerProducer = 100;
    std::atomic<bool> go {false};
    std::atomic<int> ready {0};
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p)
    {
        producers.emplace_back(
            [&, p]
            {
                ready.fetch_add(1, std::memory_order_release);
                while (!go.load(std::memory_order_acquire)) { std::this_thread::yield(); }
                for (int i = 0; i < kPerProducer; ++i) { LOG_INFO(log, "serial {} {}", p, i); }
            });
    }
    std::vector<std::thread> control;
    control.emplace_back(
        [&]
        {
            for (int i = 0; i < 50; ++i) { log.flush(); }
        });
    control.emplace_back(
        [&]
        {
            for (int i = 0; i < 20; ++i) { log.sync(); }
        });
    while (ready.load(std::memory_order_acquire) < kProducers) { std::this_thread::yield(); }
    go.store(true, std::memory_order_release);
    for (auto& t : producers) { t.join(); }
    std::thread stop1([&] { log.stop(); });
    std::thread stop2([&] { runtime.stop(); });
    stop1.join();
    stop2.join();
    for (auto& t : control) { t.join(); }
    log.stop();

    REQUIRE(serial_state->write_line_calls.load(std::memory_order_relaxed) ==
            static_cast<std::size_t>(kProducers * kPerProducer));
    REQUIRE(serial_state->flush_calls.load(std::memory_order_relaxed) >= 1);
    REQUIRE(serial_state->max_active.load(std::memory_order_relaxed) == 1);
    REQUIRE(serial_state->max_depth.load(std::memory_order_relaxed) == 1);
    REQUIRE(!serial_state->violation.load(std::memory_order_relaxed));
    REQUIRE(serial_state->destructor_calls.load(std::memory_order_relaxed) == 0);
    {
        const auto events = serial_state->copy_events();
        const auto threads = serial_state->copy_event_threads();
        REQUIRE(events.size() == threads.size());
        std::uint64_t writer_thread = 0;
        for (std::size_t i = 0; i < events.size(); ++i)
        {
            if (events[i] == "write_line")
            {
                if (writer_thread == 0) { writer_thread = threads[i]; }
                else
                {
                    REQUIRE(threads[i] == writer_thread);
                }
            }
        }
        REQUIRE(writer_thread != 0);
        REQUIRE(writer_thread != thread_numeric_id()); // 后台消费线程，不是调用线程
    }
}


TEST_CASE("Step07B independent Runtimes and Logger::stop sharing semantics",
          "[runtime_ownership][step07b]")
{
    const ink_log::AsyncOptions manual_opts {.queue_capacity = 64 * 1024,
                                             .overflow = ink_log::Overflow::block,
                                             .pattern = ink_log::PatternPreset::minimal_pattern,
                                             .manual_pump = true};
    // 不同 Runtime 使用独立 Sink 实例：一个 stop/析构不影响另一个继续写入。
    auto state_a = std::make_shared<ProbeState>();
    auto state_b = std::make_shared<ProbeState>();
    auto sink_a = std::make_shared<ProbeSink>(state_a, rendered_requirements());
    auto sink_b = std::make_shared<ProbeSink>(state_b, rendered_requirements());
    auto rt_a = std::make_unique<ink_log::Runtime>(
        ink_log::AsyncOptions {.queue_capacity = 256 * 1024,
                               .overflow = ink_log::Overflow::block,
                               .pattern = ink_log::PatternPreset::minimal_pattern},
        std::initializer_list<ink_log::SinkConfig> {ink_log::runtime_sink(sink_a)});
    ink_log::Runtime rt_b {
        ink_log::AsyncOptions {.queue_capacity = 256 * 1024,
                               .overflow = ink_log::Overflow::block,
                               .pattern = ink_log::PatternPreset::minimal_pattern},
        {ink_log::runtime_sink(sink_b)}
    };
    auto log_a = rt_a->async_logger("a");
    auto log_b = rt_b.async_logger("b");
    LOG_INFO(log_a, "a pending {}", 1);
    std::atomic<bool> stop_a_returned {false};
    std::thread stop_a(
        [&]
        {
            rt_a->stop();
            stop_a_returned.store(true, std::memory_order_release);
        });
    for (int i = 0; i < 50; ++i) { LOG_INFO(log_b, "b {}", i); }
    rt_b.flush();
    stop_a.join();
    rt_a.reset();
    REQUIRE(stop_a_returned.load(std::memory_order_acquire));
    REQUIRE(state_a->copy_output() == "INFO: a pending 1\n");
    std::string expected_b;
    for (int i = 0; i < 50; ++i) { expected_b += std::format("INFO: b {}\n", i); }
    REQUIRE(state_b->copy_output() == expected_b);
    REQUIRE(state_a->requirements_calls.load(std::memory_order_relaxed) == 1);
    REQUIRE(state_b->requirements_calls.load(std::memory_order_relaxed) == 1);
    LOG_INFO(log_a, "a after stop {}", 2);
    log_a.flush();
    rt_b.stop();
    REQUIRE(state_a->copy_output() == "INFO: a pending 1\n");

    // Logger::stop() 影响同一 Runtime 所有 Logger 句柄；已提交消息先排空刷新，之后 no-op。
    auto shared_state = std::make_shared<ProbeState>();
    auto shared_sink = std::make_shared<ProbeSink>(shared_state, rendered_requirements());
    auto maybe_cfg = ink_log::runtime_sink(shared_sink);
    {
        ink_log::Runtime runtime {manual_opts, {maybe_cfg}};
        auto h1 = runtime.async_logger("h1");
        auto h2 = runtime.async_logger("h2");
        LOG_INFO(h1, "before shared stop {}", 1);
        LOG_INFO(h2, "before shared stop h2 {}", 2);
        h1.stop(); // 停止整个共享 Runtime
        h1.stop();
        h2.stop();
        h2.info("after shared stop");
        LOG_INFO(h2, "after shared stop macro");
        h2.flush();
        h2.sync();
        REQUIRE(shared_state->copy_output() ==
                "INFO: before shared stop 1\nINFO: before shared stop h2 2\n");
        REQUIRE(shared_state->flush_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(shared_state->sync_calls.load(std::memory_order_relaxed) == 1);
    }
    REQUIRE(shared_state->flush_calls.load(std::memory_order_relaxed) == 1);
    REQUIRE(shared_state->destructor_calls.load(std::memory_order_relaxed) == 0);
}

TEST_CASE("Step07B requirements queried once and DispatchPlan stays immutable",
          "[runtime_ownership][step07b]")
{
    const ink_log::AsyncOptions opts {.queue_capacity = 32 * 1024,
                                      .pattern = ink_log::PatternPreset::minimal_pattern,
                                      .manual_pump = true};
    auto state = std::make_shared<ProbeState>();
    auto sink = std::make_shared<ProbeSink>(state, rendered_requirements());
    auto cfg = ink_log::runtime_sink(sink);
    auto log = ink_log::async("immutable", {cfg}, opts);
    REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);

    auto copy = log;
    LOG_INFO(log, "one {}", 1);
    LOG_INFO(copy, "two {}", 2);
    log.flush();
    log.sync();
    log.stop();
    log.stop();
    copy.flush();
    copy.sync();
    REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);
    REQUIRE(state->write_line_calls.load(std::memory_order_relaxed) == 2);
    REQUIRE(state->flush_calls.load(std::memory_order_relaxed) >= 1);
    REQUIRE(state->sync_calls.load(std::memory_order_relaxed) >= 1);

    // 同一 Sink 在新的 Runtime 上复用会因终身绑定被拒绝；失败构造不启动线程/计划。
    REQUIRE_THROWS_AS((ink_log::Runtime {opts, {cfg}}), LogError);
    REQUIRE(state->requirements_calls.load(std::memory_order_relaxed) == 1);
    REQUIRE(state->copy_output() == "INFO: one 1\nINFO: two 2\n");
}
