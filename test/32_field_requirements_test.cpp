#include "../log.hpp"
#include "test_sinks.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>

namespace
{

constexpr FieldMask bit(LogField field) noexcept { return field_bit(field); }

struct UnknownField
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        if (pos < ctx.buf_end) { *pos++ = '?'; }
        return pos;
    }
};

using UnknownPattern = Pattern<UnknownField, Literal<": ">, Message>;

static_assert(pattern_fields_known_v<MinimalPattern>);
static_assert(pattern_fields_v<MinimalPattern> == bit(LogField::message));
static_assert(!pattern_needs_shared_time_v<MinimalPattern>);

static_assert(pattern_fields_known_v<DefaultPattern>);
static_assert(pattern_fields_v<DefaultPattern> ==
              (bit(LogField::time) | bit(LogField::message)));
static_assert(pattern_needs_shared_time_v<DefaultPattern>);

static_assert(pattern_fields_v<ThreadedPattern> ==
              (bit(LogField::time) | bit(LogField::thread_name) | bit(LogField::message)));
static_assert(pattern_needs_shared_time_v<ThreadedPattern>);

static_assert(pattern_fields_v<FullPattern> ==
              (bit(LogField::time) | bit(LogField::thread_id) |
               bit(LogField::source_location) | bit(LogField::message)));
static_assert(pattern_needs_shared_time_v<FullPattern>);

static_assert(pattern_fields_v<Pattern<>> == 0);
static_assert(pattern_fields_known_v<Pattern<>>);
static_assert(!pattern_needs_shared_time_v<Pattern<>>);

static_assert(pattern_fields_v<Pattern<Message>> == bit(LogField::message));
static_assert(!pattern_needs_shared_time_v<Pattern<Message>>);

static_assert(pattern_fields_v<Pattern<LogLevelField, Literal<"x">, Message>> ==
              bit(LogField::message));
static_assert(!pattern_needs_shared_time_v<Pattern<LogLevelField, Literal<"x">, Message>>);

static_assert(pattern_fields_v<Pattern<SourceLocation, Message>> ==
              (bit(LogField::source_location) | bit(LogField::message)));
static_assert(pattern_fields_v<Pattern<SourceLocationFull>> ==
              bit(LogField::source_location));
static_assert(pattern_fields_v<Pattern<LoggerName<"app">, Message>> ==
              (bit(LogField::logger_name) | bit(LogField::message)));
static_assert(pattern_fields_v<Pattern<ProcessId, Message>> ==
              (bit(LogField::process_id) | bit(LogField::message)));
static_assert(pattern_fields_v<Pattern<TimeFmt<"{}">>> == bit(LogField::time));

// 未知自定义 Field 必须保守声明全部可用字段，并且保留 full message/时间语义。
static_assert(!pattern_fields_known_v<UnknownPattern>);
static_assert(pattern_fields_v<UnknownPattern> == all_fields_mask);
static_assert(pattern_needs_shared_time_v<UnknownPattern>);
static_assert(field_required(pattern_fields_v<UnknownPattern>, LogField::message));

std::atomic<int> g_clock_calls {0};

void count_shared_clock() noexcept
{
    g_clock_calls.fetch_add(1, std::memory_order_relaxed);
}

struct ClockHookGuard
{
    ClockHookGuard()
    {
        g_clock_calls.store(0, std::memory_order_relaxed);
        ink_log_test_hook::on_shared_time_collect.store(&count_shared_clock,
                                                        std::memory_order_release);
    }

    ~ClockHookGuard()
    {
        ink_log_test_hook::on_shared_time_collect.store(nullptr, std::memory_order_release);
    }
};

} // namespace

TEST_CASE("Step06A MinimalPattern does not request shared batch clock",
          "[async][requirements][step06a]")
{
    ClockHookGuard guard;
    {
        std::string buf;
        auto logger = async_logger<"req_min_manual">() | ManualPump{} | MinimalPattern {} |
                      StringSink {buf};
        LOG_INFO(logger, "value {}", 7);
        logger.flush();
        REQUIRE(buf == "INFO: value 7\n");
        REQUIRE(g_clock_calls.load(std::memory_order_relaxed) == 0);
    }
    REQUIRE(g_clock_calls.load(std::memory_order_relaxed) == 0);

    // 后台 consume + flush_async + 析构 stop 路径都不取共享时间。
    {
        std::string buf;
        auto logger = async_logger<"req_min_bg">() | MinimalPattern {} | StringSink {buf};
        for (int i = 0; i < 50; ++i) { LOG_INFO(logger, "bg {}", i); }
        logger.flush();
        REQUIRE(buf.find("INFO: bg 0\n") != std::string::npos);
        REQUIRE(g_clock_calls.load(std::memory_order_relaxed) == 0);
    }
    REQUIRE(g_clock_calls.load(std::memory_order_relaxed) == 0);

    // Message-only / 空 Pattern 同样不需要时间。
    {
        std::string buf;
        auto logger = async_logger<"req_min_msgonly">() | ManualPump{} | Pattern<Message> {} |
                      StringSink {buf};
        LOG_INFO(logger, "plain");
        logger.flush();
        REQUIRE(buf == "plain\n");
        REQUIRE(g_clock_calls.load(std::memory_order_relaxed) == 0);
    }
    {
        std::string buf;
        auto logger = async_logger<"req_min_empty">() | ManualPump{} | Pattern<> {} |
                      StringSink {buf};
        LOG_INFO(logger, "ignored");
        logger.flush();
        REQUIRE(buf == "\n");
        REQUIRE(g_clock_calls.load(std::memory_order_relaxed) == 0);
    }
}

TEST_CASE("Step06A time-using patterns collect shared batch clock",
          "[async][requirements][step06a]")
{
    ClockHookGuard guard;
    {
        std::string buf;
        auto logger = async_logger<"req_default">() | ManualPump{} | DefaultPattern {} |
                      StringSink {buf};
        LOG_INFO(logger, "d");
        logger.flush();
        REQUIRE(!buf.empty());
        REQUIRE(buf.front() == '[');
        REQUIRE(buf.find("] [INFO] d\n") != std::string::npos);
        REQUIRE(g_clock_calls.load(std::memory_order_relaxed) >= 1);
    }

    g_clock_calls.store(0, std::memory_order_relaxed);
    {
        std::string buf;
        auto logger = async_logger<"req_full">() | ManualPump{} | FullPattern {} |
                      StringSink {buf};
        LOG_INFO(logger, "f");
        logger.flush();
        REQUIRE(!buf.empty());
        REQUIRE(buf.front() == '[');
        REQUIRE(buf.find(": f\n") != std::string::npos);
        REQUIRE(g_clock_calls.load(std::memory_order_relaxed) >= 1);
    }

    g_clock_calls.store(0, std::memory_order_relaxed);
    {
        std::string buf;
        auto logger = async_logger<"req_threaded">() | ManualPump{} | ThreadedPattern {} |
                      StringSink {buf};
        LOG_INFO(logger, "t");
        logger.flush();
        REQUIRE(buf.find("] t\n") != std::string::npos);
        REQUIRE(g_clock_calls.load(std::memory_order_relaxed) >= 1);
    }

    // 未知自定义 Field：保守策略需要时间与全部上下文，不能省略共享时间。
    g_clock_calls.store(0, std::memory_order_relaxed);
    {
        std::string buf;
        auto logger = async_logger<"req_unknown">() | ManualPump{} | UnknownPattern {} |
                      StringSink {buf};
        LOG_INFO(logger, "u");
        logger.flush();
        REQUIRE(buf.find("?: u\n") != std::string::npos);
        REQUIRE(g_clock_calls.load(std::memory_order_relaxed) >= 1);
    }
}

TEST_CASE("Step06A shared backend uses the same requirement decision for flush_all and stop",
          "[async][requirements][step06a]")
{
    using Sinks = SinkList<StringSink>;
    using Core = AsyncLoggerCore<Sinks>;
    using MinimalShared = AsyncLogger<MinimalPattern, Sinks, "req_shared_min">;
    using DefaultShared = AsyncLogger<DefaultPattern, Sinks, "req_shared_def">;

    ClockHookGuard guard;
    // ManualPump 的后端：flush_async()/stop() 走 flush_all()->flush_all_locked()。
    {
        std::string buf;
        Core::BackendConfig cfg {.manual_pump = true};
        ink_log::SharedBackend<Sinks> backend(cfg, StringSink {buf});
        MinimalShared logger {backend.core()};

        LOG_INFO(logger, "first");
        g_clock_calls.store(0, std::memory_order_relaxed);
        backend.core()->flush_async();
        REQUIRE(buf == "INFO: first\n");
        REQUIRE(g_clock_calls.load(std::memory_order_relaxed) == 0);

        LOG_INFO(logger, "second");
        backend.core()->stop();
        REQUIRE(buf == "INFO: first\nINFO: second\n");
        REQUIRE(g_clock_calls.load(std::memory_order_relaxed) == 0);
    }

    // 同样的路径换成 DefaultPattern：必须采集时间。
    {
        std::string buf;
        Core::BackendConfig cfg {.manual_pump = true};
        ink_log::SharedBackend<Sinks> backend(cfg, StringSink {buf});
        DefaultShared logger {backend.core()};

        LOG_INFO(logger, "first");
        g_clock_calls.store(0, std::memory_order_relaxed);
        backend.core()->flush_async();
        REQUIRE(buf.find("] [INFO] first\n") != std::string::npos);
        const int after_flush = g_clock_calls.load(std::memory_order_relaxed);
        REQUIRE(after_flush >= 1);

        LOG_INFO(logger, "second");
        backend.core()->stop();
        REQUIRE(buf.find("] [INFO] second\n") != std::string::npos);
        REQUIRE(g_clock_calls.load(std::memory_order_relaxed) > after_flush);
    }

    // 共享后端里 Minimal + Default 混合：保守地采集时间，输出都不变。
    {
        std::string buf;
        Core::BackendConfig cfg {.manual_pump = true};
        ink_log::SharedBackend<Sinks> backend(cfg, StringSink {buf});
        MinimalShared minimal {backend.core()};
        DefaultShared def {backend.core()};

        LOG_INFO(minimal, "min");
        LOG_INFO(def, "def");
        g_clock_calls.store(0, std::memory_order_relaxed);
        backend.core()->flush_async();
        REQUIRE(buf.find("INFO: min\n") != std::string::npos);
        REQUIRE(buf.find("] [INFO] def\n") != std::string::npos);
        REQUIRE(g_clock_calls.load(std::memory_order_relaxed) >= 1);
    }
}
