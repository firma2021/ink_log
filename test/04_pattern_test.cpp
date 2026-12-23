#include "../log.hpp"
#include <catch2/catch_test_macros.hpp>

TEST_CASE("LogLevelField::format_to", "[pattern]")
{
    char buf[32];
    int header_len = 0;
    FormatContext ctx {buf, buf + sizeof(buf), LogLevel::info, level_name(LogLevel::info), "", SourceLocData(std::string_view("")), "", header_len};
    auto end = LogLevelField::format_to(buf, ctx);
    std::string_view result(buf, static_cast<std::size_t>(end - buf));
    REQUIRE(result == "INFO");
}

TEST_CASE("Time::format_to produces 23-char output", "[pattern]")
{
    char buf[64];
    int header_len = 0;
    FormatContext ctx {buf, buf + sizeof(buf), LogLevel::info, "INFO", "", SourceLocData(std::string_view("")), "", header_len};
    auto end = Time::format_to(buf, ctx);
    std::size_t len = static_cast<std::size_t>(end - buf);
    REQUIRE(len == 23);
}

TEST_CASE("Message::format_to", "[pattern]")
{
    char buf[64];
    int header_len = 0;
    FormatContext ctx {buf, buf + sizeof(buf), LogLevel::info, "INFO", "hello world", SourceLocData(std::string_view("")), "", header_len};
    auto end = Message::format_to(buf, ctx);
    std::string_view result(buf, static_cast<std::size_t>(end - buf));
    REQUIRE(result == "hello world");
    REQUIRE(header_len == 0); // Message 是第一个字段，header_len = pos - base = 0
}

TEST_CASE("Literal::format_to", "[pattern]")
{
    char buf[64];
    int header_len = 0;
    FormatContext ctx {buf, buf + sizeof(buf), LogLevel::info, "INFO", "", SourceLocData(std::string_view("")), "", header_len};
    auto end = Literal<"[">::format_to(buf, ctx);
    std::string_view result(buf, static_cast<std::size_t>(end - buf));
    REQUIRE(result == "[");
}

TEST_CASE("LoggerName::format_to", "[pattern]")
{
    char buf[64];
    int header_len = 0;
    FormatContext ctx {buf, buf + sizeof(buf), LogLevel::info, "INFO", "", SourceLocData(std::string_view("")), "mylog", header_len};
    auto end = LoggerName<"mylog">::format_to(buf, ctx);
    std::string_view result(buf, static_cast<std::size_t>(end - buf));
    REQUIRE(result == "mylog");
}

TEST_CASE("SourceLocation::format_to", "[pattern]")
{
    char buf[256];
    int header_len = 0;
    FormatContext ctx {buf, buf + sizeof(buf), LogLevel::info, "INFO", "", SourceLocData(std::string_view("main.cpp:42:10 in test")), "", header_len};
    auto end = SourceLocation::format_to(buf, ctx);
    std::string_view result(buf, static_cast<std::size_t>(end - buf));
    REQUIRE(result == "main.cpp:42:10 in test");
}

TEST_CASE("format_pattern MinimalPattern", "[pattern]")
{
    char buf[256];
    int header_len = -1;
    FormatContext ctx {buf, buf + sizeof(buf), LogLevel::warn, level_name(LogLevel::warn), "test message", SourceLocData(std::string_view("")), "", header_len};
    auto end = format_pattern(buf, ctx, MinimalPattern {});
    std::string_view result(buf, static_cast<std::size_t>(end - buf));
    REQUIRE(result == "WARN: test message");
    REQUIRE(header_len == 6); // "WARN: " 的长度
}

TEST_CASE("format_pattern DefaultPattern starts with [ and contains level", "[pattern]")
{
    char buf[256];
    int header_len = -1;
    FormatContext ctx {buf, buf + sizeof(buf), LogLevel::error, level_name(LogLevel::error), "err", SourceLocData(std::string_view("")), "", header_len};
    auto end = format_pattern(buf, ctx, DefaultPattern {});
    std::string_view result(buf, static_cast<std::size_t>(end - buf));
    REQUIRE(result.starts_with("["));
    REQUIRE(result.find("ERROR") != std::string_view::npos);
    REQUIRE(result.ends_with("err"));
}

TEST_CASE("format_pattern FullPattern contains ThreadId and SourceLocation", "[pattern]")
{
    char buf[512];
    int header_len = -1;
    FormatContext ctx {buf, buf + sizeof(buf), LogLevel::info, level_name(LogLevel::info), "msg", SourceLocData(std::string_view("loc:1:1 in f")), "", header_len};
    auto end = format_pattern(buf, ctx, FullPattern {});
    std::string_view result(buf, static_cast<std::size_t>(end - buf));
    REQUIRE(result.find("INFO") != std::string_view::npos);
    REQUIRE(result.find("loc:1:1 in f") != std::string_view::npos);
    REQUIRE(result.ends_with("msg"));
}

TEST_CASE("format_pattern with LoggerName", "[pattern]")
{
    using MyPattern = Pattern<LoggerName<"app">, Literal<": ">, Message>;
    char buf[256];
    int header_len = -1;
    FormatContext ctx {buf, buf + sizeof(buf), LogLevel::info, level_name(LogLevel::info), "hello", SourceLocData(std::string_view("")), "app", header_len};
    auto end = format_pattern(buf, ctx, MyPattern {});
    std::string_view result(buf, static_cast<std::size_t>(end - buf));
    REQUIRE(result == "app: hello");
    REQUIRE(header_len == 5); // "app: " = 5 chars
}

TEST_CASE("format_pattern header_len correctness", "[pattern]")
{
    char buf[256];
    int header_len = -1;
    FormatContext ctx {buf, buf + sizeof(buf), LogLevel::info, level_name(LogLevel::info), "hello", SourceLocData(std::string_view("")), "", header_len};
    auto end = format_pattern(buf, ctx, MinimalPattern {});
    std::string_view result(buf, static_cast<std::size_t>(end - buf));

    std::string_view header(buf, static_cast<std::size_t>(header_len));
    REQUIRE(header == "INFO: ");
    REQUIRE(result.substr(static_cast<std::size_t>(header_len)) == "hello");
}
