#include "../log.hpp"
#include <catch2/catch_test_macros.hpp>
#include <string>
#include <vector>

// ink_log::echo 的契约：
//   1. 参数之间一个空格
//   2. 末尾一个换行
//   3. 每个参数按 std::format("{}") 格式化
//   4. 无可格式化时输出占位符，不编译失败

TEST_CASE("to_line joins arguments with single spaces", "[echo]")
{
    REQUIRE(ink_log::to_line() == "");
    REQUIRE(ink_log::to_line(42) == "42");
    REQUIRE(ink_log::to_line("hello", 42, 3.14) == "hello 42 3.14");
}

TEST_CASE("to_line does not add a trailing newline", "[echo]")
{
    const auto line = ink_log::to_line("a", "b");
    REQUIRE(line == "a b");
    REQUIRE_FALSE(line.ends_with('\n'));
}

TEST_CASE("to_line formats containers via std::format", "[echo]")
{
    REQUIRE(ink_log::to_line(std::vector<int> {1, 2, 3}) == "[1, 2, 3]");
    REQUIRE(ink_log::to_line("vec:", std::vector<int> {1, 2}) == "vec: [1, 2]");
    REQUIRE(ink_log::to_line(std::vector<std::vector<int>> {{1}, {2}}) == "[[1], [2]]");
}

TEST_CASE("to_line keeps strings as-is without quotes", "[echo]")
{
    // 与 console.log 一致：字符串原样输出，不加引号
    REQUIRE(ink_log::to_line(std::string {"a b"}) == "a b");
    REQUIRE(ink_log::to_line("x", std::string {"y z"}) == "x y z");
}

TEST_CASE("to_line preserves user-provided whitespace inside a single argument", "[echo]")
{
    REQUIRE(ink_log::to_line("a  b", "c") == "a  b c");
}

TEST_CASE("to_line handles mixed argument types", "[echo]")
{
    const std::string s = "str";
    const std::string_view sv = "view";
    REQUIRE(ink_log::to_line(s, sv, 1, 2.5, 'c', true)
            == "str view 1 2.5 c true");
}

TEST_CASE("to_line does not introduce leading or trailing spaces", "[echo]")
{
    const auto line = ink_log::to_line("only");
    REQUIRE(line.front() != ' ');
    REQUIRE(line.back() != ' ');
}
