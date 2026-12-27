#include "expression_queries.hpp"
#include "name_spelling.hpp"

#include <cppfrontier/pipeline.hpp>

#include <algorithm>
#include <array>
#include <span>

namespace cppfrontier {
namespace {

constexpr std::array support_names{
    std::string_view{"unchecked_narrow"}, std::string_view{"unchecked_cast"},
    std::string_view{"unchecked_cmp_less"}, std::string_view{"unchecked_cmp_less_eq"},
    std::string_view{"unchecked_cmp_greater"},
    std::string_view{"unchecked_cmp_greater_eq"}, std::string_view{"unchecked_div"},
    std::string_view{"unchecked_dereference"}, std::string_view{"unchecked_subscript"},
    std::string_view{"unchecked_offset"}, std::string_view{"unchecked_difference"},
    std::string_view{"finally"}, std::string_view{"cpp1_ref"},
    std::string_view{"cpp1_rvalue_ref"}, std::string_view{"to_owned"},
    std::string_view{"wrapping_add"}, std::string_view{"wrapping_sub"},
    std::string_view{"wrapping_mul"},
};

}

auto is_integer_type(const type_id& type) -> bool {
    if (pointer_depth(type) != 0) return false;
    const auto& core = type.core();
    auto text = std::string_view{core.text};
    if (core.kind == type_kind::fundamental) {
        if (const auto cpp1 = cpp1_fundamental_spelling(text); !cpp1.empty()) text = cpp1;
        if (text == "size_t") return true;
    }
    else if (core.kind != type_kind::name) {
        return false;
    }
    drop_prefix(text, std_qualifier);
    static constexpr auto cstdint_names = std::array<std::string_view, 14>{
        "int8_t", "int16_t", "int32_t", "int64_t", "uint8_t", "uint16_t", "uint32_t",
        "uint64_t", "size_t", "ptrdiff_t", "intptr_t", "uintptr_t", "intmax_t", "uintmax_t"};
    if (std::find(cstdint_names.begin(), cstdint_names.end(), text) != cstdint_names.end()) {
        return true;
    }
    if (core.kind != type_kind::fundamental) return false;
    auto words = 0;
    for (auto position = std::size_t{0}; position < text.size();) {
        const auto end = std::min(text.find(' ', position), text.size());
        if (!is_cpp1_fundamental_word(text.substr(position, end - position)) ||
            text.substr(position, end - position) == "double") {
            return false;
        }
        ++words;
        position = end + 1;
    }
    return words > 0;
}

auto is_constant_value(const std::vector<expression_token>& tokens, const expression& value,
                      const scope_model* scopes, scope_point point) -> bool {
    const auto* node = &value;
    while ((node->kind == expression_kind::group || node->kind == expression_kind::sequence) &&
           node->children.size() == 1) {
        node = &node->children.front();
    }
    if (node->kind == expression_kind::prefix && node->children.size() == 1 &&
        node->children.front().first == node->first + 1 &&
        (tokens[node->first].text == "-" || tokens[node->first].text == "+")) {
        node = &node->children.front();
    }
    if (node->kind == expression_kind::literal) return true;
    if (node->kind == expression_kind::binary) {
        return std::ranges::all_of(node->children, [&](const expression& operand) {
            return is_constant_value(tokens, operand, scopes, point);
        });
    }
    if (tokens[node->first].text == "sizeof" || tokens[node->first].text == "alignof") {
        auto open = node->first + 1;
        if (open < node->last && tokens[open].text == "...") ++open;
        if (open >= node->last || tokens[open].text != "(") return false;
        auto depth = 0;
        for (auto at = open; at < node->last; ++at) {
            if (tokens[at].text == "(") ++depth;
            if (tokens[at].text == ")" && --depth == 0) return at + 1 == node->last;
        }
        return false;
    }
    // A call of a function declared with `==`, every overload of it, with
    // constant arguments.
    if (node->kind == expression_kind::call && scopes != nullptr && point.valid() &&
        node->children.front().kind == expression_kind::name) {
        const auto& callee = node->children.front();
        auto name = std::string{};
        for (auto at = callee.first; at < callee.last; ++at) name += tokens[at].text;
        const auto overloads = scopes->lookup_overloads(name, point);
        return !overloads.empty() &&
            std::ranges::all_of(overloads, [](const auto* entry) {
                return entry->is_constexpr_function;
            }) &&
            std::ranges::all_of(std::span{node->children}.subspan(1), [&](const expression& argument) {
                return is_constant_value(tokens, argument, scopes, point);
            });
    }
    if (node->kind != expression_kind::name) return false;
    if (scopes != nullptr && point.valid()) {
        auto name = std::string{};
        for (auto at = node->first; at < node->last; ++at) name += tokens[at].text;
        if (const auto* found = scopes->lookup(name, point); found != nullptr) {
            const auto* resolved = scopes->resolve(*found);
            return resolved != nullptr && resolved->is_constant;
        }
    }
    if (node->last != node->first + 1) return false;
    const auto& text = tokens[node->first].text;
    return text == "true" || text == "false" || text == "nullptr";
}

auto is_cpp2_support_name(std::string_view name) -> bool {
    return std::find(support_names.begin(), support_names.end(), name) != support_names.end();
}

auto binary_operator(const std::vector<expression_token>& tokens, const expression& node,
                     std::size_t index) -> std::string {
    auto result = std::string{};
    for (auto at = node.children[index - 1].last; at < node.children[index].first; ++at) {
        result += tokens[at].text;
    }
    return result;
}

auto comparison_kind(std::string_view op) noexcept -> char {
    return op == "<" || op == "<=" ? 'l' : op == ">" || op == ">=" ? 'g'
        : op == "==" ? 'e' : op == "!=" ? 'n' : '\0';
}

auto roots_of(const std::vector<expression_token>& tokens, const expression& operand)
    -> std::vector<const expression*> {
    auto roots = std::vector<const expression*>{};
    const auto* node = &operand;
    while (true) {
        if (node != &operand &&
            (node->kind == expression_kind::call || node->kind == expression_kind::is_as)) {
            roots.push_back(node);
        }
        const auto* next = node->kind == expression_kind::member ||
                node->kind == expression_kind::subscript ||
                (node->kind == expression_kind::is_as && tokens[node->op].text == "as") ||
                (node->kind == expression_kind::group && node->children.size() == 1) ||
                (node->kind == expression_kind::argument && tokens[node->op].text != "out" && tokens[node->op].text != "copy") ||
                (node->kind == expression_kind::postfix && tokens[node->op].text != "?")
            ? &node->children.front()
            : node->kind == expression_kind::call &&
                node->children.front().kind == expression_kind::member
            ? &node->children.front().children.front() : nullptr;
        if (next == nullptr) break;
        node = next;
    }
    if (node != &operand && (roots.empty() || roots.back() != node) &&
        node->kind != expression_kind::name &&
        !(node->kind == expression_kind::postfix && tokens[node->op].text == "?")) {
        roots.push_back(node);
    }
    std::ranges::reverse(roots);
    return roots;
}

auto constructs_type(const type_id& type, const std::vector<expression_token>& tokens,
                     const expression& value) -> bool {
    const auto& call = ungrouped(tokens, value);
    if (call.kind != expression_kind::call) return false;
    const auto& callee = call.children.front();
    auto named = std::string{};
    for (auto index = callee.first; index < callee.last; ++index) named += tokens[index].text;
    auto declared = type.text;
    std::erase_if(declared, [](char value) { return value == ' ' || value == '\n'; });
    return named == declared;
}

auto constructs_object(const initialized_parameter& value) -> bool {
    const auto& type = value.value.type;
    const auto passing = value.value.passing;
    if (type.is_wildcard() || (passing != passing_style::in &&
            ((passing != passing_style::move && passing != passing_style::forward) || type.core().is_wildcard()))) {
        return false;
    }
    const auto& tree = value.initializer.tree();
    return tree.root.children.size() == 1 && (is_list_group(tree.tokens, tree.root.children.front()) ||
                                              constructs_type(type, tree.tokens, tree.root.children.front()));
}

}
