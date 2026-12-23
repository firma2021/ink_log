#include "../log.hpp"
#include "test_sinks.hpp"

#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace
{

constexpr std::size_t kBufEnd = FormattedMsg::BUFFER_SIZE - 1;

std::string expected_message_bytes(std::string_view msg, std::size_t space)
{
    constexpr std::string_view marker = "...<truncated>";
    if (msg.size() <= space) { return std::string(msg); }
    const std::size_t budget = space > 0 ? space - 1 : 0;
    const std::size_t keep = budget > marker.size() ? budget - marker.size() : 0;
    const std::size_t marker_len = std::min(marker.size(), budget - keep);
    std::string out;
    out.append(msg.substr(0, keep));
    out.append(marker.substr(0, marker_len));
    return out;
}

std::string expected_minimal_line(std::string_view msg)
{
    std::string line = "INFO: ";
    line += expected_message_bytes(msg, kBufEnd - 6);
    if (line.size() < kBufEnd) { line.push_back('\n'); }
    return line;
}

struct AsyncFormatBoom
{};
std::atomic<int> g_boom_calls {0};
std::atomic<bool> g_boom_throw {false};

struct AsyncFormatGenerated
{
    std::size_t len = 0;
    char ch = 'z';
};
std::atomic<int> g_generated_calls {0};

// 自定义 Field：直接读取 ctx.msg.size()，验证自定义 Pattern 仍能看到完整消息长度。
struct AsyncMsgSizeField
{
    static char* format_to(char* pos, FormatContext& ctx) noexcept
    {
        const auto res = std::format_to_n(pos,
                                          static_cast<std::ptrdiff_t>(ctx.buf_end - pos),
                                          "len={}",
                                          ctx.msg.size());
        return pos + std::min(static_cast<std::ptrdiff_t>(res.size), ctx.buf_end - pos);
    }
};

using AsyncMsgSizePattern = Pattern<AsyncMsgSizeField, Literal<": ">, Message>;

} // namespace

template <>
struct std::formatter<AsyncFormatBoom, char> : std::formatter<std::string_view, char>
{
    template <typename FormatContext>
    auto format(const AsyncFormatBoom&, FormatContext& ctx) const
    {
        g_boom_calls.fetch_add(1, std::memory_order_relaxed);
        if (g_boom_throw.load(std::memory_order_relaxed))
        {
            throw std::runtime_error {"async step05b boom"};
        }
        return std::formatter<std::string_view, char>::format(
            std::string_view {"recovered"}, ctx);
    }
};

template <>
struct std::formatter<AsyncFormatGenerated, char> : std::formatter<std::string_view, char>
{
    template <typename FormatContext>
    auto format(const AsyncFormatGenerated& value, FormatContext& ctx) const
    {
        g_generated_calls.fetch_add(1, std::memory_order_relaxed);
        const std::string text(value.len, value.ch);
        return std::format_to(ctx.out(), "{}", std::string_view {text});
    }
};

TEST_CASE("Async macro and macro-free Minimal output match for all boundary lengths",
          "[async][format][step05b]")
{
    const std::vector<std::size_t> lengths {
        10, 64, 256, 1000, 1017, 1018, 1023, 1024, 1025, 2048, 8192};
    for (const std::size_t len : lengths)
    {
        const std::string payload(len, 'p');
        const std::string view_payload = payload;
        const std::string_view sv {view_payload};

        std::string macro_buf;
        {
            auto logger = async_logger<"async_fmt_macro">() | ManualPump{} |
                          MinimalPattern {} | StringSink {macro_buf};
            LOG_INFO(logger, "{}", sv);
            logger.flush();
        }
        std::string free_buf;
        {
            auto logger = async_logger<"async_fmt_free">() | ManualPump{} |
                          MinimalPattern {} | StringSink {free_buf};
            logger.info("{}", sv);
            logger.flush();
        }

        const std::string expected = expected_minimal_line(sv);
        REQUIRE(macro_buf == expected);
        REQUIRE(free_buf == expected);
        REQUIRE(macro_buf == free_buf);
        if (len > 1023) { REQUIRE(macro_buf.find("...<truncated>") != std::string::npos); }
        else
        {
            // 实际可用空间是 1017 字节，超过即出现截断标记。
            if (len > 1017) { REQUIRE(macro_buf.find("...<truncated>") != std::string::npos); }
        }
    }
}

TEST_CASE("Async DefaultPattern and FullPattern preserve truncation structure",
          "[async][format][step05b]")
{
    auto check_pattern = [](auto make_logger, const std::string& payload)
    {
        std::string captured;
        auto logger = make_logger(captured);
        LOG_INFO(logger, "{}", std::string_view {payload});
        logger.flush();
        REQUIRE(!captured.empty());
        REQUIRE(captured.size() <= kBufEnd);
        REQUIRE(captured.front() == '[');
        REQUIRE(captured.back() == '\n');
        if (payload.size() > 1023)
        {
            REQUIRE(captured.ends_with("...<truncated>\n"));
        }
        else
        {
            REQUIRE(captured.find(payload.substr(0, 16)) != std::string::npos);
        }
    };

    for (const std::size_t len : {std::size_t {10}, std::size_t {256}, std::size_t {2048},
                                  std::size_t {8192}})
    {
        const std::string payload(len, 'q');
        check_pattern(
            [](std::string& buf)
            {
                return async_logger<"async_fmt_default">() | ManualPump{} |
                       DefaultPattern {} | StringSink {buf};
            },
            payload);
        check_pattern(
            [](std::string& buf)
            {
                return async_logger<"async_fmt_full">() | ManualPump{} |
                       FullPattern {} | StringSink {buf};
            },
            payload);
    }
}

TEST_CASE("Async custom Pattern field still sees full message size",
          "[async][format][step05b]")
{
    for (const std::size_t len : {std::size_t {512}, std::size_t {2048}, std::size_t {8192}})
    {
        const std::string payload(len, 'x');
        std::string captured;
        auto logger = async_logger<"async_fmt_custom">() | ManualPump{} |
                      AsyncMsgSizePattern {} | StringSink {captured};
        LOG_INFO(logger, "{}", std::string_view {payload});
        logger.flush();

        const std::string prefix = "len=" + std::to_string(len) + ": ";
        REQUIRE(captured.starts_with(prefix));
        if (len > 1023) { REQUIRE(captured.ends_with("...<truncated>\n")); }
        else { REQUIRE(captured.ends_with("\n")); }
    }
}

TEST_CASE("Async string arguments are snapshots taken at submission time",
          "[async][format][step05b]")
{
    std::string payload(64, 's');
    const std::string original = payload;
    std::string captured;
    auto logger = async_logger<"async_fmt_snapshot">() | ManualPump{} | MinimalPattern {} |
                  StringSink {captured};

    LOG_INFO(logger, "{}", std::string_view {payload});
    LOG_INFO(logger, "{}", payload);
    LOG_INFO(logger, "{}", payload.c_str());

    payload.assign(64, 'X'); // 在 poll 之前修改源数据
    logger.flush();

    std::string expected;
    for (int i = 0; i < 3; ++i) { expected += expected_minimal_line(original); }
    REQUIRE(captured == expected);
}

TEST_CASE("Async custom formatter is invoked exactly once per message and exceptions are clean",
          "[async][format][step05b]")
{
    // 异常：不写半条消息，错误回调收到，之后可恢复。
    {
        std::string captured;
        std::string errors;
        auto logger = async_logger<"async_fmt_boom">() | ManualPump{} | MinimalPattern {} |
                      StringSink {captured};
        logger.set_error_handler([&](std::string_view msg) { errors.append(msg); });

        g_boom_calls.store(0, std::memory_order_relaxed);
        g_boom_throw.store(true, std::memory_order_relaxed);
        LOG_INFO(logger, "{}", AsyncFormatBoom {});
        logger.flush();
        REQUIRE(g_boom_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(captured.empty());
        REQUIRE(errors.find("async step05b boom") != std::string::npos);

        g_boom_throw.store(false, std::memory_order_relaxed);
        LOG_INFO(logger, "{}", AsyncFormatBoom {});
        logger.flush();
        REQUIRE(g_boom_calls.load(std::memory_order_relaxed) == 2);
        REQUIRE(captured == expected_minimal_line("recovered"));
    }

    // 格式化长输出时 formatter 仍只调用一次（不能先探测再重格式化）。
    {
        for (const std::size_t len : {std::size_t {10}, std::size_t {1024},
                                      std::size_t {1025}, std::size_t {2048},
                                      std::size_t {8192}})
        {
            std::string captured;
            auto logger = async_logger<"async_fmt_gen">() | ManualPump{} | MinimalPattern {} |
                          StringSink {captured};
            g_generated_calls.store(0, std::memory_order_relaxed);
            LOG_INFO(logger, "{}", AsyncFormatGenerated {len, 'z'});
            logger.flush();
            REQUIRE(g_generated_calls.load(std::memory_order_relaxed) == 1);
            REQUIRE(captured == expected_minimal_line(std::string(len, 'z')));
        }
    }
}

TEST_CASE("Async background delivery preserves message order and newline",
          "[async][format][step05b]")
{
    std::string captured;
    auto logger = async_logger<"async_fmt_bg">() | MinimalPattern {} | StringSink {captured};
    for (int i = 0; i < 200; ++i) { LOG_INFO(logger, "line {}", i); }
    logger.flush();
    std::string expected;
    for (int i = 0; i < 200; ++i) { expected += expected_minimal_line(std::format("line {}", i)); }
    REQUIRE(captured == expected);
}
