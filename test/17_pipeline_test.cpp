#include "../log.hpp"
#include "test_sinks.hpp"
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <optional>
#include <string>
#include <utility>

// ==========================================
// 管道式构建 DSL 测试
// ==========================================

// CountingSink: 计数写入次数（验证过滤路径）
class CountingSink
{
public:
    CountingSink() = default;
    explicit CountingSink(std::atomic<int>& counter) : counter_(&counter) {}

    void write(const FormattedMsg& msg, ErrorHandler)
    {
        if (counter_) { counter_->fetch_add(1, std::memory_order_relaxed); }
        last_ = std::string(msg.view());
    }

    void flush(ErrorHandler) {}

    [[nodiscard]] const std::string& last() const noexcept { return last_; }

private:
    std::atomic<int>* counter_ = nullptr;
    std::string last_;
};

// FailingSink: 触发错误回调（验证 set_error_handler）
class FailingSink
{
public:
    void write(const FormattedMsg&, ErrorHandler handler)
    {
        if (handler) { handler("sink failed"); }
    }
    void flush(ErrorHandler) {}
};

// 带格式化副作用计数的可格式化类型（验证「过滤发生在格式化之前」）
struct FormatCounted
{
    int value = 0;
    inline static std::atomic<int> format_calls {0};
};

template <>
struct std::formatter<FormatCounted>
{
    constexpr auto parse(std::format_parse_context& ctx) { return ctx.begin(); }

    auto format(const FormatCounted& v, std::format_context& ctx) const
    {
        ++FormatCounted::format_calls;
        return std::format_to(ctx.out(), "FC{}", v.value);
    }
};

// ==========================================
// 物化引擎类型（编译期断言）
// ==========================================

TEST_CASE("Pipe materializes to expected engine types", "[pipeline][types]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::False, "t1">() | MinimalPattern {} | StringSink {buf};
    static_assert(
        std::same_as<decltype(logger)::Engine,
                     SyncLogger<MinimalPattern, SinkList<StringSink>, ThreadSafe::False, "t1">>);

    // 多 Sink 类型累积
    auto multi =
        sync_logger<ThreadSafe::True, "t2">() | FullPattern {} | StringSink {buf} | CountingSink {};
    static_assert(
        std::same_as<
            decltype(multi)::Engine,
            SyncLogger<FullPattern, SinkList<StringSink, CountingSink>, ThreadSafe::True, "t2">>);

    // 缺省 Pattern -> DefaultPattern；缺省 Sink -> ConsoleSink
    auto def = sync_logger<ThreadSafe::True, "t3">();
    static_assert(
        std::same_as<decltype(def)::Engine,
                     SyncLogger<DefaultPattern, SinkList<ConsoleSink>, ThreadSafe::True, "t3">>);

    // 异步引擎 + 自定义容量
    auto adef = async_logger<"t4", 1024>();
    static_assert(std::same_as<decltype(adef)::Engine,
                               AsyncLogger<DefaultPattern, SinkList<ConsoleSink>, "t4", 1024>>);
    static_assert(decltype(adef)::is_async_engine);
    static_assert(decltype(logger)::is_async_engine == false);
}

TEST_CASE("Omitted pattern defaults to DefaultPattern", "[pipeline][defaults]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::False, "nopat">() | StringSink {buf};
    LOG_INFO(logger, "plain");
    REQUIRE(buf.find("[INFO]") != std::string::npos);
    REQUIRE(buf.find("plain") != std::string::npos);
}

// ==========================================
// MinLevel：格式化之前过滤
// ==========================================

TEST_CASE("MinLevel filters before formatting", "[pipeline][minlevel]")
{
    std::string buf;
    std::atomic<int> filter_calls {0};
    std::atomic<int> sink_writes {0};
    auto logger = sync_logger<ThreadSafe::False, "ml">() | MinimalPattern {} |
                  MinLevel {LogLevel::warn} |
                  Filter {[&filter_calls](const RecordInfo&)
                          {
                              ++filter_calls;
                              return true;
                          }} |
                  CountingSink {sink_writes};

    LOG_INFO(logger, "filtered out: {}", FormatCounted {7});
    REQUIRE(buf.empty());
    REQUIRE(sink_writes.load() == 0);
    REQUIRE(filter_calls.load() == 0);                // 级别短路后，Filter 也不执行
    REQUIRE(FormatCounted::format_calls.load() == 0); // 格式化未发生

    LOG_WARN(logger, "passes: {}", FormatCounted {8});
    REQUIRE(sink_writes.load() == 1);
    REQUIRE(FormatCounted::format_calls.load() == 1);
}

TEST_CASE("MinLevel and Filter are position independent", "[pipeline][minlevel]")
{
    std::string b1, b2;
    auto l1 = sync_logger<ThreadSafe::False, "pos1">() | MinimalPattern {} |
              MinLevel {LogLevel::warn} | StringSink {b1};
    auto l2 = sync_logger<ThreadSafe::False, "pos2">() | MinLevel {LogLevel::warn} |
              MinimalPattern {} | StringSink {b2};

    LOG_INFO(l1, "no");
    LOG_INFO(l2, "no");
    LOG_WARN(l1, "yes");
    LOG_WARN(l2, "yes");

    REQUIRE(b1 == b2); // MinimalPattern 无时间字段，输出确定
    REQUIRE(b1.find("WARN: yes") != std::string::npos);
    REQUIRE(b1.find("INFO: no") == std::string::npos);
}

TEST_CASE("Pipe set_level before materialization", "[pipeline][minlevel]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::False, "sl">() | MinimalPattern {} | StringSink {buf};

    logger.set_level(LogLevel::error); // 物化前
    LOG_WARN(logger, "no");
    logger.info("no");
    REQUIRE(buf.empty());

    LOG_ERROR(logger, "yes");
    REQUIRE(buf.find("ERROR: yes") != std::string::npos);

    logger.set_level(LogLevel::trace); // 物化后
    logger.trace("ok");
    REQUIRE(buf.find("TRACE: ok") != std::string::npos);
}

// ==========================================
// Filter：多谓词短路 + RecordInfo 字段
// ==========================================

TEST_CASE("Filter chain short-circuits and sees RecordInfo", "[pipeline][filter]")
{
    std::string buf;
    std::atomic<int> first_calls {0};
    std::atomic<int> second_calls {0};
    LogLevel seen_level = LogLevel::trace;
    std::string seen_fmt;
    std::string seen_loc;

    auto logger = sync_logger<ThreadSafe::False, "fc">() | MinimalPattern {} |
                  MinLevel {LogLevel::trace} |
                  Filter {[&](const RecordInfo& r)
                          {
                              ++first_calls;
                              seen_level = r.level;
                              seen_fmt = std::string(r.format_string);
                              seen_loc = std::string(r.loc.preformatted);
                              return r.level != LogLevel::debug;
                          }} |
                  Filter {[&second_calls](const RecordInfo&)
                          {
                              ++second_calls;
                              return true;
                          }} |
                  StringSink {buf};

    LOG_TRACE(logger, "t");
    LOG_DEBUG(logger, "d"); // 第一个谓词返回 false -> 第二个不执行
    LOG_WARN(logger, "w {}", 1);

    REQUIRE(first_calls.load() == 3);
    REQUIRE(second_calls.load() == 2); // trace + warn
    REQUIRE(buf.find("TRACE: t") != std::string::npos);
    REQUIRE(buf.find("DEBUG: d") == std::string::npos);
    REQUIRE(buf.find("WARN: w 1") != std::string::npos);

    // RecordInfo 字段：级别 / 原始格式串（格式化前）/ 宏路径预格式化位置
    REQUIRE(seen_level == LogLevel::warn);
    REQUIRE(seen_fmt == "w {}");
    REQUIRE(seen_loc.find("17_pipeline_test") != std::string::npos);
}

TEST_CASE("Filter on no-macro path sees source_location", "[pipeline][filter]")
{
    std::string buf;
    std::optional<std::source_location> seen;
    bool seen_preformatted = true;
    auto logger = sync_logger<ThreadSafe::False, "fnm">() | MinimalPattern {} |
                  Filter {[&](const RecordInfo& r)
                          {
                              seen = r.loc.loc;
                              seen_preformatted = r.loc.is_preformatted();
                              return true;
                          }} |
                  StringSink {buf};

    logger.info("no macro");
    REQUIRE(seen.has_value());
    REQUIRE_FALSE(seen_preformatted); // 无宏路径：RecordInfo.loc 是 source_location
    REQUIRE(seen->line() > 0);
    std::string_view file {seen->file_name()};
    REQUIRE(file.find("17_pipeline_test") != std::string_view::npos);
}

// ==========================================
// 一宏两用
// ==========================================

TEST_CASE("Unified macro dual form dispatch", "[pipeline][macro]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::False, "dual">() | MinimalPattern {} | StringSink {buf};

    LOG_INFO(logger, "explicit form {}", 1);
    REQUIRE(buf.find("INFO: explicit form 1") != std::string::npos);

    // 无 logger 形式 -> 全局 console()（仅控制台；此处冒烟验证不崩溃、不写入自定义 sink）
    LOG_INFO("console form");
    LOG_WARN("console warn: {}", 2);
    REQUIRE(buf.find("console form") == std::string::npos);
}

TEST_CASE("console() is the fixed sync engine", "[pipeline][console]")
{
    static_assert(std::same_as<
                  std::remove_cvref_t<decltype(console())>,
                  SyncLogger<DefaultPattern, SinkList<ConsoleSink>, ThreadSafe::True, "console">>);
    console().info("console smoke");
    console().set_level(LogLevel::warn);
    console().info("should not appear on console");
    console().set_level(LogLevel::info);
}

// ==========================================
// 多 Sink 扇出 / 异步 flush / 移动语义
// ==========================================

TEST_CASE("Multi-sink fan-out", "[pipeline][sink]")
{
    std::string buf1, buf2;
    auto logger = sync_logger<ThreadSafe::False, "fan">() | MinimalPattern {} | StringSink {buf1} |
                  StringSink {buf2};

    LOG_INFO(logger, "both sinks");
    logger.flush();
    REQUIRE(buf1.find("INFO: both sinks") != std::string::npos);
    REQUIRE(buf2.find("INFO: both sinks") != std::string::npos);
}

TEST_CASE("Async pipe flush drains messages in order", "[pipeline][async]")
{
    std::string buf;
    auto logger = async_logger<"flushy">() | MinimalPattern {} | StringSink {buf};

    logger.info("a");
    logger.warn("b {}", 1);
    LOG_ERROR(logger, "c");
    logger.flush();

    REQUIRE(buf.find("INFO: a") != std::string::npos);
    REQUIRE(buf.find("WARN: b 1") != std::string::npos);
    REQUIRE(buf.find("ERROR: c") != std::string::npos);
    REQUIRE(buf.find("INFO: a") < buf.find("WARN: b 1"));
    REQUIRE(buf.find("WARN: b 1") < buf.find("ERROR: c"));
}

TEST_CASE("Pipe is movable and logs after move", "[pipeline][move]")
{
    std::string buf;
    auto p1 = sync_logger<ThreadSafe::False, "mv">() | MinimalPattern {} | StringSink {buf};
    auto p2 = std::move(p1);
    p2.info("after move");
    REQUIRE(buf.find("INFO: after move") != std::string::npos);

    // 物化之后再移动
    auto p3 = std::move(p2);
    p3.info("after second move");
    REQUIRE(buf.find("INFO: after second move") != std::string::npos);
}

TEST_CASE("Pipe set_error_handler before materialization", "[pipeline][error]")
{
    std::string errors;
    auto logger = sync_logger<ThreadSafe::False, "eh">() | MinimalPattern {} | FailingSink {};
    logger.set_error_handler([&errors](std::string_view msg) { errors.append(msg); });

    LOG_INFO(logger, "trigger");
    REQUIRE(errors.find("sink failed") != std::string::npos);
}

// ==========================================
// 惰性物化：异步管道不启动多余后端线程
// 使用编译期测试钩子统计真正启动的后端线程数，不使用进程级 /proc/self/task
// （后者会混入 TSan 等运行时内部线程，无法区分 ink_log 自身线程）。
// ==========================================

#ifdef INK_LOG_ASYNC_TEST_HOOKS
namespace
{
std::atomic<std::size_t> g_backend_thread_starts {0};

void count_backend_thread_start() noexcept
{ g_backend_thread_starts.fetch_add(1, std::memory_order_relaxed); }

struct BackendStartHookGuard
{
    BackendStartHookGuard()
    {
        g_backend_thread_starts.store(0, std::memory_order_relaxed);
        ink_log_test_hook::on_backend_thread_start.store(&count_backend_thread_start,
                                                         std::memory_order_release);
    }
    ~BackendStartHookGuard()
    { ink_log_test_hook::on_backend_thread_start.store(nullptr, std::memory_order_release); }
    BackendStartHookGuard(const BackendStartHookGuard&) = delete;
    BackendStartHookGuard& operator=(const BackendStartHookGuard&) = delete;
};
} // namespace

TEST_CASE("Async pipe materializes lazily with single backend thread", "[pipeline][async][lazy]")
{
    BackendStartHookGuard hook_guard;

    // 构建管道（含多次 | 重组）：任何中间类型都不应启动后端线程
    std::string buf1;
    [[maybe_unused]] auto logger = async_logger<"lazy1">() | MinimalPattern {} | StringSink {buf1};
    std::string buf;
    auto logger2 = async_logger<"lazy2">() | MinimalPattern {} | StringSink {buf};

    REQUIRE(g_backend_thread_starts.load(std::memory_order_relaxed) == 0);

    LOG_INFO(logger2, "materialize now");
    logger2.flush();

    // 物化后恰好启动一个后端线程（不存在中间 SinkList 类型的额外 Core）。
    // 不使用 >= 放宽：额外后台线程必须使该断言失败。
    REQUIRE(g_backend_thread_starts.load(std::memory_order_relaxed) == 1);
    REQUIRE(buf.find("INFO: materialize now") != std::string::npos);
}
#endif
