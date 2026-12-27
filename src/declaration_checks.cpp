#include "declaration_checks.hpp"

#include <algorithm>
#include <ranges>
#include <unordered_set>
#include <utility>

#include "diagnostic_codes.hpp"
#include "ir_walk.hpp"

namespace cppfrontier {

namespace {

// Whether `at` is in a name that `type` names as a type, not in a template
// argument, which may be a value, or an expression it holds.
auto names_type_at(const type_id& type, source_position at) -> bool {
    if (!type.written() || line_column(at) < line_column(type.span.begin) ||
        !(line_column(at) < line_column(type.span.end))) {
        return false;
    }
    switch (type.kind) {
    case type_kind::name:
        return std::ranges::none_of(type.components, [&](const auto& component) {
            return std::ranges::any_of(component.arguments, [&](const type_id& argument) {
                return argument.written() &&
                    line_column(argument.span.begin) <= line_column(at) &&
                    line_column(at) < line_column(argument.span.end);
            });
        });
    case type_kind::pointer:
    case type_kind::constant:
    case type_kind::pack:
    case type_kind::reference:
    case type_kind::function:
        return std::ranges::any_of(type.children,
                                   [&](const type_id& child) { return names_type_at(child, at); });
    default:
        return false;
    }
}

// Whether `at` is in a name that a type `value` declares, of its object, its
// parameters or its returns, names as a type.
auto in_declared_type(const ir_declaration& value, source_position at) -> bool {
    return names_type_at(value.type, at) ||
        std::ranges::any_of(value.parameters, [&](const auto& parameter) {
            return names_type_at(parameter.type, at);
        }) ||
        std::ranges::any_of(value.named_returns, [&](const auto& named) {
            return names_type_at(named.value.type, at);
        });
}

}

auto check_values_as_types(const ir_program& program, const declaration_bindings& bindings,
                           const declaration_index& declarations) -> std::vector<diagnostic> {
    auto result = std::vector<diagnostic>{};
    ir_detail::visit_declarations(ir_detail::emitted_declarations{program}, [&](const ir_declaration& value) {
        if (value.is_generated) return;
        for (const auto& binding : bindings.of(value.symbol)) {
            if (binding.target == nullptr || binding.kind != binding_kind::declaration ||
                binding.name->use != name_use::name ||
                binding.name->origin != name_origin::token ||
                !(binding.piece == binding_piece::signature ||
                  binding.piece == binding_piece::type)) {
                continue;
            }
            const auto* target = declarations.of(binding.target->symbol);
            if (target == nullptr) continue;
            const auto function = target->kind == declaration_kind::function;
            if ((!function && target->kind != declaration_kind::object) ||
                !in_declared_type(value, binding.name->span.begin)) {
                continue;
            }
            result.push_back({"value-as-type", diagnostic_severity::error,
                binding.name->span,
                "'" + binding.name->name + "' names " + (function ? "a function" : "an object") +
                    ", not a type - write a type, or qualify the name of a type that it hides"});
        }
    });
    return result;
}

auto check_deduced_constants(const ir_program& program, const declaration_bindings& bindings,
                             const scope_model& scopes) -> std::vector<diagnostic> {
    auto result = std::vector<diagnostic>{};
    ir_detail::visit_declarations(ir_detail::emitted_declarations{program}, [&](const ir_declaration& value) {
        if (value.kind != declaration_kind::object || value.alias.empty() ||
            value.scope != declaration_scope::type_scope || !value.type.empty()) {
            return;
        }
        const auto scope = scopes.outside(value.symbol).scope;
        for (const auto& binding : bindings.of(value.symbol)) {
            if (binding.target == nullptr || binding.target->kind != scope_model::entry_kind::function ||
                binding.target->scope != scope ||
                scopes.in_function_expression_outside_function(scopes.at(binding.name->span.begin))) {
                continue;
            }
            result.push_back({no_declaration_order_code, diagnostic_severity::error,
                binding.name->span,
                "'" + value.name + "' cannot call '" + binding.name->name +
                    "', a member function of its own type, which is not defined where a constant "
                    "of deduced type is; give '" + value.name + "' a declared type"});
            break;
        }
    });
    return result;
}

auto check_incomplete_type_evaluations(const ir_program& program,
                                       const declaration_bindings& bindings,
                                       const program_layout& layout,
                                       const function_expression_index& expressions,
                                       const lowering_context& context) -> std::vector<diagnostic> {
    auto result = std::vector<diagnostic>{};
    // The types incomplete where the member checked is declared.
    auto enclosing = std::vector<const ir_declaration*>{};
    const auto check = [&](const ir_declaration& member) {
        if (member.is_generated || has_unevaluated_operand(member.type) ||
            std::ranges::any_of(member.parameters, [](const auto& parameter) {
                return has_unevaluated_operand(parameter.type);
            }) ||
            std::ranges::any_of(member.named_returns, [](const auto& named) {
                return has_unevaluated_operand(named.value.type);
            })) {
            return;
        }
        const auto type_alias = member.kind == declaration_kind::type && !member.alias.empty();
        for (const auto& binding : bindings.of(member.symbol)) {
            if (binding.target == nullptr || binding.kind != binding_kind::declaration ||
                binding.need != binding_need::defined ||
                !(binding.piece == binding_piece::template_head ||
                  binding.piece == binding_piece::signature || binding.piece == binding_piece::type ||
                  (type_alias && binding.piece == binding_piece::value)) ||
                (binding.piece == binding_piece::signature &&
                 in_defaulted_parameter(member, binding.name->span.begin, expressions))) {
                continue;
            }
            const auto* target = context.declarations->of(binding.target->symbol);
            if (target == nullptr) continue;
            const auto* owner = context.declarations->parent(*target);
            if (owner == nullptr || std::ranges::find(enclosing, owner) == enclosing.end()) continue;
            const auto late = target->kind == declaration_kind::function ||
                (target->kind == declaration_kind::object && !target->alias.empty() &&
                 is_alias_defined_out_of_line(*target, &context));
            if (!late) continue;
            // `check_values_as_types` reports a function named as a type.
            if (in_declared_type(member, binding.name->span.begin)) continue;
            result.push_back({no_declaration_order_code, diagnostic_severity::error,
                binding.name->span,
                "'" + member.name + "' cannot evaluate '" + binding.name->name +
                    "' in its declaration: it is defined only after its type '" +
                    owner->name + "' is complete - declare '" + member.name + "' outside '" +
                    owner->name + "', or compute it without '" + binding.name->name + "'"});
            break;
        }
    };
    const auto visit = [&](const auto& self, const ir_declaration& value) -> void {
        if (is_namespace(value)) {
            for (const auto& member : value.members) self(self, member);
            return;
        }
        if (!is_type(value)) return;
        // A template's members are declared where it is instantiated, when
        // it is complete.
        const auto templated = !value.template_parameters.empty();
        if (!templated) enclosing.push_back(&value);
        for (const auto& member : value.members) check(member);
        // A nested type defined after its type, which does not hold it
        // whole, sees it complete, and one defined late sees all the types
        // enclosing it complete.
        const auto after = nested_types_defined_after(value, &context, &layout.placement().nested_types_defined_late);
        auto held = std::unordered_set<symbol_id>{};
        for (const auto& member : value.members) {
            if (member.kind != declaration_kind::object || !member.alias.empty()) continue;
            for (const auto& binding : bindings.of(member.symbol)) {
                if (binding.piece == binding_piece::type && binding.need == binding_need::complete &&
                    binding.target != nullptr) {
                    held.insert(binding.target->symbol);
                }
            }
        }
        for (const auto& member : value.members) {
            if (!is_type(member)) continue;
            auto saved = enclosing;
            if (layout.placement().nested_types_defined_late.contains(&member)) enclosing.clear();
            else if (!templated && std::ranges::find(after, &member) != after.end() &&
                     !held.contains(member.symbol)) {
                enclosing.pop_back();
            }
            self(self, member);
            enclosing = std::move(saved);
        }
        if (!templated) enclosing.pop_back();
    };
    for (const auto& value : ir_detail::emitted_declarations{program}) visit(visit, value);
    return result;
}

changed_macros::changed_macros(const source_text& source, const cpp1_model& cpp1,
                               const cpp1_neighbors& neighbors,
                               const declaration_bindings& bindings, std::size_t top_index)
    : source_{source}, cpp1_{cpp1}, neighbors_{neighbors}, bindings_{bindings},
      chains_{cpp1.regions, top_index} {
    for (const auto& [line, name] : cpp1_.macro_lines) {
        if (!name.empty() && directive_name(source_, line - 1) == "define") {
            first_definitions_.try_emplace(name, line);
        }
    }
}

auto changed_macros::changed_after(std::uint32_t from, std::uint32_t at,
                                   std::set<std::string> words) const
    -> std::optional<std::uint32_t> {
    neighbors_.add_macro_words(words);
    words.erase("defined");
    auto first = std::optional<std::uint32_t>{};
    for (const auto& word : words) {
        const auto found = neighbors_.macro_changes().find(word);
        if (found == neighbors_.macro_changes().end()) continue;
        for (auto line = std::ranges::upper_bound(found->second, from); line != found->second.end();
             ++line) {
            if (first && *line >= *first) break;
            if (!cpp1_.regions.excludes(*line, at)) {
                first = *line;
                break;
            }
        }
    }
    return first;
}

auto changed_macros::directive_at(std::uint32_t line) const -> std::string {
    return "'#" + std::string{directive_name(source_, line - 1)} + " " +
        cpp1_.macro_lines.at(line) + "' at line " + std::to_string(line);
}

auto changed_macros::tested_words(std::size_t region, const std::vector<std::uint32_t>& opening)
    -> const std::set<std::string>& {
    const auto [words, added] = tested_words_.try_emplace(region);
    if (!added) return words->second;
    for (const auto first : opening) {
        for (auto at = first;; ++at) {
            if (const auto* text = cpp1_.line_at(at)) {
                words->second.insert(text->words.begin() + (at == first ? 1 : 0), text->words.end());
            }
            if (!continues_line(source_, at)) break;
        }
    }
    return words->second;
}

auto changed_macros::check(const ir_declaration& declaration) -> std::optional<diagnostic> {
    const auto& regions = cpp1_.regions;
    const auto line = declaration.span.begin.line;
    const auto report = [&](std::string message) {
        return diagnostic{"macro-changed-after-use", diagnostic_severity::error,
                          declaration.span, std::move(message)};
    };
    if (line == 0 || line > regions.line_chains.size()) return std::nullopt;
    for (const auto region : regions.chains[regions.line_chains[line - 1]]) {
        if (std::ranges::find(chains_.ambient(), region) != chains_.ambient().end() ||
            reported_regions_.contains(region)) {
            continue;
        }
        const auto opening = regions.opening(region);
        if (opening.empty() || directive_name(source_, opening.front() - 1) == "pragma") continue;
        if (const auto changed = changed_after(opening.front(), line, tested_words(region, opening))) {
            reported_regions_.insert(region);
            return report(directive_at(*changed) + " follows the '#" +
                std::string{directive_name(source_, opening.front() - 1)} + "' at line " +
                std::to_string(opening.front()) + " that tests it, and the definition of '" +
                declaration.name + "', which follows the Cpp1 lines, is compiled in a copy of "
                "that directive - move the directive before line " + std::to_string(opening.front()) +
                ", or '" + declaration.name + "' out of the region");
        }
    }
    if (declaration.kind != declaration_kind::function) return std::nullopt;
    for (const auto& binding : bindings_.of(declaration.symbol)) {
        const auto& name = binding.name->name;
        const auto defined = first_definitions_.find(name);
        if (binding.kind != binding_kind::maybe_cpp1 || binding.piece != binding_piece::body ||
            defined == first_definitions_.end() || defined->second >= line) {
            continue;
        }
        if (const auto changed = changed_after(declaration.span.end.line, line, {name})) {
            return report(directive_at(*changed) + " follows '" + declaration.name +
                "', which names '" + name + "', and its body follows the Cpp1 lines - move the directive "
                "before '" + declaration.name + "', or give the macro it changes another name");
        }
    }
    return std::nullopt;
}

}
