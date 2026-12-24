#include "generated_text.hpp"

#include "../brackets.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace cppfrontier::reflection_detail {

auto code_name(std::string_view name) -> std::string {
    static constexpr auto words = std::array<std::string_view, 12>{
        "not", "in", "copy", "inout", "out", "move", "forward", "in_ref", "forward_ref", "next",
        "final", "override"};
    const auto escaped = std::find(words.begin(), words.end(), name) != words.end() ||
        detail::is_statement_word(name) || is_cpp1_reserved_name(name);
    return (escaped ? "__identifier__" : "") + std::string{name};
}

auto add_member(ir_program& program, ir_declaration& type, ir_declaration member) -> void {
    member.symbol = add_symbol(program, {
        invalid_symbol, member.name, member.kind, type.symbol, 0,
        member.type, member.span, true});
    type.members.push_back(std::move(member));
}

auto is_dependent_name(const type_id& type) -> bool {
    return type.kind == type_kind::name && type.is_dependent;
}

auto template_argument_text(const type_id& type) -> std::string {
    return (is_dependent_name(type) ? "type " : "") + type.text;
}

auto argument_type(std::string_view text, const ir_declaration& type, expression_grammar grammar)
    -> type_id {
    auto result = parse_type(text, {}, grammar);
    mark_dependent_names(result, type.template_names_in_scope);
    return result;
}

auto unhiding_name(std::string preferred, std::initializer_list<std::string_view> hidden)
    -> std::string {
    while (std::find(hidden.begin(), hidden.end(), preferred) != hidden.end()) preferred += '_';
    return preferred;
}

auto add_sum_case(ir_declaration& declaration, std::string_view name, declaration_kind kind)
    -> void {
    for (const auto& member : declaration.members) {
        if (member.is_generated && member.kind == kind && member.name == name) {
            declaration.sum_cases.push_back(member.symbol);
        }
    }
}

}
