// Step 10：公开 API 编译/运行测试。
// 本文件只通过安装/构建公开路径 `#include <ink_log/log.hpp>` 引入单头文件，
// 同时验证旧模板 API 与新 Runtime/Logger API 能在同一公开头下编译运行。
#include <ink_log/log.hpp>

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <memory>

namespace
{
struct LegacyProbeSink
{
    std::shared_ptr<std::atomic<std::size_t>> count;

    template <LogLevel Level>
    void write(const FormattedMsg&, const ErrorHandler&)
    { count->fetch_add(1, std::memory_order_relaxed); }

    void write(const FormattedMsg&, const ErrorHandler&)
    { count->fetch_add(1, std::memory_order_relaxed); }

    void flush(const ErrorHandler&) {}
};

class RawProbeSink final : public ink_log::RuntimeSink
{
public:
    explicit RawProbeSink(std::shared_ptr<std::atomic<std::size_t>> count)
        : count_(std::move(count))
    {}

    [[nodiscard]] SinkRequirements requirements() const noexcept override
    {
        return SinkRequirements {
            .fields = field_bit(LogField::message),
            .mode = SinkMode::raw_record,
            .time_source = TimeSource::none,
            .needs_producer_event_time = false,
            .needs_producer_thread = false,
            .needs_multiline_metadata = false,
            .adds_color = false,
            .min_level = LogLevel::trace,
            .known = true,
        };
    }

    void write_record(const LogRecordView& record, const ErrorHandler&) override
    {
        if (record.valid) { count_->fetch_add(1, std::memory_order_relaxed); }
    }
    void write_line(const RenderedLine&, const ErrorHandler&) override {}
    void flush(const ErrorHandler&) override {}
    void sync(const ErrorHandler& handler) override { flush(handler); }

private:
    std::shared_ptr<std::atomic<std::size_t>> count_;
};

class RenderedProbeSink final : public ink_log::RuntimeSink
{
public:
    explicit RenderedProbeSink(std::shared_ptr<std::atomic<std::size_t>> count)
        : count_(std::move(count))
    {}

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
    void write_line(const RenderedLine&, const ErrorHandler&) override
    { count_->fetch_add(1, std::memory_order_relaxed); }
    void flush(const ErrorHandler&) override {}
    void sync(const ErrorHandler& handler) override { flush(handler); }

private:
    std::shared_ptr<std::atomic<std::size_t>> count_;
};
} // namespace

TEST_CASE("Public header supports old template API and pipeline API", "[step10][public_api]")
{
    auto sync_count = std::make_shared<std::atomic<std::size_t>>(0);
    SyncLogger<MinimalPattern, SinkList<LegacyProbeSink>, ThreadSafe::False, "probe_sync">
        sync_log {LegacyProbeSink {sync_count}};
    LOG_INFO(sync_log, "old sync {}", 1);
    sync_log.flush();
    REQUIRE(sync_count->load() == 1);

    auto async_count = std::make_shared<std::atomic<std::size_t>>(0);
    using OldAsync = AsyncLogger<MinimalPattern, SinkList<LegacyProbeSink>, "probe_async">;
    OldAsync async_log {OldAsync::ManualPumpTag {}, LegacyProbeSink {async_count}};
    LOG_INFO(async_log, "old async {}", 2);
    while (async_log.poll()) {}
    async_log.flush();
    REQUIRE(async_count->load() == 1);

    auto pipe_count = std::make_shared<std::atomic<std::size_t>>(0);
    auto pipe_log = sync_logger<ThreadSafe::False, "probe_pipe">() | MinimalPattern {} |
                    LegacyProbeSink {pipe_count};
    LOG_INFO(pipe_log, "old pipe {}", 3);
    pipe_log.flush();
    REQUIRE(pipe_count->load() == 1);
}

TEST_CASE("Public Runtime/Logger API supports mixed sinks and factory functions",
          "[step10][public_api]")
{
    auto raw_count = std::make_shared<std::atomic<std::size_t>>(0);
    auto line_count = std::make_shared<std::atomic<std::size_t>>(0);
    ink_log::AsyncOptions options {};
    options.manual_pump = true;
    options.pattern = ink_log::PatternPreset::minimal_pattern;
    {
        ink_log::Runtime runtime(
            options,
            {ink_log::runtime_sink(std::make_shared<RawProbeSink>(raw_count)),
             ink_log::runtime_sink(std::make_shared<RenderedProbeSink>(line_count))});
        REQUIRE(runtime.initialized());
        auto logger = runtime.async_logger("probe_runtime");
        REQUIRE(logger.valid());
        REQUIRE(logger.name() == "probe_runtime");
        LOG_INFO(logger, "public runtime {}", 1);
        logger.info("public method {}", 2);
        while (logger.poll()) {}
        logger.flush();
        logger.sync();
        REQUIRE(raw_count->load() == 2);
        REQUIRE(line_count->load() == 2);
        runtime.stop();
        REQUIRE(runtime.initialized());
        // stop 后的提交是安全 no-op，不增加 Sink 回调。
        LOG_INFO(logger, "after stop");
        while (logger.poll()) {}
        REQUIRE(raw_count->load() == 2);
        REQUIRE(line_count->load() == 2);
    }

    auto sync_count = std::make_shared<std::atomic<std::size_t>>(0);
    {
        auto logger =
            ink_log::sync("probe_sync_factory",
                          {ink_log::runtime_sink(std::make_shared<RenderedProbeSink>(sync_count))},
                          ink_log::SyncOptions {.pattern =
                                                    ink_log::PatternPreset::minimal_pattern});
        LOG_INFO(logger, "public sync factory {}", 3);
        logger.flush();
        logger.sync();
        logger.stop();
    }
    REQUIRE(sync_count->load() == 1);

    auto async_count = std::make_shared<std::atomic<std::size_t>>(0);
    {
        auto logger =
            ink_log::async("probe_async_factory",
                           {ink_log::runtime_sink(std::make_shared<RawProbeSink>(async_count))},
                           options);
        LOG_INFO(logger, "public async factory {}", 4);
        while (logger.poll()) {}
        logger.flush();
        logger.sync();
        logger.stop();
    }
    REQUIRE(async_count->load() == 1);

    // Logger 句柄复制/移动共享同一 RuntimeState；移动后源对象失效但仍可安全析构。
    auto source_count = std::make_shared<std::atomic<std::size_t>>(0);
    {
        auto logger = ink_log::sync(
            "probe_copy_move",
            {ink_log::runtime_sink(std::make_shared<RenderedProbeSink>(source_count))},
            ink_log::SyncOptions {.pattern = ink_log::PatternPreset::minimal_pattern});
        auto copy = logger;
        auto moved = std::move(copy);
        REQUIRE(!copy.valid());
        REQUIRE(moved.valid());
        LOG_INFO(moved, "copied moved logger {}", 5);
        moved.flush();
        moved.sync();
        moved.stop();
    }
    REQUIRE(source_count->load() == 1);
}
