#pragma once

#include <cppfrontier/expression.hpp>

#include "name_spelling.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>


namespace cppfrontier {

// The functions known not to return: the standard library's, and the
// runtime's report of a contract or safety violation.
inline constexpr auto no_return_functions = std::array<std::string_view, 7>{
    "std::terminate", "std::abort", "std::exit", "std::quick_exit", "std::_Exit",
    "std::unreachable", "cpp2::report_and_terminate"};

// Whether `text`, a statement's expression, is `static_assert(false)` or
// `static_assert(false, message)`, or one call of a function that does not
// return, it or its callee perhaps in parentheses: one of
// `no_return_functions`, also as `::std::abort` or, as a using-declaration
// or <cstdlib> declares it, `abort` or `::abort`, or a function of
// `declared` by its unqualified name. `resolve` gives the callee's name as
// written with a leading namespace alias replaced by the namespace it
// names, or nothing when the name names a declaration of the Cpp2 code,
// such as a local.
inline auto calls_no_return(
    const expression_text& text, const std::set<std::string, std::less<>>& declared,
    const std::function<std::optional<std::string>(std::string)>& resolve) -> bool {
    if (text.root.children.empty()) return false;
    const auto* whole = &text.root.children.front();
    while (whole->kind == expression_kind::group && whole->children.size() == 1) {
        whole = &whole->children.front();
    }
    const auto& node = *whole;
    if (node.kind != expression_kind::call || node.children.empty() ||
        text.tokens[node.op].text != "(") {
        return false;
    }
    const auto* callee = &node.children.front();
    while (callee->kind == expression_kind::group && callee->children.size() == 1) {
        callee = &callee->children.front();
    }
    if (callee->kind != expression_kind::name) return false;
    auto written = std::string{};
    for (auto at = callee->first; at < callee->last; ++at) written += text.tokens[at].text;
    // `static_assert(false)` compiles in no program that reaches it.
    if (written == "static_assert") {
        if (node.children.size() < 2) return false;
        const auto* condition = &node.children[1];
        while (condition->kind == expression_kind::group && condition->children.size() == 1) {
            condition = &condition->children.front();
        }
        return condition->last == condition->first + 1 &&
            text.tokens[condition->first].text == "false";
    }
    auto resolved = resolve(std::move(written));
    if (!resolved) return false;
    auto name = std::move(*resolved);
    drop_prefix(name, global_qualifier);
    const auto unqualified = name.substr(name.rfind(':') == std::string::npos
                                             ? 0 : name.rfind(':') + 1);
    return std::ranges::any_of(no_return_functions, [&](std::string_view known) {
               return name == known ||
                   (name == unqualified && known.substr(known.rfind(':') + 1) == name);
           }) ||
        declared.contains(unqualified);
}

}
