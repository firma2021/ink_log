#include <catch2/catch_test_macros.hpp>
#include "../log.hpp"

TEST_CASE("LogLevel enum values", "[log_level]")
{
    REQUIRE(static_cast<int>(LogLevel::trace) == 0);
    REQUIRE(static_cast<int>(LogLevel::debug) == 1);
    REQUIRE(static_cast<int>(LogLevel::info) == 2);
    REQUIRE(static_cast<int>(LogLevel::warn) == 3);
    REQUIRE(static_cast<int>(LogLevel::error) == 4);
}

TEST_CASE("level_name returns correct strings", "[log_level]")
{
    REQUIRE(level_name(LogLevel::trace) == "TRACE");
    REQUIRE(level_name(LogLevel::debug) == "DEBUG");
    REQUIRE(level_name(LogLevel::info) == "INFO");
    REQUIRE(level_name(LogLevel::warn) == "WARN");
    REQUIRE(level_name(LogLevel::error) == "ERROR");
}

TEST_CASE("level_color returns non-empty for all levels", "[log_level]")
{
    for (int i = 0; i <= 4; ++i)
    {
        auto color = level_color(static_cast<LogLevel>(i));
        REQUIRE_FALSE(color.empty());
    }
}

TEST_CASE("Color constants are valid escape sequences", "[log_level]")
{
    for (int i = 0; i <= 4; ++i)
    {
        auto color = level_color(static_cast<LogLevel>(i));
        REQUIRE(color.starts_with("\033["));
    }
    REQUIRE(color_reset().starts_with("\033["));
}
