#include "../log.hpp"
#include "test_sinks.hpp"

#include <barrier>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdio>
#include <format>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
    #include <unistd.h>
#endif

namespace
{

// 过滤前不格式化：任何格式化调用都会递增计数
struct Step05FormatCounted
{
    int value = 0;
    inline static int calls = 0;
};

struct Step05FlushState
{
    std::size_t writes = 0;
    std::size_t flushes = 0;
    std::string out;
};

class Step05FlushCountingSink
{
public:
    Step05FlushCountingSink() = default;
    explicit Step05FlushCountingSink(Step05FlushState& state) : state_(&state) {}

    template <LogLevel Level>
    void write(const FormattedMsg& msg, ErrorHandler)
    {
        if (state_ != nullptr)
        {
            ++state_->writes;
            state_->out.append(msg.view());
        }
    }

    void write(const FormattedMsg& msg, ErrorHandler handler)
    { write<LogLevel::info>(msg, handler); }

    void flush(ErrorHandler)
    {
        if (state_ != nullptr) { ++state_->flushes; }
    }

private:
    Step05FlushState* state_ = nullptr;
};

// 不持有内部锁：ThreadSafe::True 的 SyncLogger 必须在 Sink 写出期间持锁，
// 因此并发 append 不会交错。
struct Step05Lines
{
    std::string out;
};

class Step05LineSink
{
public:
    Step05LineSink() = default;
    explicit Step05LineSink(Step05Lines& lines) : lines_(&lines) {}

    template <LogLevel Level>
    void write(const FormattedMsg& msg, ErrorHandler)
    {
        if (lines_ != nullptr) { lines_->out.append(msg.view()); }
    }

    void write(const FormattedMsg& msg, ErrorHandler handler)
    { write<LogLevel::info>(msg, handler); }

    void flush(ErrorHandler) {}

private:
    Step05Lines* lines_ = nullptr;
};

// Sink 回调重入：验证外层消息在回调期间保持完整有效（不会被内层格式化破坏）
struct Step05ReentryState
{
    std::function<void()> hook;
    std::string collected;
    std::string outer_before;
    std::string outer_after;
};

class Step05ReentrantSink
{
public:
    Step05ReentrantSink() = default;
    explicit Step05ReentrantSink(Step05ReentryState& state) : state_(&state) {}

    template <LogLevel Level>
    void write(const FormattedMsg& msg, ErrorHandler)
    {
        if (state_ == nullptr) { return; }
        if (state_->hook)
        {
            auto hook = std::move(state_->hook);
            state_->hook = nullptr;
            state_->outer_before.assign(msg.view());
            hook(); // 重入同一 sync logger 输出另一条消息
            state_->outer_after.assign(msg.view());
        }
        state_->collected.append(msg.view());
    }

    void write(const FormattedMsg& msg, ErrorHandler handler)
    { write<LogLevel::info>(msg, handler); }

    void flush(ErrorHandler) {}

private:
    Step05ReentryState* state_ = nullptr;
};

// 自定义 Pattern 字段：记录交给 Pattern 的完整消息长度
struct Step05MsgLenField
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        const auto result = std::format_to_n(pos,
                                              ctx.buf_end - pos,
                                              "len={} ",
                                              ctx.msg.size());
        return result.out;
    }
};

using Step05MsgLenPattern = Pattern<Step05MsgLenField, Literal<": ">, Message>;

struct Step05Thrower
{};

// 不提供 impl_view 的自定义 logger：验证宏分发仍兼容原有 impl(std::string)
struct Step05LegacyLogger
{
    static constexpr bool is_async_engine = false;

    template <LogLevel Level>
    bool should_log(std::string_view, SourceLocData) const
    { return true; }

    template <LogLevel Level>
    void impl(SourceLocData, std::string msg)
    {
        received.append(msg);
        received.push_back('\n');
    }

    std::string received;
};

#if defined(__unix__) || defined(__APPLE__)
template <typename Fn>
std::string capture_stdout(Fn&& fn)
{
    std::fflush(stdout);
    const int saved = ::dup(fileno(stdout));
    REQUIRE(saved >= 0);
    FILE* tmp = std::tmpfile();
    REQUIRE(tmp != nullptr);
    const int tmp_fd = fileno(tmp);
    REQUIRE(tmp_fd >= 0);
    REQUIRE(::dup2(tmp_fd, fileno(stdout)) >= 0);

    fn();
    std::fflush(stdout);

    REQUIRE(::dup2(saved, fileno(stdout)) >= 0);
    ::close(saved);

    std::rewind(tmp);
    std::string captured;
    char chunk[512];
    for (;;)
    {
        const std::size_t n = std::fread(chunk, 1, sizeof(chunk), tmp);
        if (n == 0) { break; }
        captured.append(chunk, n);
    }
    std::fclose(tmp);
    return captured;
}
#endif

} // namespace

template <>
struct std::formatter<Step05FormatCounted>
{
    constexpr auto parse(std::format_parse_context& ctx) { return ctx.begin(); }

    auto format(const Step05FormatCounted& value, std::format_context& ctx) const
    {
        ++Step05FormatCounted::calls;
        return std::format_to(ctx.out(), "FC{}", value.value);
    }
};

template <>
struct std::formatter<Step05Thrower> : std::formatter<std::string_view>
{
    template <typename Context>
    auto format(const Step05Thrower&, Context& ctx) const -> decltype(ctx.out())
    {
        throw std::runtime_error {"step05 formatter boom"};
    }
};

// ============================================================
// 宏与无宏输出逐字节一致
// ============================================================

TEST_CASE("Macro and macro-free sync output are byte-identical", "[sync][format][step05]")
{
    std::string macro_buf;
    std::string free_buf;
    auto macro_logger = sync_logger<ThreadSafe::False, "eq_macro">() | MinimalPattern {} |
                        MinLevel {LogLevel::trace} | StringSink {macro_buf};
    auto free_logger = sync_logger<ThreadSafe::False, "eq_free">() | MinimalPattern {} |
                       MinLevel {LogLevel::trace} | StringSink {free_buf};

    const std::string long_payload(2048, 'L');
    const std::string payload64(64, 'x');
    const std::string payload256(256, 'y');

    LOG_TRACE(macro_logger, "plain text");
    free_logger.trace("plain text");

    LOG_DEBUG(macro_logger, "int {}", 42);
    free_logger.debug("int {}", 42);

    LOG_INFO(macro_logger, "double {} {}", 1.5, 2);
    free_logger.info("double {} {}", 1.5, 2);

    LOG_WARN(macro_logger, "short {}", "text");
    free_logger.warn("short {}", "text");

    LOG_ERROR(macro_logger, "str64 {}", payload64);
    free_logger.error("str64 {}", payload64);

    LOG_ERROR(macro_logger, "str256 {}", payload256);
    free_logger.error("str256 {}", payload256);

    LOG_INFO(macro_logger, "long {}", long_payload);
    free_logger.info("long {}", long_payload);

    // 纯文本无参路径（无宏直接使用视图，宏走格式化固定缓冲）
    LOG_INFO(macro_logger, "pure text message");
    free_logger.info("pure text message");

    REQUIRE(macro_buf == free_buf);
    REQUIRE(macro_buf.find("<truncated>") != std::string::npos);
    REQUIRE(macro_buf.find("INFO: pure text message\n") != std::string::npos);

    // 每个等级都在两边出现
    REQUIRE(macro_buf.find("TRACE: plain text\n") != std::string::npos);
    REQUIRE(macro_buf.find("DEBUG: int 42\n") != std::string::npos);
    REQUIRE(macro_buf.find("WARN: short text\n") != std::string::npos);
}

TEST_CASE("Sync macro fixed-buffer boundary keeps complete output", "[sync][format][step05]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::False, "boundary">() | MinimalPattern {} |
                  StringSink {buf};

    // 1000B 消息 + "INFO: " 6B + 换行 = 1007B，完整输出
    const std::string fits(1000, 'a');
    LOG_INFO(logger, "{}", fits);
    REQUIRE(buf == "INFO: " + fits + "\n");
    REQUIRE(buf.find("<truncated>") == std::string::npos);

    buf.clear();
    // 1025B 超过格式化固定缓冲（1024B），回退到拥有型字符串，
    // 仍由 FormattedMsg 按既有 ...<truncated> 策略显式截断。
    const std::string overflow(1025, 'b');
    LOG_INFO(logger, "{}", overflow);
    REQUIRE(buf.ends_with("...<truncated>\n"));
    REQUIRE(buf.size() == 1023);
    REQUIRE(buf.starts_with("INFO: "));
    REQUIRE(buf.find(std::string(1001, 'b')) != std::string::npos);

    buf.clear();
    // 纯文本无宏路径：直接使用视图，仍完整落盘（短）/显式截断（长）
    const std::string short_text(21, 's');
    logger.info(FormatWithLocation {std::string_view {short_text}});
    REQUIRE(buf == "INFO: " + short_text + "\n");

    buf.clear();
    const std::string long_text(2048, 'c');
    logger.info(FormatWithLocation {std::string_view {long_text}});
    REQUIRE(buf.ends_with("...<truncated>\n"));
    REQUIRE(buf.size() == 1023);
}

TEST_CASE("Macro fixed-buffer overflow fallback preserves full message for custom Pattern",
          "[sync][format][step05]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::False, "fallback">() | Step05MsgLenPattern {} |
                  StringSink {buf};

    const std::string long_payload(1500, 'm');
    LOG_INFO(logger, "{}", long_payload);

    // 若回退时只传了 1024B 截断视图，这里会是 len=1024
    REQUIRE(buf.find("len=1500 ") != std::string::npos);
    REQUIRE(buf.find("<truncated>") != std::string::npos);
    REQUIRE(buf.ends_with('\n'));
}

TEST_CASE("Custom logger without impl_view keeps legacy impl(std::string) dispatch",
          "[sync][format][step05]")
{
    Step05LegacyLogger logger;
    LOG_INFO(logger, "legacy {}", 7);
    REQUIRE(logger.received == "legacy 7\n");
}

// ============================================================
// 过滤、等级与格式化副作用
// ============================================================

TEST_CASE("Sync filters run before formatting on both macro and macro-free paths",
          "[sync][filter][step05]")
{
    std::string buf;
    int filter_calls = 0;
    bool allow = false;
    Step05FormatCounted::calls = 0;

    auto logger = sync_logger<ThreadSafe::False, "filt">() | MinimalPattern {} |
                  MinLevel {LogLevel::warn} |
                  Filter {[&](const RecordInfo& info)
                          {
                              ++filter_calls;
                              REQUIRE(info.format_string.find("{}") != std::string_view::npos);
                              return allow;
                          }} |
                  StringSink {buf};

    // MinLevel 在 Filter 与格式化之前短路
    LOG_INFO(logger, "drop {}", Step05FormatCounted {1});
    REQUIRE(filter_calls == 0);
    REQUIRE(Step05FormatCounted::calls == 0);
    REQUIRE(buf.empty());

    // Filter 拒绝：谓词执行一次，格式化未发生
    LOG_WARN(logger, "deny {}", Step05FormatCounted {2});
    REQUIRE(filter_calls == 1);
    REQUIRE(Step05FormatCounted::calls == 0);
    REQUIRE(buf.empty());

    // Filter 通过：格式化发生一次
    allow = true;
    LOG_WARN(logger, "pass {}", Step05FormatCounted {3});
    REQUIRE(filter_calls == 2);
    REQUIRE(Step05FormatCounted::calls == 1);
    REQUIRE(buf == "WARN: pass FC3\n");

    // 无宏路径同样先过滤再 vformat；过滤拒绝时不触发 formatter
    Step05FormatCounted::calls = 0;
    allow = false;
    logger.warn("deny free {}", Step05FormatCounted {4});
    REQUIRE(filter_calls == 3);
    REQUIRE(Step05FormatCounted::calls == 0);

    allow = true;
    logger.warn("pass free {}", Step05FormatCounted {5});
    REQUIRE(filter_calls == 4);
    REQUIRE(Step05FormatCounted::calls == 1);
    REQUIRE(buf.ends_with("WARN: pass free FC5\n"));
}

TEST_CASE("Sync levels filter both paths consistently", "[sync][level][step05]")
{
    std::string macro_buf;
    std::string free_buf;
    auto macro_logger = sync_logger<ThreadSafe::False, "lvl_macro">() | MinimalPattern {} |
                        StringSink {macro_buf};
    auto free_logger = sync_logger<ThreadSafe::False, "lvl_free">() | MinimalPattern {} |
                       StringSink {free_buf};

    macro_logger.set_level(LogLevel::error);
    free_logger.set_level(LogLevel::error);
    LOG_WARN(macro_logger, "no {}", 1);
    free_logger.warn("no {}", 1);
    LOG_ERROR(macro_logger, "yes {}", 2);
    free_logger.error("yes {}", 2);
    REQUIRE(macro_buf == "ERROR: yes 2\n");
    REQUIRE(free_buf == macro_buf);

    macro_logger.set_level(LogLevel::trace);
    free_logger.set_level(LogLevel::trace);
    LOG_TRACE(macro_logger, "on {}", 3);
    free_logger.trace("on {}", 3);
    REQUIRE(macro_buf.ends_with("TRACE: on 3\n"));
    REQUIRE(free_buf == macro_buf);
}

// ============================================================
// 格式化异常语义
// ============================================================

TEST_CASE("Sync formatter exceptions propagate and leave logger usable",
          "[sync][exception][step05]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::False, "exc">() | MinimalPattern {} | StringSink {buf};

    bool threw = false;
    std::string what;
    try
    {
        Step05Thrower value;
        LOG_INFO(logger, "boom {}", value);
    }
    catch (const std::runtime_error& e)
    {
        threw = true;
        what = e.what();
    }
    REQUIRE(threw);
    REQUIRE(what == "step05 formatter boom");
    REQUIRE(buf.empty());

    LOG_INFO(logger, "recovered {}", 1);
    REQUIRE(buf == "INFO: recovered 1\n");

    buf.clear();
    threw = false;
    try
    {
        Step05Thrower value;
        logger.info("boom {}", value);
    }
    catch (const std::runtime_error& e)
    {
        threw = true;
        what = e.what();
    }
    REQUIRE(threw);
    REQUIRE(what == "step05 formatter boom");
    REQUIRE(buf.empty());

    logger.info("fine {}", 2);
    REQUIRE(buf == "INFO: fine 2\n");
}

TEST_CASE("Macro-free invalid runtime format throws std::format_error",
          "[sync][exception][step05]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::False, "badfmt">() | MinimalPattern {} |
                  StringSink {buf};

    bool threw = false;
    try
    {
        logger.info(FormatWithLocation {std::string_view {"bad {"}}, 1);
    }
    catch (const std::format_error&)
    {
        threw = true;
    }
    REQUIRE(threw);
    REQUIRE(buf.empty());

    logger.info("fine {}", 2);
    REQUIRE(buf == "INFO: fine 2\n");
}

// ============================================================
// 并发与单线程输出完整性
// ============================================================

TEST_CASE("SyncLogger ThreadSafe::True concurrent output never interleaves",
          "[sync][thread][step05]")
{
    constexpr int kThreads = 8;
    constexpr int kPerThread = 2000;

    Step05Lines lines;
    auto logger = sync_logger<ThreadSafe::True, "mt_lines">() | MinimalPattern {} |
                  Step05LineSink {lines};

    std::barrier start(kThreads);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back(
            [&, t]
            {
                start.arrive_and_wait();
                for (int i = 0; i < kPerThread; ++i)
                {
                    LOG_INFO(logger, "t{} i={}", t, i);
                }
            });
    }
    for (auto& th : threads) { th.join(); }
    logger.flush();

    std::size_t lines_count = 0;
    std::vector<int> seen(kThreads, 0);
    std::size_t pos = 0;
    while (pos < lines.out.size())
    {
        const auto nl = lines.out.find('\n', pos);
        REQUIRE(nl != std::string::npos);
        const std::string_view line = std::string_view(lines.out).substr(pos, nl - pos);
        REQUIRE(line.starts_with("INFO: t"));
        const auto space = line.find(' ', 6);
        REQUIRE(space != std::string_view::npos);
        const std::string_view left = line.substr(6, space - 6); // "t{id}"
        REQUIRE(left.starts_with('t'));
        const int tid = std::stoi(std::string(left.substr(1)));
        REQUIRE(line.substr(space + 1).starts_with("i="));
        const int idx = std::stoi(std::string(line.substr(space + 3)));
        REQUIRE(tid >= 0);
        REQUIRE(tid < kThreads);
        REQUIRE(idx >= 0);
        REQUIRE(idx < kPerThread);
        ++seen[static_cast<std::size_t>(tid)];
        ++lines_count;
        REQUIRE(line.size() < 64);
        pos = nl + 1;
    }
    REQUIRE(lines_count == static_cast<std::size_t>(kThreads) * kPerThread);
    for (int t = 0; t < kThreads; ++t) { REQUIRE(seen[static_cast<std::size_t>(t)] == kPerThread); }
}

TEST_CASE("Sync Sink callback reentry does not corrupt outer message",
          "[sync][thread][reentry][step05]")
{
    Step05ReentryState state;
    auto logger = sync_logger<ThreadSafe::False, "reentry">() | MinimalPattern {} |
                  Step05ReentrantSink {state};
    state.hook = [&logger]() { LOG_INFO(logger, "inner {}", 7); };

    LOG_INFO(logger, "outer {}", 42);

    REQUIRE(state.outer_before == "INFO: outer 42\n");
    REQUIRE(state.outer_after == state.outer_before);
    REQUIRE(state.collected == "INFO: inner 7\nINFO: outer 42\n");
}

TEST_CASE("SyncLogger ThreadSafe::False single-thread output is complete",
          "[sync][thread][step05]")
{
    std::string buf;
    auto logger = sync_logger<ThreadSafe::False, "st_lines">() | MinimalPattern {} |
                  StringSink {buf};
    for (int i = 0; i < 200; ++i) { LOG_INFO(logger, "row {}", i); }

    std::string expected;
    for (int i = 0; i < 200; ++i) { expected += "INFO: row " + std::to_string(i) + "\n"; }
    REQUIRE(buf == expected);
}

// ============================================================
// flush_on / flush_every
// ============================================================

TEST_CASE("Sync flush_on triggers flush at threshold without changing output",
          "[sync][flush][step05]")
{
    Step05FlushState state;
    auto logger = sync_logger<ThreadSafe::False, "flush_on">() | MinimalPattern {} |
                  FlushOn {LogLevel::warn} | Step05FlushCountingSink {state};

    LOG_INFO(logger, "info {}", 1);
    REQUIRE(state.writes == 1);
    REQUIRE(state.flushes == 0);

    LOG_WARN(logger, "warn {}", 2);
    REQUIRE(state.writes == 2);
    REQUIRE(state.flushes == 1);

    LOG_ERROR(logger, "error {}", 3);
    REQUIRE(state.writes == 3);
    REQUIRE(state.flushes == 2);

    REQUIRE(state.out == "INFO: info 1\nWARN: warn 2\nERROR: error 3\n");

    state.flushes = 0;
    logger.set_flush_on(std::nullopt);
    LOG_ERROR(logger, "manual only");
    REQUIRE(state.flushes == 0);
    logger.flush();
    REQUIRE(state.flushes == 1);
}

TEST_CASE("Sync flush_every counts writes and preserves all messages",
          "[sync][flush][step05]")
{
    Step05FlushState state;
    auto logger = sync_logger<ThreadSafe::False, "flush_every">() | MinimalPattern {} |
                  FlushEvery {3} | Step05FlushCountingSink {state};

    for (int i = 0; i < 7; ++i)
    {
        LOG_INFO(logger, "item {}", i);
        const std::size_t expected_flushes = static_cast<std::size_t>(i + 1) / 3;
        REQUIRE(state.flushes == expected_flushes);
    }
    REQUIRE(state.writes == 7);
    REQUIRE(state.flushes == 2);
    REQUIRE(state.out.find("INFO: item 0\n") != std::string::npos);
    REQUIRE(state.out.find("INFO: item 6\n") != std::string::npos);

    logger.flush();
    REQUIRE(state.flushes == 3);
}

// ============================================================
// ConsoleSink 颜色与多行输出
// ============================================================

#if defined(__unix__) || defined(__APPLE__)
TEST_CASE("ConsoleSink color and multiline output unchanged after sync format path",
          "[sync][console][step05]")
{
    const std::string color(level_color(LogLevel::info));
    const std::string reset(color_reset());

    const std::string captured = capture_stdout(
        []
        {
            auto logger = sync_logger<ThreadSafe::False, "console_step05">() | MinimalPattern {} |
                          ConsoleSink {ConsoleSink::ColorMode::Always,
                                       ConsoleSink::ColorStyle::HeaderOnly};
            LOG_INFO(logger, "line1\nline2");
            LOG_INFO(logger, "plain");
            logger.flush();
        });

    const std::string expected = color + "INFO: " + reset + "line1\n" + color + "INFO: " +
                                 reset + "line2\n" + color + "INFO: " + reset + "plain\n";
    REQUIRE(captured == expected);
}

TEST_CASE("ConsoleSink WholeLine color on multiline unchanged", "[sync][console][step05]")
{
    const std::string color(level_color(LogLevel::warn));
    const std::string reset(color_reset());
    const std::string captured = capture_stdout(
        []
        {
            auto logger = sync_logger<ThreadSafe::False, "console_whole">() | MinimalPattern {} |
                          ConsoleSink {ConsoleSink::ColorMode::Always,
                                       ConsoleSink::ColorStyle::WholeLine};
            LOG_WARN(logger, "a\nb");
            logger.flush();
        });
    const std::string expected = color + "WARN: " + "a\n" + reset + color + "WARN: " + "b\n" +
                                 reset;
    REQUIRE(captured == expected);
}
#endif
