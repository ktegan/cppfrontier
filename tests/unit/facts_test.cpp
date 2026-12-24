#include <catch2/catch_all.hpp>

#include "../../src/check/check.hpp"
#include "../../src/check/runner.hpp"
#include "../../src/check/unit.hpp"
#include <cppfrontier/decisions.hpp>
#include "../support/fake_facts.hpp"

#include <string>
#include <vector>

namespace {

using namespace cppfrontier;

auto at(std::uint32_t line, std::uint32_t column, node_kind kind) -> cpp2_ref {
    return {0, {{line, column}, {line, column + 1}}, kind};
}

}

TEST_CASE("fake facts answer per instantiation and fall back to the pattern", "[facts]") {
    auto known = test::fake_facts{};
    const auto show = at(1, 1, node_kind::declaration);
    const auto value = at(2, 5, node_kind::name);
    const auto count = at(3, 5, node_kind::name);
    const auto integer = known.add_type({"i32", "int", false, true, true, true});
    const auto text = known.add_type({"std::string", "std::string"}, ownership::owner);
    const auto shown = known.add_instantiation(show, "show<int>");
    known.types_of[{count, pattern_context}] = integer;
    known.types_of[{value, shown}] = integer;

    CHECK(known.contexts(show) == std::vector<context_id>{pattern_context, shown});
    CHECK(known.context_name(shown) == "show<int>");
    CHECK_FALSE(known.type_of(value, pattern_context).has_value());
    CHECK(known.type_of(value, shown) == integer);
    CHECK(known.type_of(count, shown) == integer);
    CHECK(known.type(integer).is_signed);
    CHECK(known.owns(text) == ownership::owner);
    CHECK_FALSE(known.same(integer, text));
    CHECK_FALSE(known.satisfies(text, "std::integral").has_value());
    CHECK(known.pack(value, shown).empty());
}

TEST_CASE("for_each_instantiation reports each diagnostic once and names its instantiation",
          "[facts]") {
    auto known = test::fake_facts{};
    const auto show = at(1, 1, node_kind::declaration);
    const auto value = at(2, 5, node_kind::name);
    const auto integer = known.add_type({"i32", "int", false, true, true, true});
    const auto text = known.add_type({"std::string", "std::string"});
    known.types_of[{value, known.add_instantiation(show, "show<int>")}] = integer;
    known.types_of[{value, known.add_instantiation(show, "show<std::string>")}] = text;

    const auto found = for_each_instantiation(known, show, [&](context_id context) {
        auto result = std::vector<diagnostic>{
            {"always", diagnostic_severity::error, show.span, "in every context"}};
        const auto type = known.type_of(value, context);
        if (type && known.type(*type).integral) {
            result.push_back({"integral", diagnostic_severity::error, value.span, "integral"});
        }
        return result;
    });

    REQUIRE(found.size() == 2);
    CHECK(found[0].message == "in every context");
    CHECK(found[1].message == "integral (in `show<int>`)");
}

TEST_CASE("decisions compare by the last uses left unmoved", "[facts]") {
    const auto use = at(4, 9, node_kind::last_use);
    auto first = decisions{};
    auto next = decisions{};
    CHECK(first.empty());
    next.unmove(use);
    CHECK(next.keep_unmoved(use));
    CHECK_FALSE(first.keep_unmoved(use));
    CHECK(first != next);
    first.unmove(use);
    CHECK(first == next);
}

TEST_CASE("lowered_file finds the innermost range at an offset", "[facts]") {
    const auto call = at(1, 1, node_kind::call);
    const auto name = at(1, 3, node_kind::name);
    auto file = lowered_file{"x.cpp", "CPP2_UFCS(f)(x);", {}};
    file.map = {{0, 15, call, piece_role::synthesized}, {10, 11, name, piece_role::verbatim}};
    CHECK(file.innermost(10) == &file.map[1]);
    CHECK(file.innermost(12) == &file.map[0]);
    CHECK(file.innermost(15) == nullptr);
    CHECK(file.ranges_of(name) == std::vector<const lowered_range*>{&file.map[1]});
}

TEST_CASE("the options enable a registered check", "[facts]") {
    const auto enabled = [](std::string_view name, const translation_options& options) {
        const auto& entry = *std::ranges::find(registered_checks(), name, &check::name);
        return entry.enabled == nullptr || entry.enabled(options);
    };
    auto options = translation_options{};
    CHECK(enabled("pointer-safety", options));
    CHECK(enabled("use-after-move", options));
    CHECK(enabled("invalidated-view", options));
    CHECK_FALSE(enabled("exclusivity", options));
    options.check_use_after_move = false;
    options.check_invalidated_view = false;
    CHECK_FALSE(enabled("use-after-move", options));
    CHECK_FALSE(enabled("invalidated-view", options));
    REQUIRE(options.experiments.enable("linear"));
    CHECK(enabled("use-after-move", options));
}

TEST_CASE("the registry runs its checks in order, the typed ones after Clang", "[facts]") {
    auto names = std::vector<std::string_view>{};
    for (const auto& entry : registered_checks()) {
        const auto typed = entry.name == "pointer-safety" || entry.name == "operand-types" ||
            entry.name == "dangling-views" || entry.name == "returned-views" ||
            entry.name == "inspect-exhaustiveness" || entry.name == "try-return-type" ||
            entry.name == "typed-throws" || entry.name == "exclusivity" || entry.name == "use-after-move" || entry.name == "invalidated-view";
        CHECK(entry.phase == (typed ? check_phase::typed : check_phase::pre_clang));
        CHECK(entry.run != nullptr);
        names.push_back(entry.name);
    }
    CHECK(names == std::vector<std::string_view>{"constraints", "object-names", "upstream-meaning", "pointer-safety",
                                                 "operand-types", "dangling-views", "returned-views",
                                                 "inspect-patterns", "try-operator",
                                                 "inspect-exhaustiveness", "try-return-type", "typed-throws",
                                                 "exclusivity", "use-after-move", "invalidated-view"});
}
