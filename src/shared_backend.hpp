#pragma once

// ==========================================
// 显式共享后端
//
// 动机（实测）：每个 AsyncLogger 独占一个 backend 线程。进程内 logger 增多时，
// N 个后台线程与业务线程争抢 CPU——同一份 10k 消息量，2 个 logger 生产耗时 3.8ms，
// 3 个升到 8–10ms。
//
// 本组件让多个 logger 共用一个 backend 线程。它是**显式**的：不改变
// “每 logger 一个 backend” 的默认行为，由使用者主动选择。
//
// 用法：
//   // 1. 创建共享后端（持有 Sink 与线程）
//   auto backend = ink_log::make_backend<SinkList<FileSink>>(FileSink{"/tmp/app.log"});
//
//   // 2. 基于它创建多个 logger（Pattern/名字可各不相同）
//   auto db   = ink_log::shared_logger<"db">(backend)   | MinimalPattern{};
//   auto http = ink_log::shared_logger<"http">(backend) | MinimalPattern{};
//
// 生命周期契约：
//   - backend 必须比所有使用它的 logger 活得久。
//   - logger 只持有 Core 的 weak 语义（shared_ptr 但 owns_core=false），
//     不负责停止线程，也不在析构时排空；排空由 backend.flush() 或
//     backend 析构负责。
// ==========================================

#include "async_core.hpp"
#include "common.hpp"
#include "sink_list.hpp"
#include <memory>
#include <utility>

namespace ink_log {

template <typename SinksType = DefaultSinks>
class SharedBackend
{
public:
    using Core = AsyncLoggerCore<SinksType>;

    // 默认构造：Sink 默认初始化。
    // Step 06A：共享后端初始不采集共享时间，由注入的 AsyncLogger 按 PatternRequirements
    // 通过 require_shared_time_if_needed 升级为 true（混合 Pattern 时保守采集）。
    SharedBackend() : core_(std::make_shared<Core>())
    {
        core_->set_shared_time_required(false);
        core_->start();
    }

    explicit SharedBackend(typename Core::BackendConfig config)
        : core_(std::make_shared<Core>())
    {
        core_->set_shared_time_required(false);
        core_->start(config);
    }

    // 传入 Sink 值
    template <typename... Args>
    requires (sizeof...(Args) == std::tuple_size_v<SinkTuple_t<SinksType>>) &&
             (sizeof...(Args) > 0)
    explicit SharedBackend(Args&&... args)
        : core_(std::make_shared<Core>(std::forward<Args>(args)...))
    {
        core_->set_shared_time_required(false);
        core_->start();
    }

    // Sink 值 + 配置
    template <typename... Args>
    requires (sizeof...(Args) == std::tuple_size_v<SinkTuple_t<SinksType>>) &&
             (sizeof...(Args) > 0)
    SharedBackend(typename Core::BackendConfig config, Args&&... args)
        : core_(std::make_shared<Core>(std::forward<Args>(args)...))
    {
        core_->set_shared_time_required(false);
        core_->start(config);
    }

    SharedBackend(const SharedBackend&) = delete;
    SharedBackend& operator=(const SharedBackend&) = delete;

    ~SharedBackend()
    {
        // 独占持有（没有其他 logger 引用）时才排空；Core 的析构会 stop()
        if (core_ && core_.use_count() == 1)
        {
            try
            {
                core_->flush_async();
            }
            catch (...)
            {}
        }
    }

    // 供 logger 注入
    [[nodiscard]] std::shared_ptr<Core> core() const noexcept { return core_; }

    /// 排空所有已提交消息并刷新 Sink
    void flush()
    {
        if (!core_) { return; }

        if (core_->is_manual_pump())
        {
            while (core_->poll()) {}
            core_->flush_sinks_now();
            return;
        }
        core_->flush_async();
    }

    /// 手动驱动模式下消费当前可见消息
    bool poll()
    {
        if (!core_) { return false; }
        return core_->poll();
    }

private:
    std::shared_ptr<Core> core_;
};

template <typename SinksType = DefaultSinks, typename... Args>
[[nodiscard]] SharedBackend<SinksType> make_backend(Args&&... args)
{
    return SharedBackend<SinksType> {std::forward<Args>(args)...};
}

} // namespace ink_log
