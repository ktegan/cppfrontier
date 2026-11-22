#pragma once

#include <cppfrontier/expression.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <functional>
#include <set>
#include <string>
#include <string_view>

#include "cpp1_text.hpp"

namespace cppfrontier {

// The functions known not to return: the standard library's, and the
// runtime's report of a contract or safety violation.
inline constexpr auto no_return_functions = std::array<std::string_view, 7>{
    "std::terminate", "std::abort", "std::exit", "std::quick_exit", "std::_Exit",
    "std::unreachable", "cpp2::report_and_terminate"};

// Whether `text`, a statement's expression, is one call of a function that
// does not return: one of `no_return_functions`, also as `::std::abort` or,
// as a using-declaration or <cstdlib> declares it, `abort` or `::abort`, or
// a function of `declared` by its unqualified name, unless `names_cpp2` says
// the name as written names a declaration of the Cpp2 code, such as a local.
inline auto calls_no_return(const expression_text& text,
                            const std::set<std::string, std::less<>>& declared = {},
                            const std::function<bool(std::string_view)>& names_cpp2 = {})
    -> bool {
    if (text.root.children.empty()) return false;
    const auto& node = text.root.children.front();
    if (node.kind != expression_kind::call || node.children.empty() ||
        text.tokens[node.op].text != "(") {
        return false;
    }
    const auto& callee = node.children.front();
    if (callee.kind != expression_kind::name) return false;
    auto name = std::string{};
    for (auto at = callee.first; at < callee.last; ++at) name += text.tokens[at].text;
    if (names_cpp2 && names_cpp2(name)) return false;
    if (name.starts_with("::")) name.erase(0, 2);
    const auto unqualified = name.substr(name.rfind(':') == std::string::npos
                                             ? 0 : name.rfind(':') + 1);
    return std::ranges::any_of(no_return_functions, [&](std::string_view known) {
               return name == known ||
                   (name == unqualified && known.substr(known.rfind(':') + 1) == name);
           }) ||
        declared.contains(unqualified);
}

// The unqualified names of the functions that Cpp1 text declares
// `[[noreturn]]`: the name before the first `(` after the attribute.
inline auto no_return_declarations(std::string_view text) -> std::set<std::string, std::less<>> {
    auto result = std::set<std::string, std::less<>>{};
    for (auto open = text.find("[["); open != std::string_view::npos;
         open = text.find("[[", open + 2)) {
        const auto close = text.find("]]", open);
        if (close == std::string_view::npos) break;
        if (!detail::names_word(text.substr(open, close - open), "noreturn")) continue;
        const auto paren = text.find_first_of("(;{", close);
        if (paren == std::string_view::npos || text[paren] != '(') continue;
        auto end = paren;
        while (end > close && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                               text[end - 1] == '\n')) {
            --end;
        }
        auto begin = end;
        while (begin > close && detail::is_identifier_continue(text[begin - 1])) --begin;
        if (begin != end) result.emplace(text.substr(begin, end - begin));
    }
    return result;
}

}
