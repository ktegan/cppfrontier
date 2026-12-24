#include <catch2/catch_all.hpp>

#include "../../src/check/loan.hpp"

using namespace cppfrontier::safety_detail;

TEST_CASE("one loan path overlaps another when either is within the other", "[loan][invalidated-view]") {
    const auto [left, right, expected] = GENERATE(table<const char*, const char*, bool>({
        {"", "a.b", true},          // an empty path is all of the level
        {"a", "a.b", true},         // a member of the member
        {"a", "ab", false},         // another member with the same prefix
        {"a", "b", false},          //
        {"a/", "a/[1]", true},      // any element may be element 1
        {"a/[1]", "a/[2]", false},  // different elements
        {"a/[1]x", "a/[1]y", false},
        {"a/[1]x/", "a/[1]", true},  // the shorter path ends first
    }));
    CAPTURE(left, right);
    CHECK(overlaps(left, right) == expected);
    CHECK(overlaps(right, left) == expected);
}

TEST_CASE("a loan's path follows members and owners to the deepest level", "[loan][invalidated-view]") {
    const auto value = member_of(owned(member_of({loan{}}, "a"), false, "[1]"), "b");
    REQUIRE(value.size() == 1);
    CHECK(value.front().path == "a/[1]b");
    CHECK(value.front().level == 1);

    auto deep = loans{loan{}};
    for (auto count = 0; count < deepest + 2; ++count) deep = owned(deep, false);
    CHECK(deep.front().level == deepest);
    CHECK(deep.front().path == std::string(deepest, '/'));
}

TEST_CASE("a loan within another adds its levels to it", "[loan][invalidated-view]") {
    const auto base = loan{.path = "a/b", .level = 1};
    CHECK(within_loan(base, loan{.path = "c"}).path == "a/b.c");
    const auto deeper = within_loan(base, loan{.path = "c/d/e/", .level = 3});
    CHECK(deeper.level == deepest);
    CHECK(deeper.path == "a/b.c/d/");
}

TEST_CASE("a loan assumed kept on one ground and shown on another is shown", "[loan][invalidated-view]") {
    auto values = loans{loan{.path = "a", .kept = true, .returned = true}};
    add(values, {loan{.path = "a"}});
    REQUIRE(values.size() == 1);
    CHECK_FALSE(values.front().kept);
    CHECK_FALSE(values.front().returned);
}
