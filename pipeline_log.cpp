#include <chrono>
#include <concepts>
#include <cstddef>
#include <format>
#include <iostream>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

// ========== 核心管道框架 ==========
struct EmptyState
{};
struct Source
{};
struct Transform
{};
struct Sink
{};

template <class T, template <class> class Node, class State>
struct BaseNode : T, State
{
    template <class... Args>
    BaseNode(Args&&... args) : State {std::forward<Args>(args)...}
    {}

    template <typename Self, typename Next>
    constexpr auto operator()(this Self&& self, Next next)
    {
        if constexpr (std::same_as<State, EmptyState>) { return Node {std::move(next)}; }
        else
        {
            return Node {std::move(next), std::forward_like<Self>(static_cast<State&>(self))};
        }
    }

    template <typename Self>
    constexpr auto operator()(this Self&&)
    requires std::same_as<T, Sink>
    { return Node<bool> {}; }
};

template <template <class> class Node, class State = EmptyState>
struct BaseSource : BaseNode<Source, Node, State>
{
    using BaseNode<Source, Node, State>::BaseNode;
};

template <template <class> class Node, class State = EmptyState>
struct BaseTransform : BaseNode<Transform, Node, State>
{
    using BaseNode<Transform, Node, State>::BaseNode;
};

template <template <class> class Node, class State = EmptyState>
struct BaseSink : BaseNode<Sink, Node, State>
{
    using BaseNode<Sink, Node, State>::BaseNode;
};

template <class T>
concept IsSource = std::is_base_of_v<Source, T>;
template <class T>
concept IsTransform = std::is_base_of_v<Transform, T>;
template <class T>
concept IsSink = std::is_base_of_v<Sink, T>;
template <class T>
concept Composable = IsSource<T> || IsTransform<T> || IsSink<T>;

template <Composable L, Composable R>
struct Composed : Source, Transform
{
    template <class Next>
    constexpr auto operator()(Next next)
    { return left(right(std::move(next))); }
    L left;
    R right;
};

template <Composable L, Composable R>
constexpr auto operator|(L left, R right)
{
    if constexpr (IsSink<R>) { return left(right()); }
    else
    {
        return Composed {.left = std::move(left), .right = std::move(right)};
    }
}

template <std::size_t Index, std::size_t Counter = std::size_t {0}>
auto& get(auto& node)
{
    if constexpr (Index == Counter) { return node; }
    else
    {
        return get<Index, Counter + std::size_t {1}>(node.next);
    }
}

// ========== 日志领域定义 ==========
enum class LogLevel
{
    Debug,
    Info,
    Warn,
    Error
};

constexpr std::string_view to_string(LogLevel level)
{
    switch (level)
    {
    case LogLevel::Debug:
        return "DEBUG";
    case LogLevel::Info:
        return "INFO ";
    case LogLevel::Warn:
        return "WARN ";
    case LogLevel::Error:
        return "ERROR";
    }
    return "UNKNOWN";
}

struct LogEvent
{
    LogLevel level;
    std::string message;
    std::source_location location;
    std::chrono::system_clock::time_point timestamp;
};

// ========== 日志节点实现 ==========

// Sink：控制台输出
template <class>
struct CoutSinkImpl
{
    void operator()(const LogEvent& event) const
    {
        std::cout << std::format("[{:%Y-%m-%d %H:%M:%S}] [{}] [{}:{}] {}\n",
                                 event.timestamp,
                                 to_string(event.level),
                                 event.location.file_name(),
                                 event.location.line(),
                                 event.message);
    }
};
struct CoutSink : BaseSink<CoutSinkImpl>
{};

// Transform：添加时间戳
template <class Next>
struct TimeHeaderImpl
{
    Next next;

    void operator()(LogEvent event) const
    {
        event.timestamp = std::chrono::system_clock::now();
        next(std::move(event));
    }
};
struct TimeHeader : BaseTransform<TimeHeaderImpl>
{};

// Transform：级别过滤（有状态节点）
struct LevelFilterState
{
    LogLevel min_level;
};

template <class Next>
struct LevelFilterImpl
{
    Next next;
    LogLevel min_level;

    LevelFilterImpl(Next n, LevelFilterState state) : next(std::move(n)), min_level(state.min_level)
    {}

    void operator()(const LogEvent& event) const
    {
        if (event.level >= min_level) { next(event); }
    }
};
struct LevelFilter : BaseTransform<LevelFilterImpl, LevelFilterState>
{
    using BaseTransform::BaseTransform;
};

// Source：日志入口，提供 info/warn/error 接口
template <class Next>
struct LoggerSourceImpl
{
    Next next;

    template <typename... Args>
    void debug(std::format_string<Args...> fmt, Args&&... args) const
    { log(LogLevel::Debug, std::format(fmt, std::forward<Args>(args)...)); }

    template <typename... Args>
    void info(std::format_string<Args...> fmt, Args&&... args) const
    { log(LogLevel::Info, std::format(fmt, std::forward<Args>(args)...)); }

    template <typename... Args>
    void warn(std::format_string<Args...> fmt, Args&&... args) const
    { log(LogLevel::Warn, std::format(fmt, std::forward<Args>(args)...)); }

    template <typename... Args>
    void error(std::format_string<Args...> fmt, Args&&... args) const
    { log(LogLevel::Error, std::format(fmt, std::forward<Args>(args)...)); }

private:
    void log(LogLevel level, std::string msg) const
    {
        LogEvent event {.level = level,
                        .message = std::move(msg),
                        .location = std::source_location::current()};
        next(std::move(event));
    }
};
struct LoggerSource : BaseSource<LoggerSourceImpl>
{};

// ========== 测试主函数 ==========
int main()
{
    auto logger = LoggerSource {} | TimeHeader {} | CoutSink {};
    logger.info("{}, {}", "hello", "world!");
    logger.warn("warning code: {}", 42);
    logger.error("something went wrong!");

    std::cout << "\n--- 带级别过滤的日志 ---\n";
    auto filtered_logger =
        LoggerSource {} | LevelFilter {LogLevel::Warn} | TimeHeader {} | CoutSink {};
    filtered_logger.debug("this debug will not show");
    filtered_logger.info("this info will not show");
    filtered_logger.warn("this warning will show");
    filtered_logger.error("this error will show");

    return 0;
}
