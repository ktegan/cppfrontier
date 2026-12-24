#include "early_definitions.hpp"

#include <algorithm>

namespace cppfrontier {

namespace {

// Where in the template head of `declaration` the use at `at` is.
enum class head_part : std::uint8_t { other, default_type, default_value };
auto head_part_of(const ir_declaration& declaration, source_position at) -> head_part {
    const auto where = line_column(at);
    for (const auto& parameter : declaration.template_parameters) {
        const auto& type = parameter.default_type;
        if (!type.empty() && line_column(type.span.begin) <= where && where <= line_column(type.span.end)) {
            return head_part::default_type;
        }
        const auto& tokens = parameter.default_value.tree().tokens;
        if (tokens.empty()) continue;
        const auto first = parameter.default_value.position_of(0);
        const auto last = parameter.default_value.position_of(tokens.size() - 1);
        if (first && last && line_column(*first) <= where && where <= line_column(*last)) {
            return head_part::default_value;
        }
    }
    return head_part::other;
}

// Whether the use at `at` is the operand of a `sizeof` or `alignof` in `text`.
auto is_size_operand(const parsed_expression& text, source_position at) -> bool {
    const auto& tokens = text.tree().tokens;
    for (std::size_t index = 0; index + 2 < tokens.size(); ++index) {
        if ((tokens[index].text == "sizeof" || tokens[index].text == "alignof") &&
            tokens[index + 1].text == "(" && tokens[index + 2].kind == expression_token_kind::identifier) {
            const auto position = text.position_of(index + 2);
            if (position && line_column(*position) == line_column(at)) return true;
        }
    }
    return false;
}

// Whether a use in `declaration`, or only in its template head, calls a UFCS
// function object (`declaration_binding::function_object`), which the
// dependency graph orders.
auto calls_ufcs_object(const declaration_bindings& bindings, const ir_declaration& declaration,
                       bool head = false) -> bool {
    return std::ranges::any_of(bindings.of(declaration.symbol), [&](const declaration_binding& binding) {
        return binding.function_object && (!head || binding.piece == binding_piece::template_head);
    });
}

}

type_heads::type_heads(const program_analyses& known, const program_layout& layout)
    : declarations_{known.program}, layout_{layout}, neighbors_{known.neighbors},
      bindings_{known.bindings} {
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        if (!is_concept(declaration)) return;
        concepts_.insert(declaration.symbol);
    });
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        if (is_type(declaration) && !named_concepts(declaration, false, true).empty()) {
            constrained_.insert(declaration.symbol);
        }
    });
    // A type whose template head names what a later Cpp1 line declares, or
    // may, as `Made` of a later `MAKE(Made);`, is declared with its definition.
    const auto head_names_later = [&](const auto& self, const ir_declaration& declaration,
                                      const std::string& space) -> void {
        if (is_type(declaration) &&
            std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
                return binding.piece == binding_piece::template_head &&
                    neighbors_.later_declaration(binding, declaration.span.begin.line, space) != 0;
            })) {
            undeclared_heads_.insert(&declaration);
        }
        if (!is_namespace(declaration) && !is_type(declaration)) return;
        const auto inner = !is_namespace(declaration) ? space
            : space.empty() ? declaration.name : space + "::" + declaration.name;
        for (const auto& member : declaration.members) self(self, member, inner);
    };
    for (const auto& declaration : declarations_) head_names_later(head_names_later, declaration, std::string{});
    using bound = program_layout::bound;
    // What a concept names late: a function, what a using-declaration or
    // namespace alias names, a constrained type, or a Cpp2 type it needs
    // complete, as `Z::k`, `sizeof(Z)` or a template parameter's default
    // value do.
    const auto names_late = [&](const ir_declaration& value, const declaration_binding& binding) {
        const auto kind = layout_.bound_to(binding);
        if (kind == bound::using_name || kind == bound::function) return true;
        if (kind != bound::type) return false;
        if (constrained_.contains(binding.target->symbol) ||
            (binding.name->use == name_use::qualifier && !binding.target->is_template)) {
            return true;
        }
        if (binding.piece == binding_piece::template_head) {
            return head_part_of(value, binding.name->span.begin) == head_part::default_value;
        }
        return is_size_operand(value.body, binding.name->span.begin);
    };
    auto late = std::vector<symbol_id>{};
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        if (!is_concept(declaration)) return;
        for (const auto concept_symbol : named_concepts(declaration, false)) {
            users_[concept_symbol].push_back(declaration.symbol);
        }
        if (neighbors_.binds_cpp1(declaration) ||
            std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
                return names_late(declaration, binding);
            })) {
            late.push_back(declaration.symbol);
        }
    });
    late_concepts_ = with_users(std::move(late));
    // So is a type whose template head or `requires` clause calls a UFCS
    // function object, which the dependency graph orders.
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        if (is_type(declaration) &&
            calls_ufcs_object(bindings_, declaration, true)) {
            undeclared_heads_.insert(&declaration);
        }
    });
}

auto type_heads::named_concepts(const ir_declaration& declaration, bool head, bool signature) const
    -> std::vector<symbol_id> {
    auto result = std::vector<symbol_id>{};
    for (const auto& binding : bindings_.of(declaration.symbol)) {
        if (binding.kind == binding_kind::declaration && binding.target != nullptr &&
            (!head || binding.piece == binding_piece::template_head) &&
            (!signature || binding.piece == binding_piece::template_head ||
             binding.piece == binding_piece::signature) &&
            concepts_.contains(binding.target->symbol)) {
            result.push_back(binding.target->symbol);
        }
    }
    return result;
}

auto type_heads::with_users(std::vector<symbol_id> concepts) const
    -> std::unordered_set<symbol_id> {
    auto result = std::unordered_set<symbol_id>{};
    while (!concepts.empty()) {
        const auto symbol = concepts.back();
        concepts.pop_back();
        if (!result.insert(symbol).second) continue;
        if (const auto found = users_.find(symbol); found != users_.end()) {
            concepts.insert(concepts.end(), found->second.begin(), found->second.end());
        }
    }
    return result;
}

auto type_heads::is_constrained_type(const ir_declaration& declaration) const -> bool {
    return constrained_.contains(declaration.symbol);
}

auto type_heads::names_in_head(const ir_declaration& declaration, bool defaults,
                               const auto& predicate) const -> bool {
    return std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
        return binding.piece == binding_piece::template_head &&
            (head_part_of(declaration, binding.name->span.begin) != head_part::other) == defaults &&
            predicate(binding, layout_.bound_to(binding));
    });
}

auto type_heads::has_late_head(const ir_declaration& declaration) const -> bool {
    using bound = program_layout::bound;
    return names_in_head(declaration, false, [](const declaration_binding&, bound kind) {
        return kind != bound::other && kind != bound::type;
    });
}

auto type_heads::has_undeclared_head(const ir_declaration& declaration) const -> bool {
    if (!is_type(declaration)) return false;
    if (undeclared_heads_.contains(&declaration)) return true;
    using bound = program_layout::bound;
    // What a later Cpp1 line or `#include` declares, or may, is late too.
    const auto names_late = [&](const declaration_binding& binding, bound kind) {
        return kind == bound::using_name || kind == bound::function ||
            ((binding.kind == binding_kind::cpp1 || binding.kind == binding_kind::maybe_cpp1) &&
             binding.cpp1_line > declaration.span.begin.line);
    };
    if (neighbors_.binds_cpp1(declaration, binding_piece::template_head) ||
        names_in_head(declaration, false, names_late) || names_in_head(declaration, true, names_late) ||
        std::ranges::any_of(named_concepts(declaration, true), [&](symbol_id concept_symbol) {
            return late_concepts_.contains(concept_symbol);
        })) {
        return true;
    }
    // A default type needs complete only the types that qualify names in it.
    return !is_constrained_type(declaration) &&
        (names_in_head(declaration, false, [](const declaration_binding&, bound kind) {
             return kind == bound::type;
         }) ||
         std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
             const auto part = head_part_of(declaration, binding.name->span.begin);
             return binding.piece == binding_piece::template_head && layout_.bound_to(binding) == bound::type &&
                 (part == head_part::default_value ||
                  (part == head_part::default_type && binding.name->use == name_use::qualifier));
         }));
}

auto type_heads::has_late_defaults(const ir_declaration& declaration) const -> bool {
    return names_in_head(declaration, true, [](const declaration_binding&, program_layout::bound kind) {
        return kind != program_layout::bound::other;
    });
}

auto declaration_forms::type_declarations(const ir_declaration& declaration, type_stage stage) const
    -> line_text {
    // A namespace that a using-directive names is declared, even if empty.
    const auto in_stage = [&](const ir_declaration& value) {
        if (is_namespace(value)) {
            return stage == type_stage::early && layout_.directive_namespaces().contains(value.name);
        }
        if (!is_type(value)) return false;
        // One whose head only names what is not defined early is still declared
        // first, for the early aliases that need it only declared.
        if (stage == type_stage::early ? heads_.has_undeclared_head(value)
                                       : early_.is_declared_at_definition(value)) {
            return false;
        }
        if (heads_.is_constrained_type(value)) return stage == type_stage::late;
        if (heads_.has_late_head(value)) return stage == type_stage::defaults;
        return stage == type_stage::early ||
            (stage == type_stage::defaults && heads_.has_late_defaults(value));
    };
    // Each declaration begins on its source line, and its parameters on theirs.
    const auto on_line = [&](line_text text) {
        auto result = line_text{};
        auto lines = std::uint32_t{0};
        for (const auto& piece : text.pieces()) {
            lines += static_cast<std::uint32_t>(std::ranges::count(piece.text, '\n'));
        }
        result.begin_line(declaration.span.begin.line,
                          std::max(declaration.span.begin.line + lines, declaration.requires_span.end.line));
        result.append(std::move(text));
        result += "\n";
        return result;
    };
    if (!is_namespace(declaration) && in_stage(declaration)) {
        if (is_type(declaration)) {
            const auto with_defaults = stage != type_stage::early ||
                heads_.is_constrained_type(declaration) || !heads_.has_late_defaults(declaration);
            return on_line(tagged_declaration(declaration, [&] {
                return render_template_prefix(declaration, &context_, &scopes_, with_defaults) +
                    render_constraint(declaration, &context_, &scopes_) + "struct " +
                    declared_name(declaration) + ";";
            }));
        }
        return on_line(render_function_declaration(declaration, &context_, &scopes_, returns_space_));
    }
    if (!is_namespace(declaration) || !namespace_contains(declaration, in_stage)) return {};
    const auto& [begin, end] = declaration.span;
    auto result = line_text{};
    result.begin_line(begin.line, begin.line);
    result.append(lowering_detail::tagged_text(namespace_head(declaration.name) + " {",
                                               declaration_node(declaration)));
    result += "\n";
    for (const auto& member : declaration.members) result.append(type_declarations(member, stage));
    result.begin_line(end.line, end.line);
    result.append(lowering_detail::tagged_text("}", declaration_node(declaration)));
    result += "\n";
    return result;
}

auto declaration_forms::definition(const ir_declaration& declaration,
                                   const ir_declaration* ahead_of, bool late) const -> line_text {
    if (!late && layout_.placement().types_defined_late.contains(&declaration)) return {};
    auto options = options_;
    options.defined_ahead_of = ahead_of;
    // A function defined in place is first declared there.
    if (layout_.is_defined_in_place(declaration)) {
        auto result = line_text{render_named_return_struct(declaration, &context_, false, {}, returns_space_)};
        result.append(render_declaration(declaration, options, {.first_declaration = true}));
        return result;
    }
    if (declaration.kind == declaration_kind::function) {
        return layout_.declared_at_definition().contains(&declaration)
            ? std::string{} : render_function_declaration(declaration, &context_, &scopes_, returns_space_);
    }
    if (is_concept(declaration)) {
        return early_.is_late_concept(declaration)
            ? render_declaration(declaration, options) : line_text{};
    }
    if (layout_.constants_defined_late().contains(&declaration) ||
        layout_.declared_at_definition().contains(&declaration)) {
        return {};
    }
    if (is_deferred_object(declaration)) {
        return tagged_declaration(declaration, [&] {
            const auto name = declared_name(declaration);
            return "extern " + (declaration.is_lazy
                ? render_lazy_declarator(declaration.type, name, &context_)
                : render_cpp1_type_declaration(declaration.type, name, &context_)) + ";";
        });
    }
    auto result = line_text{};
    if (early_.is_declared_at_definition(declaration)) {
        result += tagged_declaration(declaration, [&] {
            return render_template_prefix(declaration, &context_, &scopes_) +
                render_constraint(declaration, &context_, &scopes_) + "struct " +
                declared_name(declaration) + ";";
        }) + "\n";
        result.begin_line(declaration.span.begin.line);
    }
    result.append(render_declaration(declaration, options, {.mode = member_mode::declaration}));
    if (is_type(declaration)) {
        render_nested_types_defined_after(declaration, options,
                                          member_mode::declaration, result);
        render_named_return_structs_defined_after(declaration, options, result);
        auto aliases = std::vector<line_chunk>{};
        render_out_of_line_members(declaration, options, aliases, true);
        // The functions read the aliases.
        std::ranges::stable_partition(aliases, [](const line_chunk& chunk) {
            return chunk.declaration->kind != declaration_kind::function;
        });
        for (auto& alias : aliases) {
            result += "\n";
            result.begin_line(alias.line, alias.end_line);
            result.append(std::move(alias.text));
        }
    }
    return result;
}


early_definitions::early_definitions(const program_analyses& known, const program_layout& layout,
                                     const type_heads& heads, std::uint32_t code_begin)
    : declarations_{known.program}, heads_{heads}, neighbors_{known.neighbors},
      scopes_{known.scopes}, bindings_{known.bindings}, code_begin_{code_begin},
      moved_{layout.early_directives().begin(), layout.early_directives().end()} {
    auto path = std::vector<const ir_declaration*>{};
    for (const auto& declaration : declarations_) collect(declaration, path);
    for (std::size_t index = 0; index < concepts_.size(); ++index) {
        concept_of_.emplace(concepts_[index].declaration->symbol, index);
    }
    for (const auto& [name, item] : candidates_) candidate_of_.emplace(item.declaration->symbol, &item);
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        if (is_type(declaration) || is_concept(declaration)) define_named_by(declaration);
    });
    for (const auto* alias : type_aliases()) define(*alias);
    find_late_concepts();
    find_declared_at_definition();
    order_concepts();
}

auto early_definitions::collect(const ir_declaration& declaration,
                                std::vector<const ir_declaration*>& path) -> void {
    if (is_concept(declaration) && !heads_.is_late_concept(declaration)) {
        concepts_.push_back({&declaration, path});
    }
    if ((declaration.kind == declaration_kind::type ||
         declaration.kind == declaration_kind::object) && !declaration.alias.empty()) {
        candidates_.emplace(declaration.name, namespace_member{&declaration, path});
    }
    if (is_type(declaration) && (heads_.is_constrained_type(declaration) ||
            heads_.has_late_head(declaration) || heads_.has_undeclared_head(declaration) ||
            std::ranges::any_of(declaration.template_parameters,
                [](const auto& parameter) { return parameter.has_default(); }))) {
        types_declared_late_.insert(declaration.symbol);
    }
    if (!is_namespace(declaration)) return;
    path.push_back(&declaration);
    for (const auto& member : declaration.members) collect(member, path);
    path.pop_back();
}

auto early_definitions::named_candidates(const ir_declaration& declaration, bool head) const
    -> std::vector<candidate_group> {
    auto groups = std::vector<candidate_group>{};
    const auto position = [](const namespace_member* item) {
        return line_column(item->declaration->span.begin);
    };
    auto seen = std::unordered_set<const namespace_member*>{};
    for (const auto& binding : bindings_.of(declaration.symbol)) {
        if (binding.kind != binding_kind::declaration || binding.target == nullptr ||
            (head && binding.piece != binding_piece::template_head)) {
            continue;
        }
        const auto found = candidate_of_.find(binding.target->symbol);
        if (found == candidate_of_.end() || seen.contains(found->second)) continue;
        auto group = candidate_group{found->second};
        seen.insert(found->second);
        for (const auto* entry : scopes_.declared(binding.target->scope, binding.target->name)) {
            if (const auto other = candidate_of_.find(entry->symbol);
                other != candidate_of_.end() && seen.insert(other->second).second) {
                group.push_back(other->second);
            }
        }
        std::ranges::sort(group, {}, position);
        groups.push_back(std::move(group));
    }
    std::ranges::sort(groups, {}, [&](const candidate_group& group) { return position(group.front()); });
    return groups;
}

auto early_definitions::aliases_type_here(const ir_declaration& alias) const -> bool {
    // Candidates that name each other, back to one being followed, are taken
    // to alias a type declared here.
    const auto step = chain<const ir_declaration*>::step{aliasing_, &alias};
    if (!step.entered()) return true;
    using kind = scope_model::entry_kind;
    for (const auto& binding : bindings_.of(alias.symbol)) {
        if (binding.kind != binding_kind::declaration || binding.target == nullptr) continue;
        const auto& target = *binding.target;
        if (const auto found = candidate_of_.find(target.symbol); found != candidate_of_.end()) {
            const auto& named = *found->second->declaration;
            if (named.kind == declaration_kind::type && aliases_type_here(named)) return true;
        }
        else if (target.kind == kind::type || target.kind == kind::concept_declaration) {
            return true;
        }
    }
    return false;
}

auto early_definitions::decide_early(const ir_declaration& declaration) -> nested_call<bool> {
    if (const auto found = early_.find(&declaration); found != early_.end()) {
        co_return found->second;
    }
    early_[&declaration] = false;
    if (neighbors_.cpp1_between(static_cast<std::uint32_t>(code_begin_ + 1),
                     declaration.span.begin.line, declaration)) {
        co_return false;
    }
    // A UFCS function object, and what names a declaration of a later Cpp1
    // line, are ordered by the dependency graph.
    if (calls_ufcs_object(bindings_, declaration) ||
        neighbors_.names_later_declaration(declaration, candidate_of_.at(declaration.symbol)->path)) {
        co_return false;
    }
    // It names no function, object, concept, using-declaration, namespace
    // alias or declaration of a Cpp1 line, other than a candidate, and, unless it is a type alias,
    // which needs only declared what it does not name a member of, no type;
    // no type declared late, nor one a Cpp1 line specializes.
    using kind = scope_model::entry_kind;
    const auto is_alias_type = declaration.kind == declaration_kind::type;
    auto complete = std::unordered_set<symbol_id>{};
    for (const auto& binding : bindings_.of(declaration.symbol)) {
        if (binding.kind == binding_kind::cpp1 && !binding.target->included) co_return false;
        if (const auto* via = binding.name->found;
            via != nullptr && (via->kind == kind::using_name ||
                               (via->kind == kind::namespace_node && !via->target.empty()))) {
            co_return false;
        }
        if (binding.kind != binding_kind::declaration || binding.target == nullptr) continue;
        const auto& target = *binding.target;
        if (candidate_of_.contains(target.symbol)) {
            if (binding.need == binding_need::complete) complete.insert(target.symbol);
            continue;
        }
        switch (target.kind) {
        case kind::function:
        case kind::object:
        case kind::concept_declaration:
            co_return false;
        case kind::type:
            if (types_declared_late_.contains(target.symbol) || binding.cpp1_line != 0 ||
                !is_alias_type || binding.need == binding_need::complete) {
                co_return false;
            }
            break;
        default:
            break;
        }
    }
    // It names each candidate, or one of its others, defined early, and not
    // one that needs complete an alias of a type declared here.
    for (const auto& group : named_candidates(declaration, false)) {
        if (std::ranges::any_of(group, [&](const namespace_member* item) {
                return complete.contains(item->declaration->symbol);
            }) &&
            std::ranges::any_of(group, [&](const namespace_member* item) {
                return item->declaration->kind == declaration_kind::type &&
                    aliases_type_here(*item->declaration);
            })) {
            co_return false;
        }
        auto any = false;
        for (auto item = group.begin(); item != group.end() && !any; ++item) {
            any = co_await decide_early(*(*item)->declaration);
        }
        if (!any) co_return false;
    }
    co_return early_[&declaration] = true;
}

auto early_definitions::define(const namespace_member& root) -> void {
    visit_needs_first(&root,
        [&](const namespace_member* item) {
            const auto& declaration = *item->declaration;
            if (moved_.contains(&declaration) || !run_nested(decide_early(declaration))) return false;
            moved_.insert(&declaration);
            return true;
        },
        [&](const namespace_member* item) {
            auto needs = std::vector<const namespace_member*>{};
            for (const auto& group : named_candidates(*item->declaration, false)) {
                needs.insert(needs.end(), group.begin(), group.end());
            }
            return std::optional{std::move(needs)};
        },
        [&](const namespace_member* item) { definitions_.push_back(item); });
}

auto early_definitions::define_named_by(const ir_declaration& declaration) -> void {
    for (const auto& group : named_candidates(declaration, !is_concept(declaration))) {
        for (const auto* item : group) define(*item);
    }
}

auto early_definitions::type_aliases() const -> std::vector<const namespace_member*> {
    auto aliases = std::vector<const namespace_member*>{};
    for (const auto& [name, item] : candidates_) {
        if (item.declaration->kind == declaration_kind::type) aliases.push_back(&item);
    }
    std::ranges::sort(aliases, {}, [&](const namespace_member* item) {
        return line_column(item->declaration->span.begin);
    });
    return aliases;
}

auto early_definitions::find_late_concepts() -> void {
    auto late = std::vector<symbol_id>{};
    for (const auto& [concept_declaration, path] : concepts_) {
        if (calls_ufcs_object(bindings_, *concept_declaration) ||
            neighbors_.names_later_declaration(*concept_declaration, path) ||
            names_late_candidate(named_candidates(*concept_declaration, false))) {
            late.push_back(concept_declaration->symbol);
        }
    }
    late_concepts_ = heads_.with_users(std::move(late));
}

auto early_definitions::find_declared_at_definition() -> void {
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        if (is_type(declaration) &&
            (heads_.has_undeclared_head(declaration) ||
             names_late_candidate(named_candidates(declaration, true)) ||
             std::ranges::any_of(heads_.named_concepts(declaration, true), [&](symbol_id symbol) {
                 return late_concepts_.contains(symbol);
             }))) {
            declared_at_definition_.insert(&declaration);
        }
    });
}

auto early_definitions::order_concepts() -> void {
    auto ordered = std::unordered_set<std::size_t>{};
    for (std::size_t index = 0; index < concepts_.size(); ++index) {
        if (is_late_concept(*concepts_[index].declaration)) continue;
        visit_needs_first(index,
            [&](std::size_t each) { return ordered.insert(each).second; },
            [&](std::size_t each) {
                auto needs = std::vector<std::size_t>{};
                for (const auto& binding : bindings_.of(concepts_[each].declaration->symbol)) {
                    if (binding.kind != binding_kind::declaration || binding.target == nullptr) continue;
                    if (const auto found = concept_of_.find(binding.target->symbol);
                        found != concept_of_.end() && std::ranges::find(needs, found->second) == needs.end()) {
                        needs.push_back(found->second);
                    }
                }
                return std::optional{std::move(needs)};
            },
            [&](std::size_t each) { ordered_concepts_.push_back(&concepts_[each]); });
    }
}

auto early_definitions::names_late_candidate(const std::vector<candidate_group>& groups) const -> bool {
    return std::ranges::any_of(groups, [&](const candidate_group& group) {
        return std::ranges::none_of(group, [&](const namespace_member* item) {
            return moved_.contains(item->declaration);
        });
    });
}

}
