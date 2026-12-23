#pragma once

#include "async_logger.hpp"
#include "common.hpp"
#include "console_sink.hpp"
#include "format.hpp"
#include "logger_base.hpp"
#include "sink_list.hpp"
#include "source_location.hpp"
#include "sync_logger.hpp"
#include <memory>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
// ==========================================
// 管道式构建 DSL
//
// 用法：
//   auto logger = sync_logger()                       // 引擎选择（默认 ThreadSafe::True）
//       | DefaultPattern{}                            // 可省略，默认 DefaultPattern
//       | MinLevel{LogLevel::info}                    // 可省略，默认 info；格式化前检查
//       | Filter{[](RecordInfo const& r) { ... }}     // 0..n 个，格式化前执行
//       | ConsoleSink{}                               // 0..n 个，可省略，默认 ConsoleSink
//       | FileSink{"/tmp/app.log"};
//
//   auto alog = async_logger<"db", 512 * 1024>() | FullPattern{} | FileSink{"/tmp/db.log"};
//   logger.info("hello {}", "world");                 // 无宏接口
//   LOG_INFO(logger, "hello {}", "world");            // 宏接口（一宏两用，见下）
//
// 语义：
//   - `|` 是配置组合（构建器），不是运行时事件流：
//     Pattern/Sink 按类型累积（Sink 多路扇出），MinLevel/Filter 累积运行时状态
//     （与位置无关，作用于整个 logger）
//   - 管道惰性物化：首次日志调用时才构造具体 SyncLogger/AsyncLogger 引擎，
//     保证 async 管道 `| sink1 | sink2` 的中间类型不启动多余的后端线程
//   - 引擎完整保留零分配/延迟格式化/编译期 Pattern 等性能架构
//
// 与 pipeline_log.cpp（Source|Transform|Sink 事件流）的取舍：
//   LoggerSource{} -> sync_logger()/async_logger()（引擎选择）
//   TimeHeader{}   -> Pattern 的 Time 字段（时间是格式化关注点，且有秒级缓存）
//   LevelFilter{}  -> MinLevel{}（在格式化之前检查，被过滤的日志不付格式化代价）
//   CoutSink{}     -> 现有 Sink 体系（多 sink 扇出由 `| sink | sink` 表达）
// ==========================================

// Pattern 类型识别（Pattern<Fields...> 的任何实例化，含 MinimalPattern 等别名）
template <typename T>
struct is_pattern_type : std::false_type
{};
template <typename... Fields>
struct is_pattern_type<Pattern<Fields...>> : std::true_type
{};
template <typename T>
concept PatternType = is_pattern_type<std::remove_cvref_t<T>>::value;

// 引擎配置标签：携带编译期引擎参数
template <ThreadSafe ThreadSafety_, StringLiteral Name_>
struct SyncEngineConfig
{
    static constexpr bool is_async = false;
    static constexpr ThreadSafe thread_safety = ThreadSafety_;
    static constexpr StringLiteral name = Name_;
};

template <StringLiteral Name_,
          std::size_t Capacity_,
          QueueFullPolicy FullPolicy_ = QueueFullPolicy::Drop,
          bool ManualPump_ = false>
struct AsyncEngineConfig
{
    static constexpr bool is_async = true;
    static constexpr StringLiteral name = Name_;
    static constexpr std::size_t capacity = Capacity_;
    static constexpr QueueFullPolicy full_policy = FullPolicy_;
    static constexpr bool manual_pump = ManualPump_;
};

// 引擎配置是否启用手动驱动（同步引擎恒为 false）
template <typename Config>
inline constexpr bool is_manual_pump_config_v = false;

template <StringLiteral N, std::size_t C, QueueFullPolicy FP, bool MP>
inline constexpr bool is_manual_pump_config_v<AsyncEngineConfig<N, C, FP, MP>> = MP;

// 物化引擎类型计算（应用缺省 Pattern/Sink）
template <typename Config, typename PatternT, typename... Sinks>
struct EngineTypeOf;

template <ThreadSafe TS, StringLiteral N, typename PatternT, typename... Sinks>
struct EngineTypeOf<SyncEngineConfig<TS, N>, PatternT, Sinks...>
{
    using PatternResult =
        std::conditional_t<std::is_same_v<PatternT, void>, DefaultPattern, PatternT>;
    using SinkListResult =
        std::conditional_t<sizeof...(Sinks) == 0, SinkList<ConsoleSink>, SinkList<Sinks...>>;
    using type = SyncLogger<PatternResult, SinkListResult, TS, N>;
};

template <StringLiteral N, std::size_t C, QueueFullPolicy FP, bool MP, typename PatternT,
          typename... Sinks>
struct EngineTypeOf<AsyncEngineConfig<N, C, FP, MP>, PatternT, Sinks...>
{
    using PatternResult =
        std::conditional_t<std::is_same_v<PatternT, void>, DefaultPattern, PatternT>;
    using SinkListResult =
        std::conditional_t<sizeof...(Sinks) == 0, SinkList<ConsoleSink>, SinkList<Sinks...>>;
    using type = AsyncLogger<PatternResult, SinkListResult, N, C, FP>;
};

template <typename EngineConfig, typename PatternT, typename... Sinks>
class LoggerPipe : public Logger
{
public:
    using Engine = typename EngineTypeOf<EngineConfig, PatternT, Sinks...>::type;
    static constexpr bool is_async_engine = EngineConfig::is_async;

    LoggerPipe() = default;

    // 允许不同模板参数的 LoggerPipe 之间访问私有成员（管道重组构造）
    template <typename, typename, typename...>
    friend class LoggerPipe;

    LoggerPipe(const LoggerPipe&) = delete;
    LoggerPipe& operator=(const LoggerPipe&) = delete;

    // 自定义移动：默认移动会让源对象的 optional 仍处于 engaged 状态，
    // 而其中 AsyncLogger 的 Core 已被移空；源对象析构时的 flush 会解引用空指针。
    // 这里显式 reset 源 engine_，保证移动后源对象处于可安全析构的空状态。
    LoggerPipe(LoggerPipe&& other) noexcept
        : sinks_(std::move(other.sinks_)),
          min_level_(other.min_level_),
          flush_on_(other.flush_on_),
          flush_every_(other.flush_every_),
          filters_(std::move(other.filters_)),
          error_handler_(std::move(other.error_handler_)),
          once_flag_(std::move(other.once_flag_)),
          engine_(std::move(other.engine_))
    { other.engine_.reset(); }

    LoggerPipe& operator=(LoggerPipe&& other) noexcept
    {
        if (this != &other)
        {
            flush_noexcept(); // 被覆盖前先排空自身
            sinks_ = std::move(other.sinks_);
            min_level_ = other.min_level_;
            flush_on_ = other.flush_on_;
            flush_every_ = other.flush_every_;
            filters_ = std::move(other.filters_);
            error_handler_ = std::move(other.error_handler_);
            once_flag_ = std::move(other.once_flag_);
            engine_ = std::move(other.engine_);
            other.engine_.reset();
        }
        return *this;
    }

    // 析构时排空：异步引擎的后端线程可能晚于调用方的 sink 状态销毁，
    // 在管道离开作用域时主动 flush，保证已提交消息在 sink 仍然有效时写入。
    ~LoggerPipe() { flush_noexcept(); }

    // 引擎配置变更：ManualPump 等节点会改变 EngineConfig，需要跨配置移动
    template <typename OtherConfig>
    requires (!std::same_as<OtherConfig, EngineConfig>)
    LoggerPipe(LoggerPipe<OtherConfig, PatternT, Sinks...>&& other) noexcept
        : sinks_(std::move(other.sinks_)),
          min_level_(other.min_level_),
          flush_on_(other.flush_on_),
          flush_every_(other.flush_every_),
          filters_(std::move(other.filters_)),
          error_handler_(std::move(other.error_handler_)),
          once_flag_(std::move(other.once_flag_)),
          engine_(std::move(other.engine_))
    { other.engine_.reset(); }

    // Pattern 设置：从 Pattern 为 void 的管道移动（Sink 与运行时状态随之带过去）
    template <typename OtherPattern>
    requires (!std::same_as<OtherPattern, PatternT>)
    LoggerPipe(LoggerPipe<EngineConfig, OtherPattern, Sinks...>&& other) noexcept
        : sinks_(std::move(other.sinks_)),
          min_level_(other.min_level_),
          flush_on_(other.flush_on_),
          flush_every_(other.flush_every_),
          filters_(std::move(other.filters_)),
          error_handler_(std::move(other.error_handler_))
    {}

    // Sink 追加：从 Sink 少一个的管道移动 + 新 Sink
    template <typename... OtherSinks, typename NewSink>
    LoggerPipe(LoggerPipe<EngineConfig, PatternT, OtherSinks...>&& other, NewSink&& sink)
        : sinks_(std::tuple_cat(std::move(other.sinks_),
                                std::tuple<std::decay_t<NewSink>>(std::forward<NewSink>(sink)))),
          min_level_(other.min_level_),
          flush_on_(other.flush_on_),
          flush_every_(other.flush_every_),
          filters_(std::move(other.filters_)),
          error_handler_(std::move(other.error_handler_))
    {}

    // ===== 管道组合（仅右值：管道以链式临时对象构建）=====

    // | Pattern：设置 Pattern（缺省为 DefaultPattern，但只能设置一次）
    template <PatternType Pat>
    requires std::same_as<PatternT, void>
    auto operator|(Pat) &&
    { return LoggerPipe<EngineConfig, Pat, Sinks...>(std::move(*this)); }

    template <PatternType Pat>
    requires (!std::same_as<PatternT, void>)
    auto operator|(Pat) && = delete; // 编译错误：一条管道只能有一个 Pattern

    // | Sink：追加输出目标（多路扇出）
    template <Sink SinkT>
    auto operator|(SinkT&& sink) &&
    {
        return LoggerPipe<EngineConfig, PatternT, Sinks..., std::decay_t<SinkT>>(
            std::move(*this),
            std::forward<SinkT>(sink));
    }

    // | MinLevel：设置最低级别（就地修改，返回同一管道）
    auto operator|(MinLevel ml) &&
    {
        min_level_ = ml.level;
        return std::move(*this);
    }

    // | Filter：追加过滤谓词（就地修改，返回同一管道）
    auto operator|(Filter f) &&
    {
        filters_.push_back(std::move(f.predicate));
        return std::move(*this);
    }

    // | ManualPump：切换为手动驱动（仅异步引擎；返回新的管道类型）
    // 用法：async_logger<"app">() | ManualPump{} | MinimalPattern{} | sink;
    auto operator|(ManualPump) &&
    {
        static_assert(is_async_engine, "ManualPump 只对 async_logger 有意义");
        auto next = LoggerPipe<AsyncEngineConfig<EngineConfig::name,
                                                 EngineConfig::capacity,
                                                 EngineConfig::full_policy,
                                                 true>,
                               PatternT,
                               Sinks...>(std::move(*this));
        return next;
    }

    // | FlushOn：达到该级别的日志写入后立即 flush（就地修改）
    auto operator|(FlushOn f) &&
    {
        flush_on_ = f.threshold;
        if (engine_) { engine_->set_flush_on(flush_on_); }
        return std::move(*this);
    }

    // | FlushEvery：每写满 N 条 flush 一次（就地修改）
    auto operator|(FlushEvery f) &&
    {
        flush_every_ = f.count;
        if (engine_) { engine_->set_flush_every(flush_every_); }
        return std::move(*this);
    }

    // ===== 无宏接口（Logger CRTP 基类转发）=====
    template <LogLevel Level, typename... Args>
    void log_impl(std::source_location loc, std::string_view fmt, Args&&... args)
    {
        ensure_materialized();
        engine().template log_impl<Level>(loc, fmt, std::forward<Args>(args)...);
    }

    // ===== 宏接口入口（统一宏 log_dispatch 转发到引擎）=====
    template <LogLevel Level, typename... Args>
    void impl(SourceLocData loc_data, Args&&... args)
    {
        ensure_materialized();
        engine().template impl<Level>(loc_data, std::forward<Args>(args)...);
    }

    // 同步引擎的非拥有消息视图入口；仅同步引擎提供，调用方以类型检测决定是否使用
    template <LogLevel Level>
    void impl_view(SourceLocData loc_data, std::string_view msg)
    {
        ensure_materialized();
        engine().template impl_view<Level>(loc_data, msg);
    }

    // ===== 级别 + 过滤链检查（供 log_dispatch 在调用点格式化之前调用）=====
    template <LogLevel Level>
    bool should_log(std::string_view fmt, SourceLocData loc_data)
    {
        ensure_materialized();
        return engine().template should_log<Level>(fmt, loc_data);
    }

    /// 设置最低日志级别（物化前后均可调用）
    void set_level(LogLevel lvl)
    {
        min_level_ = lvl;
        if (engine_) { engine_->set_level(lvl); }
    }

    /// 设置自动刷新阈值（物化前后均可调用）
    void set_flush_on(std::optional<LogLevel> threshold)
    {
        flush_on_ = threshold;
        if (engine_) { engine_->set_flush_on(threshold); }
    }

    /// 设置按条数刷新（物化前后均可调用）
    void set_flush_every(std::size_t count)
    {
        flush_every_ = count;
        if (engine_) { engine_->set_flush_every(count); }
    }

    /// 设置错误处理回调（物化前后均可调用）
    void set_error_handler(ErrorHandler handler)
    {
        error_handler_ = handler;
        if (engine_) { engine_->set_error_handler(error_handler_); }
    }

    /// 刷新（异步引擎：阻塞等待后端消费完积压消息并刷新 Sink）
    void flush()
    {
        if (engine_) { engine_->flush(); }
    }

    /// 手动驱动模式下消费当前可见消息；后台模式返回 false
    bool poll()
    {
        if (!engine_) { return false; }
        return engine_->poll();
    }

private:
    // 析构路径专用：日志 I/O 失败不能从 noexcept 析构函数中传播出去。
    void flush_noexcept() noexcept
    {
        try { flush(); }
        catch (...) {}
    }

public:
    void ensure_materialized()
    {
        std::call_once(*once_flag_,
                       [this]()
                       {
                           constexpr bool manual = is_manual_pump_config_v<EngineConfig>;
                           if constexpr (manual)
                           {
                               if constexpr (sizeof...(Sinks) == 0)
                               {
                                   engine_.emplace(typename Engine::ManualPumpTag {});
                               }
                               else
                               {
                                   std::apply(
                                       [this](auto&&... s)
                                       {
                                           engine_.emplace(typename Engine::ManualPumpTag {},
                                                           std::move(s)...);
                                       },
                                       std::move(sinks_));
                               }
                           }
                           else if constexpr (sizeof...(Sinks) == 0)
                           {
                               engine_.emplace(); // 缺省 ConsoleSink（引擎默认构造）
                           }
                           else
                           {
                               std::apply([this](auto&&... s) { engine_.emplace(std::move(s)...); },
                                          std::move(sinks_));
                           }
                           engine_->set_level(min_level_);
                           if (flush_on_) { engine_->set_flush_on(flush_on_); }
                           if (flush_every_ != 0) { engine_->set_flush_every(flush_every_); }
                           if (!filters_.empty()) { engine_->set_filters(std::move(filters_)); }
                           if (error_handler_) { engine_->set_error_handler(error_handler_); }
                       });
    }

    Engine& engine() noexcept { return *engine_; }

    std::tuple<Sinks...> sinks_ {};
    LogLevel min_level_ = LogLevel::info;
    std::optional<LogLevel> flush_on_;
    std::size_t flush_every_ = 0;
    std::vector<FilterFn> filters_;
    ErrorHandler error_handler_;
    std::shared_ptr<std::once_flag> once_flag_ = std::make_shared<std::once_flag>();
    std::optional<Engine> engine_;
};

// 管道头部工厂（零命名空间；裸 sync() 与 POSIX <unistd.h> 的 void sync(void) 冲突，故用全名）
//
//   sync_logger()                                默认：ThreadSafe::True，名 "default"
//   sync_logger<ThreadSafe::False, "app">()      单线程 + 名字
//   async_logger()                               默认：256KB 缓冲，名 "default"
//   async_logger<"app", 512 * 1024>()            名字 + 缓冲区容量
template <ThreadSafe ThreadSafety = ThreadSafe::True, StringLiteral Name = "default">
auto sync_logger()
{ return LoggerPipe<SyncEngineConfig<ThreadSafety, Name>, void> {}; }

//   async_logger<"app", 512*1024, QueueFullPolicy::Block>()   队列满时等待而非丢弃
//
template <StringLiteral Name = "default",
          std::size_t BufferCapacity = 256 * 1024,
          QueueFullPolicy FullPolicy = QueueFullPolicy::Drop>
auto async_logger()
{ return LoggerPipe<AsyncEngineConfig<Name, BufferCapacity, FullPolicy>, void> {}; }
