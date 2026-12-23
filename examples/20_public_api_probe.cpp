// Step 10 公开 API 编译探针：只包含安装后的公开头路径 <ink_log/log.hpp>。
// 同时验证旧模板 API（SyncLogger/AsyncLogger/管道）与新 Runtime/Logger API。
#include <ink_log/log.hpp>

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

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

int main()
{
    // 1) 旧模板 API：SyncLogger + AsyncLogger ManualPump + 旧管道 DSL
    auto old_sync_count = std::make_shared<std::atomic<std::size_t>>(0);
    SyncLogger<MinimalPattern, SinkList<LegacyProbeSink>, ThreadSafe::False, "probe_old_sync">
        old_sync {LegacyProbeSink {old_sync_count}};
    LOG_INFO(old_sync, "old sync {}", 1);
    old_sync.flush();

    auto old_async_count = std::make_shared<std::atomic<std::size_t>>(0);
    using OldAsync = AsyncLogger<MinimalPattern, SinkList<LegacyProbeSink>, "probe_old_async">;
    OldAsync old_async {OldAsync::ManualPumpTag {}, LegacyProbeSink {old_async_count}};
    LOG_INFO(old_async, "old async {}", 2);
    while (old_async.poll()) {}
    old_async.flush();

    auto old_pipe_count = std::make_shared<std::atomic<std::size_t>>(0);
    auto old_pipe = sync_logger<ThreadSafe::False, "probe_old_pipe">() | MinimalPattern {} |
                    LegacyProbeSink {old_pipe_count};
    LOG_INFO(old_pipe, "old pipe {}", 3);
    old_pipe.flush();

    // 2) 新公开 API：Runtime + 多 Logger + mixed(raw/rendered) Sink + ManualPump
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
        auto logger = runtime.async_logger("probe_runtime");
        LOG_INFO(logger, "public runtime {}", 4);
        logger.info("public method {}", 5);
        while (logger.poll()) {}
        logger.flush();
        logger.sync();
        runtime.stop();
    }

    // 3) 新公开工厂函数：sync() / async()
    auto sync_count = std::make_shared<std::atomic<std::size_t>>(0);
    {
        auto logger =
            ink_log::sync("probe_sync_factory",
                          {ink_log::runtime_sink(std::make_shared<RenderedProbeSink>(sync_count))},
                          ink_log::SyncOptions {.pattern =
                                                    ink_log::PatternPreset::minimal_pattern});
        LOG_INFO(logger, "public sync factory {}", 6);
        logger.flush();
        logger.sync();
        logger.stop();
    }

    auto async_count = std::make_shared<std::atomic<std::size_t>>(0);
    {
        auto logger =
            ink_log::async("probe_async_factory",
                           {ink_log::runtime_sink(std::make_shared<RawProbeSink>(async_count))},
                           options);
        LOG_INFO(logger, "public async factory {}", 7);
        while (logger.poll()) {}
        logger.flush();
        logger.sync();
        logger.stop();
    }

    const bool ok = old_sync_count->load() == 1 && old_async_count->load() == 1 &&
                    old_pipe_count->load() == 1 && raw_count->load() == 2 &&
                    line_count->load() == 2 && sync_count->load() == 1 && async_count->load() == 1;
    return ok ? 0 : 1;
}
