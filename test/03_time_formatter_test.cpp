#include <catch2/catch_test_macros.hpp>
#include "../log.hpp"

TEST_CASE("TimeFormatter::twoDigits", "[time_formatter]")
{
    char buf[2];
    TimeFormatter::twoDigits(buf, 0);
    REQUIRE(std::string_view(buf, 2) == "00");

    TimeFormatter::twoDigits(buf, 5);
    REQUIRE(std::string_view(buf, 2) == "05");

    TimeFormatter::twoDigits(buf, 42);
    REQUIRE(std::string_view(buf, 2) == "42");

    TimeFormatter::twoDigits(buf, 99);
    REQUIRE(std::string_view(buf, 2) == "99");
}

TEST_CASE("TimeFormatter::threeDigits", "[time_formatter]")
{
    char buf[3];
    TimeFormatter::threeDigits(buf, 0);
    REQUIRE(std::string_view(buf, 3) == "000");

    TimeFormatter::threeDigits(buf, 5);
    REQUIRE(std::string_view(buf, 3) == "005");

    TimeFormatter::threeDigits(buf, 42);
    REQUIRE(std::string_view(buf, 3) == "042");

    TimeFormatter::threeDigits(buf, 999);
    REQUIRE(std::string_view(buf, 3) == "999");
}

TEST_CASE("TimeFormatter::fourDigits", "[time_formatter]")
{
    char buf[4];
    TimeFormatter::fourDigits(buf, 2024);
    REQUIRE(std::string_view(buf, 4) == "2024");

    TimeFormatter::fourDigits(buf, 1970);
    REQUIRE(std::string_view(buf, 4) == "1970");

    TimeFormatter::fourDigits(buf, 9999);
    REQUIRE(std::string_view(buf, 4) == "9999");
}

TEST_CASE("TimeFormatter::twoDigits out of range", "[time_formatter]")
{
    char buf[2];
    TimeFormatter::twoDigits(buf, -1);
    REQUIRE(std::string_view(buf, 2) == "??");

    TimeFormatter::twoDigits(buf, 100);
    REQUIRE(std::string_view(buf, 2) == "??");
}

TEST_CASE("TimeFormatter::threeDigits out of range", "[time_formatter]")
{
    char buf[3];
    TimeFormatter::threeDigits(buf, -1);
    REQUIRE(std::string_view(buf, 3) == "???");

    TimeFormatter::threeDigits(buf, 1000);
    REQUIRE(std::string_view(buf, 3) == "???");
}

TEST_CASE("TimeFormatter::fourDigits out of range", "[time_formatter]")
{
    char buf[4];
    TimeFormatter::fourDigits(buf, -1);
    REQUIRE(std::string_view(buf, 4) == "????");

    TimeFormatter::fourDigits(buf, 10000);
    REQUIRE(std::string_view(buf, 4) == "????");
}

TEST_CASE("TimeFormatter::format_to output length", "[time_formatter]")
{
    char buf[64];
    auto now = std::chrono::system_clock::now();
    auto end = TimeFormatter::format_to(buf, now);
    std::size_t len = static_cast<std::size_t>(end - buf);
    // Format: "YYYY-MM-DD HH:MM:SS.mmm" = 23 chars
    REQUIRE(len == 23);
}

TEST_CASE("TimeFormatter::format_to format structure", "[time_formatter]")
{
    char buf[64];
    auto now = std::chrono::system_clock::now();
    TimeFormatter::format_to(buf, now);

    // Check separators
    REQUIRE(buf[4] == '-');
    REQUIRE(buf[7] == '-');
    REQUIRE(buf[10] == ' ');
    REQUIRE(buf[13] == ':');
    REQUIRE(buf[16] == ':');
    REQUIRE(buf[19] == '.');
}

TEST_CASE("TimeFormatter::format_to produces valid date", "[time_formatter]")
{
    char buf[64];
    auto now = std::chrono::system_clock::now();
    TimeFormatter::format_to(buf, now);

    // Year should be 202x
    REQUIRE(buf[0] == '2');
    REQUIRE(buf[1] == '0');

    // Month should be 01-12
    int month = (buf[5] - '0') * 10 + (buf[6] - '0');
    REQUIRE(month >= 1);
    REQUIRE(month <= 12);

    // Day should be 01-31
    int day = (buf[8] - '0') * 10 + (buf[9] - '0');
    REQUIRE(day >= 1);
    REQUIRE(day <= 31);

    // Hour should be 00-23
    int hour = (buf[11] - '0') * 10 + (buf[12] - '0');
    REQUIRE(hour >= 0);
    REQUIRE(hour <= 23);

    // Minute should be 00-59
    int minute = (buf[14] - '0') * 10 + (buf[15] - '0');
    REQUIRE(minute >= 0);
    REQUIRE(minute <= 59);

    // Second should be 00-59
    int second = (buf[17] - '0') * 10 + (buf[18] - '0');
    REQUIRE(second >= 0);
    REQUIRE(second <= 59);

    // Millisecond should be 000-999
    int ms = (buf[20] - '0') * 100 + (buf[21] - '0') * 10 + (buf[22] - '0');
    REQUIRE(ms >= 0);
    REQUIRE(ms <= 999);
}
