#include <catch2/catch_test_macros.hpp>
#include "../log.hpp"

TEST_CASE("StringLiteral basic construction", "[string_literal]")
{
    StringLiteral<6> sl("hello");
    REQUIRE(sl.view() == "hello");
    REQUIRE(sl.view().size() == 5);
}

TEST_CASE("StringLiteral empty string", "[string_literal]")
{
    StringLiteral<1> sl("");
    REQUIRE(sl.view() == "");
    REQUIRE(sl.view().size() == 0);
}

TEST_CASE("StringLiteral single char", "[string_literal]")
{
    StringLiteral<2> sl("a");
    REQUIRE(sl.view() == "a");
}

TEST_CASE("StringLiteral used as template parameter", "[string_literal]")
{
    constexpr StringLiteral<4> sl("abc");
    REQUIRE(sl.view() == "abc");
}

TEST_CASE("Literal helper", "[string_literal]")
{
    using L = Literal<"test">;
    REQUIRE(L::text == "test");
    REQUIRE(L::text.size() == 4);
}

TEST_CASE("LocText basic", "[source_location]")
{
    static constexpr LocText<loc_text_size(std::source_location::current())> loc {
        std::source_location::current()};
    auto v = loc.view();
    REQUIRE_FALSE(v.empty());
    // Should contain " in " separator
    REQUIRE(v.find(" in ") != std::string_view::npos);
}

TEST_CASE("LocText view is valid", "[source_location]")
{
    static constexpr LocText<loc_text_size(std::source_location::current())> loc {
        std::source_location::current()};
    auto v = loc.view();
    // Should not contain null bytes in the view
    for (char c : v)
    {
        REQUIRE(c != '\0');
    }
}

TEST_CASE("LocText size is exact", "[source_location]")
{
    constexpr auto loc = std::source_location::current();
    static constexpr LocText<loc_text_size(loc)> text {loc};
    // 定长数组：对象大小必须恰好等于文本长度，没有零填充
    REQUIRE(sizeof(text) == text.view().size());
    REQUIRE(text.view().size() == loc_text_size(loc));
}
