#include <catch2/catch_test_macros.hpp>
#include "../log.hpp"

TEST_CASE("align_up basic", "[serialization]")
{
    REQUIRE(align_up<std::size_t>(0, 8) == 0);
    REQUIRE(align_up<std::size_t>(1, 8) == 8);
    REQUIRE(align_up<std::size_t>(7, 8) == 8);
    REQUIRE(align_up<std::size_t>(8, 8) == 8);
    REQUIRE(align_up<std::size_t>(9, 8) == 16);
    REQUIRE(align_up<std::size_t>(0, 4) == 0);
    REQUIRE(align_up<std::size_t>(3, 4) == 4);
}
