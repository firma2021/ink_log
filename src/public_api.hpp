#pragma once

#ifndef INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE
    #define INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE 1
#endif

// ==========================================
// Step 07A：公开 Runtime / Logger / Sink 配置入口
//
// 设计约束：
// - 复用 AsyncLoggerCore/SyncLogger/AsyncLogger/SPSC/flush/stop 与 RuntimeSinkAdapter；
// - Runtime 拥有 Backend、Sink 与不可变 DispatchPlan，Logger 是轻量共享句柄；
// - 运行中不支持增删 Sink；配置对象为拥有型值类型；
// - 旧 sync_logger<> / async_logger<> / LoggerPipe / FormattedMsg 路径保持不变。
// ==========================================

#include "async_format.hpp"
#include "async_logger.hpp"
#include "common.hpp"
#include "console_sink.hpp"
#include "dispatch_plan.hpp"
#include "file_sink.hpp"
#include "format.hpp"
#include "json_sink.hpp"
#include "logger_base.hpp"
#include "macros.hpp"
#include "raw_pattern.hpp"
#include "rotating_file_sink.hpp"
#include "sink_list.hpp"
#include "source_location.hpp"
#include "sync_logger.hpp"
#include "time.hpp"
#include <atomic>
#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <format>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#if defined(__GNUC__) || defined(__clang__)
    #define INK_LOG_PUBLIC_ALWAYS_INLINE __attribute__((always_inline))
    #define INK_LOG_PUBLIC_NOINLINE __attribute__((noinline))
#else
    #define INK_LOG_PUBLIC_ALWAYS_INLINE
    #define INK_LOG_PUBLIC_NOINLINE
#endif

namespace ink_log
{

using RuntimeSink = ::RuntimeSink;
using JsonMetadataMode = ::JsonMetadataMode;

enum class Overflow
{
    drop,
    block,
};

enum class Polling
{
    balanced,
    low_latency,
    power_saving,
};

enum class PatternPreset
{
    default_pattern,
    minimal_pattern,
};

struct SyncOptions
{
    LogLevel level = LogLevel::info;
    PatternPreset pattern = PatternPreset::default_pattern;
};

struct AsyncOptions
{
    std::size_t queue_capacity = 256 * 1024;
    Overflow overflow = Overflow::drop;
    Polling polling = Polling::balanced;
    LogLevel level = LogLevel::info;
    PatternPreset pattern = PatternPreset::default_pattern;
    bool manual_pump = false;
};

using RuntimeOptions = AsyncOptions;

// Sink 配置是拥有型值类型：
// - 复制共享同一底层 Sink 实例（不复制 Sink 对象、不引用临时对象）；
// - 移动后源配置为空（empty()==true），空配置不能用于 Runtime 绑定；
// - 同一个 RuntimeSink 实例在配置阶段至多绑定一个 Runtime（跨 Runtime 绑定抛 LogError），
//   从而避免非线程安全自定义 Sink 被多个后端隐式并发调用。
class SinkConfig
{
public:
    explicit SinkConfig(std::shared_ptr<::RuntimeSink> sink) : sink_(std::move(sink))
    {
        if (!sink_) { throw LogError {"SinkConfig: sink must not be null"}; }
    }

    SinkConfig(const SinkConfig&) = default;
    SinkConfig& operator=(const SinkConfig&) = default;
    SinkConfig(SinkConfig&&) noexcept = default;
    SinkConfig& operator=(SinkConfig&&) noexcept = default;

    [[nodiscard]] const std::shared_ptr<::RuntimeSink>& sink() const noexcept { return sink_; }
    [[nodiscard]] bool empty() const noexcept { return sink_ == nullptr; }
    explicit operator bool() const noexcept { return !empty(); }

private:
    std::shared_ptr<::RuntimeSink> sink_;
};

} // namespace ink_log

namespace ink_log::detail
{

// 运行时 Sink 集合与不可变计划；公开 RuntimeState 同时持有它和引擎。
struct PublicDispatchState
{
    std::vector<std::shared_ptr<::RuntimeSink>> sinks;
    DispatchPlan plan {};
    bool configured = false;

    PublicDispatchState() = default;
    PublicDispatchState(const PublicDispatchState&) = delete;
    PublicDispatchState& operator=(const PublicDispatchState&) = delete;
    PublicDispatchState(PublicDispatchState&&) = delete;
    PublicDispatchState& operator=(PublicDispatchState&&) = delete;

    ~PublicDispatchState() = default;

    // 配置阶段一次性事务：
    // 1) 校验空配置/同 Runtime 重复 Sink；
    // 2) 每个 RuntimeSink 以单次 atomic CAS 声明独占绑定（失败则全部回滚）；
    // 3) requirements() 仅在此处由 make_dispatch_plan 调用一次；
    // 4) 任一失败都不留下 plan/绑定/线程。
    void configure(PatternPreset preset, std::vector<SinkConfig> configs)
    {
        if (configured)
        {
            throw LogError {"Runtime: dispatch plan is immutable and already configured"};
        }
        std::vector<std::shared_ptr<::RuntimeSink>> new_sinks;
        std::vector<::RuntimeSink*> ptrs;
        std::vector<::RuntimeSink*> claimed;
        new_sinks.reserve(configs.size());
        ptrs.reserve(configs.size());
        try
        {
            for (auto& cfg : configs)
            {
                const auto& holder = cfg.sink();
                if (!holder) { throw LogError {"Runtime: SinkConfig is empty (moved-from)"}; }
                for (const auto& existing : new_sinks)
                {
                    if (existing.get() == holder.get())
                    {
                        throw LogError {
                            "Runtime: duplicate RuntimeSink instance in the same Runtime"};
                    }
                }
                auto* raw = holder.get();
                if (!raw->claim_owner(this))
                {
                    if (raw->owned_by(this))
                    {
                        throw LogError {
                            "Runtime: duplicate RuntimeSink instance in the same Runtime"};
                    }
                    throw LogError {
                        "Runtime: RuntimeSink instance is already bound to another Runtime"};
                }
                claimed.push_back(raw);
                new_sinks.push_back(holder);
                ptrs.push_back(raw);
            }
            DispatchPlan new_plan;
            if (preset == PatternPreset::minimal_pattern)
            {
                new_plan = make_dispatch_plan<MinimalPattern>(ptrs);
            }
            else
            {
                new_plan = make_dispatch_plan<DefaultPattern>(ptrs);
            }
            plan = std::move(new_plan);
            sinks = std::move(new_sinks);
            configured = true;
            claimed.clear();
        }
        catch (...)
        {
            for (auto* raw : claimed) { raw->release_owner(this); }
            throw;
        }
    }

    // 仅在 RuntimeState 构造失败（engine 启动/分配异常）时回滚；正常 RuntimeState 销毁
    // 不解除 RuntimeSink 的归属关系，保证同一 Sink 实例终身只归属一个 Runtime。
    void release_all_bindings() noexcept
    {
        for (auto& sink : sinks)
        {
            if (sink) { sink->release_owner(this); }
        }
        sinks.clear();
        plan = DispatchPlan {};
        configured = false;
    }
};

// 引擎的固定桥接 Sink：编译期 SinkList 仍走既有引擎，桥接内部按不可变计划
// 调用公开/旧 RuntimeSink；raw 与 rendered 分成两个桥接入口共享同一计划。
template <bool WithProducerMeta>
struct PublicRawBridge
{
    PublicDispatchState* state = nullptr;

    void write_record(const LogRecordView& record, const ErrorHandler& handler)
    {
        if (state != nullptr && state->plan.runtime_flags.has_raw_sinks)
        {
            dispatch_runtime_plan_raw(state->plan, record, handler);
        }
    }

    // 保持旧 Sink 概念兼容（实际路径优先调用 write_record）。
    void write(const FormattedMsg&, const ErrorHandler&) {}
    void flush(const ErrorHandler&) noexcept {}
    void sync(const ErrorHandler&) noexcept {}
};

template <bool WithProducerMeta>
struct PublicLineBridge
{
    PublicDispatchState* state = nullptr;

    void write_line(const RenderedLine& line, const ErrorHandler& handler)
    {
        if (state != nullptr && state->plan.runtime_flags.has_rendered_sinks)
        {
            dispatch_runtime_plan_rendered(state->plan, line, handler);
        }
    }

    void write(const FormattedMsg& msg, const ErrorHandler& handler)
    { write_line(make_rendered_line(msg), handler); }

    // 保持 raw-only/rendered-only/mixed 在 24 变体旧路径下的 flush/sync 调用语义：
    // 仅存在 rendered Sink 的旧组合通过 PublicLineBridge 调用计划 flush/sync；
    // Universal 混合桥接中的 raw-only plan 不额外触发 Sink flush/sync。
    void flush(const ErrorHandler& handler) noexcept
    {
        if (state != nullptr && state->plan.runtime_flags.has_rendered_sinks)
        {
            flush_runtime_plan(state->plan, handler);
        }
    }

    void sync(const ErrorHandler& handler) noexcept
    {
        if (state != nullptr && state->plan.runtime_flags.has_rendered_sinks)
        {
            sync_runtime_plan(state->plan, handler);
        }
    }
};

// 拥有型旧 Sink 适配器：把旧 Sink concept 接到 RuntimeSink 虚接口。
template <typename SinkType>
class OwningRuntimeSink final : public ::RuntimeSink
{
public:
    template <typename... Args>
    explicit OwningRuntimeSink(Args&&... args) : sink_(std::forward<Args>(args)...), adapter_(sink_)
    {}

    [[nodiscard]] SinkRequirements requirements() const noexcept override
    { return adapter_.requirements(); }

    void write_record(const LogRecordView& record, const ErrorHandler& handler) noexcept override
    { adapter_.write_record(record, handler); }

    void write_line(const RenderedLine& line, const ErrorHandler& handler) noexcept override
    { adapter_.write_line(line, handler); }

    void flush(const ErrorHandler& handler) noexcept override { adapter_.flush(handler); }
    void sync(const ErrorHandler& handler) noexcept override { adapter_.sync(handler); }

private:
    SinkType sink_;
    RuntimeSinkAdapter<SinkType> adapter_;
};

template <typename SinkType, typename... Args>
std::shared_ptr<::RuntimeSink> make_owned_legacy_sink(Args&&... args)
{ return std::make_shared<OwningRuntimeSink<SinkType>>(std::forward<Args>(args)...); }

} // namespace ink_log::detail

// 公开桥接 Sink 的编译期需求：只用单一 SinkRequirementsTrait 来源决定生产者帧布局。
template <>
struct SinkRequirementsTrait<ink_log::detail::PublicRawBridge<false>>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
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
};

template <>
struct SinkRequirementsTrait<ink_log::detail::PublicRawBridge<true>>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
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
};

template <>
struct SinkRequirementsTrait<ink_log::detail::PublicLineBridge<false>>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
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
};

template <>
struct SinkRequirementsTrait<ink_log::detail::PublicLineBridge<true>>
{
    static constexpr bool known = true;
    static constexpr SinkRequirements value = SinkRequirements {
        .fields = 0,
        .mode = SinkMode::rendered_text,
        .time_source = TimeSource::none,
        .needs_producer_event_time = true,
        .needs_producer_thread = true,
        .needs_multiline_metadata = true,
        .adds_color = false,
        .min_level = LogLevel::trace,
        .known = true,
    };
};

namespace ink_log
{

// ===== Sink 工厂 =====
inline SinkConfig console(ConsoleSink::ColorMode mode = ConsoleSink::ColorMode::Auto,
                          ConsoleSink::ColorStyle style = ConsoleSink::ColorStyle::HeaderOnly)
{ return SinkConfig {detail::make_owned_legacy_sink<ConsoleSink>(mode, style)}; }

inline SinkConfig file(const char* path, FileSink::Mode mode = FileSink::Mode::Append)
{ return SinkConfig {detail::make_owned_legacy_sink<FileSink>(path, mode)}; }

inline SinkConfig file(const std::filesystem::path& path,
                       FileSink::Mode mode = FileSink::Mode::Append)
{ return SinkConfig {detail::make_owned_legacy_sink<FileSink>(path, mode)}; }

inline SinkConfig file(const std::string& path, FileSink::Mode mode = FileSink::Mode::Append)
{ return file(path.c_str(), mode); }

inline SinkConfig rotating_file(const char* path,
                                RotatingFileSink::Config config = RotatingFileSink::Config {})
{ return SinkConfig {detail::make_owned_legacy_sink<RotatingFileSink>(path, config)}; }

inline SinkConfig rotating_file(const std::filesystem::path& path,
                                RotatingFileSink::Config config = RotatingFileSink::Config {})
{ return SinkConfig {detail::make_owned_legacy_sink<RotatingFileSink>(path, config)}; }

inline SinkConfig json(const char* path, JsonSink::Mode mode = JsonSink::Mode::Append)
{ return SinkConfig {detail::make_owned_legacy_sink<JsonSink>(path, mode)}; }

inline SinkConfig json_event(const char* path,
                             JsonEventSink::Mode mode = JsonEventSink::Mode::Append)
{ return SinkConfig {detail::make_owned_legacy_sink<JsonEventSink>(path, mode)}; }

// 旧 Sink concept 通过 RuntimeSinkAdapter 接入公开 API。
template <typename SinkType>
requires Sink<std::decay_t<SinkType>>
SinkConfig sink(SinkType&& legacy_sink)
{
    using SinkT = std::decay_t<SinkType>;
    return SinkConfig {detail::make_owned_legacy_sink<SinkT>(std::forward<SinkType>(legacy_sink))};
}

// 自定义 RuntimeSink 直接接入并共享所有权。
template <typename SinkType>
requires std::derived_from<SinkType, ::RuntimeSink>
SinkConfig runtime_sink(std::shared_ptr<SinkType> sink)
{ return SinkConfig {std::static_pointer_cast<::RuntimeSink>(std::move(sink))}; }

} // namespace ink_log

namespace ink_log::detail
{

enum class PublicSinkCombo
{
    raw_only,
    rendered_only,
    mixed,
};

using RawPlainRuntimeSinks = SinkList<PublicRawBridge<false>>;
using RawMetaRuntimeSinks = SinkList<PublicRawBridge<true>>;
using RenderedPlainRuntimeSinks = SinkList<PublicLineBridge<false>>;
using RenderedMetaRuntimeSinks = SinkList<PublicLineBridge<true>>;
using MixedPlainRuntimeSinks = SinkList<PublicRawBridge<false>, PublicLineBridge<false>>;
using MixedMetaRuntimeSinks = SinkList<PublicRawBridge<true>, PublicLineBridge<false>>;

#if INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE
// Universal Public Bridge：所有公开 Sink 组合共用 mixed(raw+rendered) 桥接集，
// 实际 raw/rendered/raw-only skip 由配置期 DispatchPlan 的不可变 RuntimeDispatchFlags 决定。
template <PublicSinkCombo Combo, bool WithMeta>
struct PublicSinksFor
{
    using type = std::conditional_t<WithMeta, MixedMetaRuntimeSinks, MixedPlainRuntimeSinks>;
};
#else
template <PublicSinkCombo Combo, bool WithMeta>
struct PublicSinksFor;

template <>
struct PublicSinksFor<PublicSinkCombo::raw_only, false>
{
    using type = RawPlainRuntimeSinks;
};
template <>
struct PublicSinksFor<PublicSinkCombo::raw_only, true>
{
    using type = RawMetaRuntimeSinks;
};
template <>
struct PublicSinksFor<PublicSinkCombo::rendered_only, false>
{
    using type = RenderedPlainRuntimeSinks;
};
template <>
struct PublicSinksFor<PublicSinkCombo::rendered_only, true>
{
    using type = RenderedMetaRuntimeSinks;
};
template <>
struct PublicSinksFor<PublicSinkCombo::mixed, false>
{
    using type = MixedPlainRuntimeSinks;
};
template <>
struct PublicSinksFor<PublicSinkCombo::mixed, true>
{
    using type = MixedMetaRuntimeSinks;
};
#endif

} // namespace ink_log::detail

#if INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE
// Universal 引擎从已配置完成的不可变 DispatchPlan 初始化运行时标志；
// 热路径不查询 requirements()、不遍历 Sink 列表判断组合。
template <>
struct SinkListRuntimePlanAware<ink_log::detail::MixedPlainRuntimeSinks> : std::true_type
{
    static RuntimeDispatchFlags flags_from_sinks(
        const SinkTuple_t<ink_log::detail::MixedPlainRuntimeSinks>& sinks) noexcept
    {
        const auto* state = std::get<0>(sinks).state;
        return state != nullptr ? state->plan.runtime_flags : RuntimeDispatchFlags {};
    }
};

template <>
struct SinkListRuntimePlanAware<ink_log::detail::MixedMetaRuntimeSinks> : std::true_type
{
    static RuntimeDispatchFlags flags_from_sinks(
        const SinkTuple_t<ink_log::detail::MixedMetaRuntimeSinks>& sinks) noexcept
    {
        const auto* state = std::get<0>(sinks).state;
        return state != nullptr ? state->plan.runtime_flags : RuntimeDispatchFlags {};
    }
};
#endif

namespace ink_log::detail
{

template <typename SinkListType>
struct BridgeArgsFor;
template <typename... BridgeTypes>
struct BridgeArgsFor<SinkList<BridgeTypes...>>
{
    static std::tuple<BridgeTypes...> make(PublicDispatchState* dispatch)
    { return std::tuple<BridgeTypes...> {BridgeTypes {dispatch}...}; }
};

template <typename PatternType, bool WithMeta, PublicSinkCombo Combo>
using AsyncPublicEngine = AsyncLogger<PatternType,
                                      typename PublicSinksFor<Combo, WithMeta>::type,
                                      "runtime",
                                      256 * 1024,
                                      QueueFullPolicy::Drop,
                                      true>;

template <typename PatternType, bool WithMeta, PublicSinkCombo Combo>
using SyncPublicEngine = SyncLogger<PatternType,
                                    typename PublicSinksFor<Combo, WithMeta>::type,
                                    ThreadSafe::True,
                                    "runtime">;

template <bool WithMeta>
using PublicRawBridgeT = PublicRawBridge<WithMeta>;
using PublicLineBridgeT = PublicLineBridge<false>;

template <typename EngineType>
using EnginePtr = std::unique_ptr<EngineType>;

#if INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE
// 24 -> 8：仅保留 Pattern(Default/Minimal) × sync/async × producer metadata on/off。
// Sink 组合由 DispatchPlan 的不可变 RuntimeDispatchFlags 决定，不再实例化引擎组合。
using EngineVariant = std::variant<
    EnginePtr<AsyncPublicEngine<DefaultPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<AsyncPublicEngine<DefaultPattern, true, PublicSinkCombo::mixed>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, true, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, true, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, true, PublicSinkCombo::mixed>>>;

static_assert(std::variant_size_v<EngineVariant> == 8);
#else
using EngineVariant = std::variant<
    EnginePtr<AsyncPublicEngine<DefaultPattern, false, PublicSinkCombo::raw_only>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, false, PublicSinkCombo::raw_only>>,
    EnginePtr<AsyncPublicEngine<DefaultPattern, true, PublicSinkCombo::raw_only>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, true, PublicSinkCombo::raw_only>>,
    EnginePtr<AsyncPublicEngine<DefaultPattern, false, PublicSinkCombo::rendered_only>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, false, PublicSinkCombo::rendered_only>>,
    EnginePtr<AsyncPublicEngine<DefaultPattern, true, PublicSinkCombo::rendered_only>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, true, PublicSinkCombo::rendered_only>>,
    EnginePtr<AsyncPublicEngine<DefaultPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<AsyncPublicEngine<DefaultPattern, true, PublicSinkCombo::mixed>>,
    EnginePtr<AsyncPublicEngine<MinimalPattern, true, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, false, PublicSinkCombo::raw_only>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, false, PublicSinkCombo::raw_only>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, true, PublicSinkCombo::raw_only>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, true, PublicSinkCombo::raw_only>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, false, PublicSinkCombo::rendered_only>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, false, PublicSinkCombo::rendered_only>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, true, PublicSinkCombo::rendered_only>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, true, PublicSinkCombo::rendered_only>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, false, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<DefaultPattern, true, PublicSinkCombo::mixed>>,
    EnginePtr<SyncPublicEngine<MinimalPattern, true, PublicSinkCombo::mixed>>>;

static_assert(std::variant_size_v<EngineVariant> == 24);
#endif
static_assert(!SinkListRequirementsTrait<RawPlainRuntimeSinks>::value.needs_rendered_text);
static_assert(SinkListRequirementsTrait<RawPlainRuntimeSinks>::value.needs_raw_record);
static_assert(SinkListRequirementsTrait<RenderedPlainRuntimeSinks>::value.needs_rendered_text);
static_assert(!SinkListRequirementsTrait<RenderedPlainRuntimeSinks>::value.needs_raw_record);
static_assert(SinkListRequirementsTrait<MixedPlainRuntimeSinks>::value.needs_rendered_text);
static_assert(SinkListRequirementsTrait<MixedPlainRuntimeSinks>::value.needs_raw_record);
static_assert(!SinkListProducerMetadataTrait<RawPlainRuntimeSinks>::needs_any_metadata);
static_assert(SinkListProducerMetadataTrait<RawMetaRuntimeSinks>::needs_event_time);
static_assert(SinkListProducerMetadataTrait<RawMetaRuntimeSinks>::needs_producer_thread);
static_assert(!SinkListProducerMetadataTrait<RenderedPlainRuntimeSinks>::needs_any_metadata);
static_assert(SinkListProducerMetadataTrait<RenderedMetaRuntimeSinks>::needs_event_time);
static_assert(SinkListProducerMetadataTrait<RenderedMetaRuntimeSinks>::needs_producer_thread);
static_assert(!SinkListProducerMetadataTrait<MixedPlainRuntimeSinks>::needs_any_metadata);
static_assert(SinkListProducerMetadataTrait<MixedMetaRuntimeSinks>::needs_event_time);
static_assert(SinkListProducerMetadataTrait<MixedMetaRuntimeSinks>::needs_producer_thread);
static_assert(sink_list_uses_raw_record_v<RawPlainRuntimeSinks>);
static_assert(!sink_list_uses_raw_record_v<RenderedPlainRuntimeSinks>);
static_assert(sink_list_uses_raw_record_v<MixedPlainRuntimeSinks>);
static_assert(!sink_list_uses_rendered_line_v<RawPlainRuntimeSinks>);
static_assert(sink_list_uses_rendered_line_v<RenderedPlainRuntimeSinks>);
static_assert(sink_list_uses_rendered_line_v<MixedPlainRuntimeSinks>);

// 同步宏路径：保留编译期格式串与栈上格式化，先 should_log 再格式化（不产生临时 string/分配）。
template <LogLevel Level, typename EngineType, typename... Args>
void public_sync_macro_format(EngineType& engine,
                              SourceLocData loc,
                              std::format_string<Args...> fmt,
                              Args&&... args)
{
    if (!engine.template should_log<Level>(fmt.get(), loc)) { return; }
    constexpr std::size_t capacity = FormattedMsg::BUFFER_SIZE;
    char stack_buf[capacity];
    const auto result = std::format_to_n(stack_buf,
                                         static_cast<std::ptrdiff_t>(capacity),
                                         fmt,
                                         std::forward<Args>(args)...);
    if (result.size <= static_cast<std::ptrdiff_t>(capacity))
    {
        engine.template impl_view<Level>(loc,
                                         std::string_view {stack_buf,
                                                           static_cast<std::size_t>(result.size)});
    }
    else
    {
        engine.template impl_view<Level>(loc, std::format(fmt, std::forward<Args>(args)...));
    }
}

// 单个引擎分支的重逻辑放在 out-of-line helper：Logger/Runtime 的访问器保持极小，
// 避免每个调用点内联 8 个引擎分支造成热循环代码膨胀；helper 不含虚调用/分配。
template <LogLevel Level, typename EngineType, typename... Args>
INK_LOG_PUBLIC_NOINLINE void public_engine_macro(EngineType& engine,
                                                 SourceLocData loc,
                                                 std::format_string<Args...> fmt,
                                                 Args&&... args)
{
    if constexpr (EngineType::is_async_engine)
    {
        engine.template impl<Level>(loc, fmt.get(), std::forward<Args>(args)...);
    }
    else
    {
        public_sync_macro_format<Level>(engine, loc, fmt, std::forward<Args>(args)...);
    }
}

template <LogLevel Level, typename EngineType, typename... Args>
void public_sync_runtime_impl(EngineType& engine,
                              SourceLocData loc,
                              std::string_view fmt,
                              Args&&... args)
{
    if (!engine.template should_log<Level>(fmt, loc)) { return; }
    char stack_buf[FormattedMsg::BUFFER_SIZE];
    ink_log_detail::BoundedCharOutput out {stack_buf, sizeof(stack_buf)};
    const auto result = std::vformat_to(out, fmt, std::make_format_args(args...));
    if (result.total <= sizeof(stack_buf))
    {
        engine.template impl_view<Level>(loc,
                                         std::string_view {stack_buf,
                                                           static_cast<std::size_t>(result.total)});
    }
    else
    {
        engine.template impl_view<Level>(loc, std::vformat(fmt, std::make_format_args(args...)));
    }
}

// 配置期引擎构造：复用 AsyncLogger/SyncLogger 现有构造函数与 Core 生命周期。
template <typename PatternType, bool WithMeta, PublicSinkCombo Combo>
std::unique_ptr<AsyncPublicEngine<PatternType, WithMeta, Combo>> make_async_public_engine(
    PublicDispatchState* dispatch,
    const AsyncOptions& options)
{
    using Engine = AsyncPublicEngine<PatternType, WithMeta, Combo>;
    using Sinks = typename PublicSinksFor<Combo, WithMeta>::type;
    auto bridge_args = BridgeArgsFor<Sinks>::make(dispatch);
    std::unique_ptr<Engine> engine;
    if (options.manual_pump)
    {
        engine = std::apply(
            [&](auto&... bridges)
            { return std::make_unique<Engine>(typename Engine::ManualPumpTag {}, bridges...); },
            bridge_args);
    }
    else
    {
        engine = std::apply([&](auto&... bridges) { return std::make_unique<Engine>(bridges...); },
                            bridge_args);
    }
    engine->set_runtime_queue_config(options.queue_capacity,
                                     options.overflow == Overflow::block ? QueueFullPolicy::Block
                                                                         : QueueFullPolicy::Drop);
    engine->set_level(options.level);
    return engine;
}

template <typename PatternType, bool WithMeta, PublicSinkCombo Combo>
std::unique_ptr<SyncPublicEngine<PatternType, WithMeta, Combo>> make_sync_public_engine(
    PublicDispatchState* dispatch,
    const SyncOptions& options)
{
    using Engine = SyncPublicEngine<PatternType, WithMeta, Combo>;
    using Sinks = typename PublicSinksFor<Combo, WithMeta>::type;
    auto bridge_args = BridgeArgsFor<Sinks>::make(dispatch);
    auto engine = std::apply([&](auto&... bridges) { return std::make_unique<Engine>(bridges...); },
                             bridge_args);
    engine->set_level(options.level);
    return engine;
}

class RuntimeState
{
public:
    RuntimeState(AsyncOptions options, std::vector<SinkConfig> configs)
        : async_(true), queue_capacity_(options.queue_capacity), overflow_(options.overflow)
    {
        try
        {
            validate_async(options);
            if (configs.empty()) { configs.push_back(ink_log::console()); }
            dispatch_.configure(options.pattern, std::move(configs));
            const bool with_meta =
                dispatch_.plan.needs_event_metadata || dispatch_.plan.needs_producer_thread;
            const PublicSinkCombo combo = select_combo(dispatch_.plan);
            if (options.pattern == PatternPreset::minimal_pattern)
            {
                build_async<MinimalPattern>(options, with_meta, combo);
            }
            else
            {
                build_async<DefaultPattern>(options, with_meta, combo);
            }
        }
        catch (...)
        {
            dispatch_.release_all_bindings();
            throw;
        }
    }

    RuntimeState(SyncOptions options, std::vector<SinkConfig> configs) : async_(false)
    {
        try
        {
            if (configs.empty()) { configs.push_back(ink_log::console()); }
            dispatch_.configure(options.pattern, std::move(configs));
            const bool with_meta =
                dispatch_.plan.needs_event_metadata || dispatch_.plan.needs_producer_thread;
            const PublicSinkCombo combo = select_combo(dispatch_.plan);
            if (options.pattern == PatternPreset::minimal_pattern)
            {
                build_sync<MinimalPattern>(options, with_meta, combo);
            }
            else
            {
                build_sync<DefaultPattern>(options, with_meta, combo);
            }
        }
        catch (...)
        {
            dispatch_.release_all_bindings();
            throw;
        }
    }

    RuntimeState(const RuntimeState&) = delete;
    RuntimeState& operator=(const RuntimeState&) = delete;

    ~RuntimeState() { stop(); }

    [[nodiscard]] bool is_async() const noexcept { return async_; }
    [[nodiscard]] bool accepting() const noexcept
    { return accepting_.load(std::memory_order_acquire); }
    [[nodiscard]] std::size_t queue_capacity() const noexcept { return queue_capacity_; }

    void stop() noexcept
    {
        std::unique_lock lk(stop_mutex_);
        if (stop_completed_) { return; }
        if (stopping_)
        {
            stop_cv_.wait(lk, [this] { return stop_completed_; });
            return;
        }
        stopping_ = true;
        accepting_.store(false, std::memory_order_release);
        lk.unlock();
        try
        {
            std::visit(
                [](auto& ptr)
                {
                    if (ptr) { ptr->stop(); }
                },
                engine_);
        }
        catch (...)
        {}
        lk.lock();
        stop_completed_ = true;
        stopping_ = false;
        lk.unlock();
        stop_cv_.notify_all();
    }

    void flush()
    {
        std::visit(
            [](auto& ptr)
            {
                if (ptr) { ptr->flush(); }
            },
            engine_);
    }

    void sync()
    {
        std::visit(
            [](auto& ptr)
            {
                if (ptr) { ptr->sync(); }
            },
            engine_);
    }

    bool poll()
    {
        return std::visit(
            [](auto& ptr) -> bool
            {
                if (!ptr) { return false; }
                using EngineType = std::remove_cvref_t<decltype(*ptr)>;
                if constexpr (EngineType::is_async_engine) { return ptr->poll(); }
                else
                {
                    return false;
                }
            },
            engine_);
    }

    void set_level(LogLevel level)
    {
        std::visit(
            [&](auto& ptr)
            {
                if (ptr) { ptr->set_level(level); }
            },
            engine_);
    }

    void set_flush_on(std::optional<LogLevel> threshold)
    {
        std::visit(
            [&](auto& ptr)
            {
                if (ptr) { ptr->set_flush_on(threshold); }
            },
            engine_);
    }

    void set_flush_every(std::size_t count)
    {
        std::visit(
            [&](auto& ptr)
            {
                if (ptr) { ptr->set_flush_every(count); }
            },
            engine_);
    }

    void set_filters(std::vector<FilterFn> filters)
    {
        std::visit(
            [&](auto& ptr)
            {
                if (ptr) { ptr->set_filters(std::move(filters)); }
            },
            engine_);
    }

    void set_error_handler(ErrorHandler handler)
    {
        std::visit(
            [&](auto& ptr)
            {
                if (ptr) { ptr->set_error_handler(std::move(handler)); }
            },
            engine_);
    }

    template <LogLevel Level>
    bool should_log(std::string_view fmt, SourceLocData loc) const
    {
        if (!accepting()) { return false; }
        return std::visit(
            [&](const auto& ptr) -> bool
            {
                if (!ptr) { return false; }
                return ptr->template should_log<Level>(fmt, loc);
            },
            engine_);
    }

    template <LogLevel Level, typename... Args>
    INK_LOG_PUBLIC_ALWAYS_INLINE void impl(SourceLocData loc, std::string_view fmt, Args&&... args)
    {
        if (!accepting()) { return; }
        std::visit(
            [&](auto& ptr)
            {
                if (!ptr) { return; }
                using EngineType = std::remove_cvref_t<decltype(*ptr)>;
                if constexpr (EngineType::is_async_engine)
                {
                    ptr->template impl<Level>(loc, fmt, std::forward<Args>(args)...);
                }
                else
                {
                    public_sync_runtime_impl<Level>(*ptr, loc, fmt, std::forward<Args>(args)...);
                }
            },
            engine_);
    }

    template <LogLevel Level, typename... Args>
    INK_LOG_PUBLIC_ALWAYS_INLINE void log_macro(SourceLocData loc,
                                                std::format_string<Args...> fmt,
                                                Args&&... args)
    {
        if (!accepting()) { return; }
        std::visit(
            [&](auto& ptr)
            {
                if (ptr)
                {
                    public_engine_macro<Level>(*ptr, loc, fmt, std::forward<Args>(args)...);
                }
            },
            engine_);
    }

    template <LogLevel Level, typename... Args>
    INK_LOG_PUBLIC_ALWAYS_INLINE void log_impl(std::source_location loc,
                                               std::string_view fmt,
                                               Args&&... args)
    {
        if (!accepting()) { return; }
        std::visit(
            [&](auto& ptr)
            {
                if (ptr) { ptr->template log_impl<Level>(loc, fmt, std::forward<Args>(args)...); }
            },
            engine_);
    }

    template <LogLevel Level>
    INK_LOG_PUBLIC_ALWAYS_INLINE void log_impl(std::source_location loc, std::string_view msg)
    {
        if (!accepting()) { return; }
        std::visit(
            [&](auto& ptr)
            {
                if (ptr) { ptr->template log_impl<Level>(loc, msg); }
            },
            engine_);
    }

    template <LogLevel Level>
    void impl_view(SourceLocData loc, std::string_view msg)
    {
        if (!accepting()) { return; }
        std::visit(
            [&](auto& ptr)
            {
                if (!ptr) { return; }
                using EngineType = std::remove_cvref_t<decltype(*ptr)>;
                if constexpr (!EngineType::is_async_engine)
                {
                    ptr->template impl_view<Level>(loc, msg);
                }
            },
            engine_);
    }

private:
    static void validate_async(const AsyncOptions& options)
    {
        if (options.queue_capacity == 0) { throw LogError {"Runtime: queue_capacity must be > 0"}; }
        if (options.polling != Polling::balanced)
        {
            throw LogError {"Runtime: only Polling::balanced is supported in Step 07A"};
        }
    }

    static PublicSinkCombo select_combo(const DispatchPlan& plan) noexcept
    {
        const bool raw = plan.requirements.needs_raw_record;
        const bool rendered = plan.requirements.needs_rendered_text;
        if (raw && rendered) { return PublicSinkCombo::mixed; }
        if (raw) { return PublicSinkCombo::raw_only; }
        return PublicSinkCombo::rendered_only;
    }

    template <typename PatternType>
    void build_async(const AsyncOptions& options, bool with_meta, PublicSinkCombo combo)
    {
#if INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE
        (void)combo;
        if (with_meta)
        {
            engine_ = make_async_public_engine<PatternType, true, PublicSinkCombo::mixed>(
                &dispatch_,
                options);
        }
        else
        {
            engine_ =
                make_async_public_engine<PatternType, false, PublicSinkCombo::mixed>(
                    &dispatch_,
                    options);
        }
#else
        switch (combo)
        {
        case PublicSinkCombo::raw_only:
            if (with_meta)
            {
                engine_ = make_async_public_engine<PatternType, true, PublicSinkCombo::raw_only>(
                    &dispatch_,
                    options);
            }
            else
            {
                engine_ = make_async_public_engine<PatternType, false, PublicSinkCombo::raw_only>(
                    &dispatch_,
                    options);
            }
            break;
        case PublicSinkCombo::rendered_only:
            if (with_meta)
            {
                engine_ =
                    make_async_public_engine<PatternType, true, PublicSinkCombo::rendered_only>(
                        &dispatch_,
                        options);
            }
            else
            {
                engine_ =
                    make_async_public_engine<PatternType, false, PublicSinkCombo::rendered_only>(
                        &dispatch_,
                        options);
            }
            break;
        case PublicSinkCombo::mixed:
            if (with_meta)
            {
                engine_ =
                    make_async_public_engine<PatternType, true, PublicSinkCombo::mixed>(&dispatch_,
                                                                                        options);
            }
            else
            {
                engine_ =
                    make_async_public_engine<PatternType, false, PublicSinkCombo::mixed>(&dispatch_,
                                                                                         options);
            }
            break;
        }
#endif
    }

    template <typename PatternType>
    void build_sync(const SyncOptions& options, bool with_meta, PublicSinkCombo combo)
    {
#if INK_LOG_ENABLE_UNIVERSAL_PUBLIC_BRIDGE
        (void)combo;
        if (with_meta)
        {
            engine_ = make_sync_public_engine<PatternType, true, PublicSinkCombo::mixed>(&dispatch_,
                                                                                        options);
        }
        else
        {
            engine_ = make_sync_public_engine<PatternType, false, PublicSinkCombo::mixed>(&dispatch_,
                                                                                         options);
        }
#else
        switch (combo)
        {
        case PublicSinkCombo::raw_only:
            if (with_meta)
            {
                engine_ = make_sync_public_engine<PatternType, true, PublicSinkCombo::raw_only>(
                    &dispatch_,
                    options);
            }
            else
            {
                engine_ = make_sync_public_engine<PatternType, false, PublicSinkCombo::raw_only>(
                    &dispatch_,
                    options);
            }
            break;
        case PublicSinkCombo::rendered_only:
            if (with_meta)
            {
                engine_ =
                    make_sync_public_engine<PatternType, true, PublicSinkCombo::rendered_only>(
                        &dispatch_,
                        options);
            }
            else
            {
                engine_ =
                    make_sync_public_engine<PatternType, false, PublicSinkCombo::rendered_only>(
                        &dispatch_,
                        options);
            }
            break;
        case PublicSinkCombo::mixed:
            if (with_meta)
            {
                engine_ =
                    make_sync_public_engine<PatternType, true, PublicSinkCombo::mixed>(&dispatch_,
                                                                                       options);
            }
            else
            {
                engine_ =
                    make_sync_public_engine<PatternType, false, PublicSinkCombo::mixed>(&dispatch_,
                                                                                        options);
            }
            break;
        }
#endif
    }

    PublicDispatchState dispatch_;
    EngineVariant engine_;
    bool async_ = false;
    std::size_t queue_capacity_ = 256 * 1024;
    Overflow overflow_ = Overflow::drop;
    std::atomic<bool> accepting_ {true};
    std::mutex stop_mutex_;
    std::condition_variable stop_cv_;
    bool stopping_ = false;
    bool stop_completed_ = false;
};

} // namespace ink_log::detail

namespace ink_log
{

class Logger;
class Runtime;

Logger async(std::string name, std::initializer_list<SinkConfig> sinks, AsyncOptions options);
Logger async(std::string name, AsyncOptions options);
Logger async(std::string name);
Logger sync(std::string name, std::initializer_list<SinkConfig> sinks, SyncOptions options);
Logger sync(std::string name, SyncOptions options);
Logger sync(std::string name);

// ==========================================
// 公开 Logger：轻量、可复制、可移动句柄
//
// - 复制共享同一 RuntimeState/Backend/Sink；析构单个句柄不停止共享 Runtime；
// - 最后一个句柄/Runtime 释放时 RuntimeState 析构先 stop/flush 再销毁 Sink；
// - Runtime 显式 stop() 后提交的新日志为 no-op；flush/sync 仍可安全完成。
// ==========================================
class Logger : public ::Logger
{
public:
    static constexpr bool is_async_engine = true; // 宏路径统一走 log_macro（内部判同步/异步）

    Logger() = default;
    Logger(const Logger&) = default;
    Logger& operator=(const Logger&) = default;
    Logger(Logger&& other) noexcept : state_(std::move(other.state_)), name_(std::move(other.name_))
    {}
    Logger& operator=(Logger&& other) noexcept
    {
        if (this != &other)
        {
            state_ = std::move(other.state_);
            name_ = std::move(other.name_);
        }
        return *this;
    }
    ~Logger() = default;

    [[nodiscard]] bool valid() const noexcept { return state_ != nullptr; }
    [[nodiscard]] std::string_view name() const noexcept { return name_; }

    /// 刷用户态 Sink 缓冲并等待此前提交的目标消息被消费；不宣称 fsync 落盘保证。
    void flush() const
    {
        if (state_) { state_->flush(); }
    }

    /// 更强持久化语义：先 flush，再在消费线程/互斥区内执行 Sink::sync()（文件 Sink fsync）。
    void sync() const
    {
        if (state_) { state_->sync(); }
    }

    /// 仅 ManualPump 模式有实际意义；后台线程/同步引擎返回 false。
    bool poll() const
    {
        if (!state_) { return false; }
        return state_->poll();
    }

    /// 幂等停止共享 Runtime 后端并排空/刷新；影响同一 Runtime 的所有 Logger 句柄。
    void stop() const noexcept
    {
        if (state_) { state_->stop(); }
    }

    void set_level(LogLevel level) const
    {
        if (state_) { state_->set_level(level); }
    }

    void set_flush_on(std::optional<LogLevel> threshold) const
    {
        if (state_) { state_->set_flush_on(threshold); }
    }

    void set_flush_every(std::size_t count) const
    {
        if (state_) { state_->set_flush_every(count); }
    }

    void set_filters(std::vector<FilterFn> filters) const
    {
        if (state_) { state_->set_filters(std::move(filters)); }
    }

    void set_error_handler(ErrorHandler handler) const
    {
        if (state_) { state_->set_error_handler(std::move(handler)); }
    }

    template <LogLevel Level>
    bool should_log(std::string_view fmt, SourceLocData loc) const
    { return state_ && state_->template should_log<Level>(fmt, loc); }

    // 宏入口（旧 LOG_* 宏通过 log_dispatch 优先调用 log_macro 保留编译期格式与同步栈缓冲）。
    template <LogLevel Level, typename... Args>
    INK_LOG_PUBLIC_ALWAYS_INLINE void log_macro(SourceLocData loc,
                                                std::format_string<Args...> fmt,
                                                Args&&... args) const
    {
        if (state_) { state_->template log_macro<Level>(loc, fmt, std::forward<Args>(args)...); }
    }

    // 兼容直接调用与 LoggerLike 概念（同步/异步引擎在此分支）。
    template <LogLevel Level, typename... Args>
    INK_LOG_PUBLIC_ALWAYS_INLINE void impl(SourceLocData loc,
                                           std::string_view fmt,
                                           Args&&... args) const
    {
        if (state_) { state_->template impl<Level>(loc, fmt, std::forward<Args>(args)...); }
    }

    template <LogLevel Level>
    INK_LOG_PUBLIC_ALWAYS_INLINE void impl_view(SourceLocData loc, std::string_view msg) const
    {
        if (state_) { state_->template impl_view<Level>(loc, msg); }
    }

    // 无宏接口由 ::Logger CRTP 基类转发至 log_impl；保持与旧 SyncLogger/AsyncLogger 相同时机。
    template <LogLevel Level, typename... Args>
    INK_LOG_PUBLIC_ALWAYS_INLINE void log_impl(std::source_location loc,
                                               std::string_view fmt,
                                               Args&&... args)
    {
        if (state_) { state_->template log_impl<Level>(loc, fmt, std::forward<Args>(args)...); }
    }

    template <LogLevel Level>
    INK_LOG_PUBLIC_ALWAYS_INLINE void log_impl(std::source_location loc, std::string_view msg)
    {
        if (state_) { state_->template log_impl<Level>(loc, msg); }
    }

private:
    friend class Runtime;
    friend Logger async(std::string, std::initializer_list<SinkConfig>, AsyncOptions);
    friend Logger async(std::string, AsyncOptions);
    friend Logger async(std::string);
    friend Logger sync(std::string, std::initializer_list<SinkConfig>, SyncOptions);
    friend Logger sync(std::string, SyncOptions);
    friend Logger sync(std::string);

    Logger(std::shared_ptr<detail::RuntimeState> state, std::string name)
        : state_(std::move(state)), name_(std::move(name))
    {}

    std::shared_ptr<detail::RuntimeState> state_;
    std::string name_;
};

// ==========================================
// 公开 Runtime：拥有一个共享异步 Backend 与不可变 Sink/DispatchPlan
//
// - Sink 集合在构造或第一个 async_logger(带 sinks) 时确定，之后不可变；
// - 多个 Logger 句柄共享同一 Backend/队列/Sink；不同 Runtime 各自拥有后端；
// - 析构先停止生产、排空并刷新，再释放 Sink（若仍有 Logger 句柄则 Sink 存活到
//   最后一个句柄释放；此时 Runtime 持有的状态已被 stop 标记为不再接受新日志）。
// ==========================================
class Runtime
{
public:
    explicit Runtime(AsyncOptions options = {}, std::initializer_list<SinkConfig> sinks = {})
        : options_(options)
    {
        validate_options(options_);
        if (sinks.size() > 0)
        {
            std::vector<SinkConfig> configs(sinks.begin(), sinks.end());
            state_ = std::make_shared<detail::RuntimeState>(options_, std::move(configs));
        }
    }

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    ~Runtime()
    {
        // 线性化点：先禁止新的配置/控制调用，再等待已进入调用的方法完成
        // （这些方法持有 active_calls_ 计数），最后停止并释放 RuntimeState。
        {
            std::scoped_lock lk(config_mutex_);
            destroying_ = true;
            stopped_ = true;
        }
        // CallGuard 析构的最后一步是 fetch_sub；这里轮询到 0 后不再与任何活动调用
        // 共享 Runtime 成员，避免在销毁 mutex/atomic 时仍有通知竞态。
        while (active_calls_.load(std::memory_order_acquire) != 0) { std::this_thread::yield(); }
        std::shared_ptr<detail::RuntimeState> state;
        {
            std::scoped_lock lk(config_mutex_);
            state = std::move(state_);
            state_.reset();
        }
        if (state) { state->stop(); }
    }

    Logger async_logger(std::string name) { return async_logger_impl(std::move(name), {}); }

    Logger async_logger(std::string name, std::initializer_list<SinkConfig> sinks)
    {
        std::vector<SinkConfig> configs(sinks.begin(), sinks.end());
        return async_logger_impl(std::move(name), std::move(configs));
    }

    void flush() const
    {
        CallGuard guard {const_cast<Runtime&>(*this)};
        std::shared_ptr<detail::RuntimeState> state;
        {
            std::scoped_lock lk(config_mutex_);
            state = state_;
        }
        if (state) { state->flush(); }
    }

    void sync() const
    {
        CallGuard guard {const_cast<Runtime&>(*this)};
        std::shared_ptr<detail::RuntimeState> state;
        {
            std::scoped_lock lk(config_mutex_);
            state = state_;
        }
        if (state) { state->sync(); }
    }

    bool poll() const
    {
        CallGuard guard {const_cast<Runtime&>(*this)};
        std::shared_ptr<detail::RuntimeState> state;
        {
            std::scoped_lock lk(config_mutex_);
            state = state_;
        }
        if (!state) { return false; }
        return state->poll();
    }

    void stop() noexcept
    {
        try
        {
            CallGuard guard {*this};
            std::shared_ptr<detail::RuntimeState> state;
            {
                std::scoped_lock lk(config_mutex_);
                stopped_ = true;
                state = state_;
            }
            if (state) { state->stop(); }
        }
        catch (...)
        {}
    }

    [[nodiscard]] bool initialized() const noexcept
    {
        try
        {
            CallGuard guard {const_cast<Runtime&>(*this)};
            std::scoped_lock lk(config_mutex_);
            return state_ != nullptr;
        }
        catch (...)
        {
            return false;
        }
    }

    [[nodiscard]] std::size_t queue_capacity() const noexcept { return options_.queue_capacity; }

private:
    class CallGuard
    {
    public:
        explicit CallGuard(Runtime& runtime) noexcept : runtime_(&runtime)
        { runtime_->active_calls_.fetch_add(1, std::memory_order_acq_rel); }
        CallGuard(const CallGuard&) = delete;
        CallGuard& operator=(const CallGuard&) = delete;
        ~CallGuard()
        {
            // 最后一步只递减计数；Runtime 析构在观察到 0 之前不会销毁任何成员。
            runtime_->active_calls_.fetch_sub(1, std::memory_order_acq_rel);
        }

    private:
        Runtime* runtime_;
    };

    static void validate_options(const AsyncOptions& options)
    {
        if (options.queue_capacity == 0) { throw LogError {"Runtime: queue_capacity must be > 0"}; }
        if (options.polling != Polling::balanced)
        {
            throw LogError {"Runtime: only Polling::balanced is supported in Step 07A"};
        }
    }

    Logger async_logger_impl(std::string name, std::vector<SinkConfig> configs)
    {
        CallGuard guard {*this};
        std::shared_ptr<detail::RuntimeState> state;
        {
            std::scoped_lock lk(config_mutex_);
            if (destroying_)
            {
                throw LogError {"Runtime: cannot create logger during destruction"};
            }
            if (stopped_) { throw LogError {"Runtime: cannot create logger after stop()"}; }
            if (!state_)
            {
                if (configs.empty()) { configs.push_back(ink_log::console()); }
                state_ = std::make_shared<detail::RuntimeState>(options_, std::move(configs));
            }
            else if (!configs.empty())
            {
                throw LogError {"Runtime: sink set is immutable; create a new Runtime instead"};
            }
            state = state_;
        }
        return Logger {state, std::move(name)};
    }

    AsyncOptions options_;
    mutable std::mutex config_mutex_;
    std::shared_ptr<detail::RuntimeState> state_;
    bool stopped_ = false;
    bool destroying_ = false;
    mutable std::atomic<std::size_t> active_calls_ {0};
};
// ===== 工厂函数 =====
inline Logger async(std::string name,
                    std::initializer_list<SinkConfig> sinks,
                    AsyncOptions options = {})
{
    std::vector<SinkConfig> configs(sinks.begin(), sinks.end());
    auto state = std::make_shared<detail::RuntimeState>(options, std::move(configs));
    return Logger {std::move(state), std::move(name)};
}

inline Logger async(std::string name, AsyncOptions options)
{
    auto state = std::make_shared<detail::RuntimeState>(options, std::vector<SinkConfig> {});
    return Logger {std::move(state), std::move(name)};
}

inline Logger async(std::string name)
{
    auto state =
        std::make_shared<detail::RuntimeState>(AsyncOptions {}, std::vector<SinkConfig> {});
    return Logger {std::move(state), std::move(name)};
}

inline Logger sync(std::string name,
                   std::initializer_list<SinkConfig> sinks,
                   SyncOptions options = {})
{
    std::vector<SinkConfig> configs(sinks.begin(), sinks.end());
    auto state = std::make_shared<detail::RuntimeState>(options, std::move(configs));
    return Logger {std::move(state), std::move(name)};
}

inline Logger sync(std::string name, SyncOptions options)
{
    auto state = std::make_shared<detail::RuntimeState>(options, std::vector<SinkConfig> {});
    return Logger {std::move(state), std::move(name)};
}

inline Logger sync(std::string name)
{
    auto state = std::make_shared<detail::RuntimeState>(SyncOptions {}, std::vector<SinkConfig> {});
    return Logger {std::move(state), std::move(name)};
}

} // namespace ink_log
