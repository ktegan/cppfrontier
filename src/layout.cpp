#include "layout.hpp"

#include <algorithm>
#include <cctype>
#include <limits>

#include "cpp1_text.hpp"
#include "generated_members.hpp"
#include "ir_walk.hpp"
#include "lowering.hpp"
#include "source_nodes.hpp"

namespace cppfrontier {

namespace {

// Whether `binding` is in the declaration of `value` as its definition
// elsewhere repeats it: a namespace function's template head or signature, or
// a deferred object's type.
auto in_declaration(const ir_declaration& value, const declaration_binding& binding) -> bool {
    if (value.kind == declaration_kind::function) {
        return value.scope != declaration_scope::type_scope &&
            (binding.piece == binding_piece::template_head || binding.piece == binding_piece::signature);
    }
    return is_deferred_object(value) && binding.piece == binding_piece::type;
}

// Calls `bound` with the entry `binding` binds to, or, bound to no declaration
// of the program, `named` with the last part of its name.
auto visit_named(const declaration_binding& binding, const auto& bound, const auto& named) -> void {
    if (binding.kind == binding_kind::local) return;
    if (binding.kind == binding_kind::declaration) bound(*binding.target);
    else named(detail::simple_name(binding.name->name));
}

// Calls `visit` on each type of `members` and of the namespaces in them.
auto for_each_namespace_type(const auto& members, const auto& visit) -> void {
    for (const auto& member : members) {
        if (is_namespace(member)) for_each_namespace_type(member.members, visit);
        else if (is_type(member)) visit(member);
    }
}

// The symbols of `type` and of the declarations in it.
auto symbols_in(const ir_declaration& type) -> std::unordered_set<symbol_id> {
    auto result = std::unordered_set<symbol_id>{type.symbol};
    ir_detail::visit_declarations(type.members, [&](const ir_declaration& member) {
        result.insert(member.symbol);
    });
    return result;
}

auto with_aliases(lowering_context context, const alias_decisions& aliases) -> lowering_context {
    context.alias_decisions = &aliases;
    return context;
}

}

program_layout::program_layout(const program_analyses& known, const lowering_context& context)
    : declarations_{known.program}, cpp1_{known.cpp1}, scopes_{known.scopes},
      bindings_{known.bindings}, scan_{known.scan}, neighbors_{known.neighbors},
      aliases_{decide_aliases(known.program, context)}, context_{with_aliases(context, aliases_)} {
    find_names();
    decide_directives();
    find_complete_types();
    find_late_nested_types();
    index_namespace_members();
    decide_late_types();
    decide_early_aliases();
    decide_late_constants();
    index_late_types();
}

auto program_layout::find_names() -> void {
    for (auto& name : cpp1_declared_names(cpp1_)) cpp1_names_.insert(std::move(name));
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
        if (value.symbol != invalid_symbol) declaration_of_.emplace(value.symbol, &value);
    });
}

auto program_layout::decide_directives() -> void {
    for (const auto& directive : cpp1_.using_directives) {
        add_directive_namespace(directive.target);
        if (directive.at_namespace_scope) add_cpp1_directive(directive, false);
    }
    for (const auto& declaration : cpp1_.using_declarations) {
        if (declaration.at_namespace_scope && !declaration.space.empty()) {
            add_cpp1_directive(declaration, true);
        }
    }
    std::ranges::stable_sort(cpp1_directive_lines, {}, &cpp1_directive::line);
    for (const auto& declaration : declarations_) {
        collect_directives(declaration);
    }
    // A Cpp2 using-directive that names what a Cpp1 line may declare, or a
    // namespace alias of a namespace not declared in Cpp2, applies from where
    // it appears; one of an alias of a Cpp2 namespace names that namespace.
    for (const auto* directive : cpp2_directives_) {
        auto names_alias = false;
        for (const auto& binding : bindings_.of(directive->symbol)) {
            const auto* alias = binding.name->found;
            if (alias == nullptr || alias->target.empty() ||
                alias->kind != scope_model::entry_kind::namespace_node) {
                continue;
            }
            const auto* space = scopes_.resolve(*alias);
            const auto name = space != nullptr && space != alias && space->target.empty() &&
                space->kind == scope_model::entry_kind::namespace_node ? scopes_.qualified_name(*space)
                                                                       : std::string{};
            if (name.empty()) names_alias = true;
            else {
                add_directive_namespace(name);
                early_directive_targets.insert_or_assign(directive, name + "::_");
            }
        }
        if (names_alias || neighbors_.directive_names_cpp1(*directive)) early_directive_targets.erase(directive);
        else early_directives.insert(directive);
    }
}

auto program_layout::find_complete_types() -> void {
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        if (declaration.kind == declaration_kind::function && !declaration.is_constexpr &&
            deduces_result_type(declaration)) {
            deduced_runtime_names_.insert(declaration.name);
        }
    });
    using kind = scope_model::entry_kind;
    const auto node = [&](symbol_id symbol) {
        const auto [found, added] = holder_ids_.try_emplace(symbol, holder_ids_.size());
        if (added) holder_edges_.emplace_back();
        return found->second;
    };
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& holder) {
        if (holder.kind != declaration_kind::type && !is_concept(holder)) return;
        auto held = std::vector<symbol_id>{};
        // A type alias needs complete the types it holds, through the aliases
        // `followed` not yet followed.
        auto followed = chain<symbol_id>{};
        const auto add = [&](const auto& self, const scope_model::entry& target) -> void {
            if (target.kind != kind::type && target.kind != kind::concept_declaration) return;
            held.push_back(target.symbol);
            const auto found = declaration_of_.find(target.symbol);
            if (found == declaration_of_.end() || found->second->alias.empty()) return;
            const auto step = chain<symbol_id>::step{followed, target.symbol};
            if (!step.entered()) return;
            for (const auto* inner : alias_held(*found->second)) self(self, *inner);
        };
        for (const auto& binding : bindings_.of(holder.symbol)) {
            if (binding.kind != binding_kind::declaration || binding.target == nullptr ||
                (is_concept(holder) && binding.piece != binding_piece::template_head)) {
                continue;
            }
            if (binding.need == binding_need::complete ||
                (binding.piece == binding_piece::template_head &&
                 binding.target->kind == kind::concept_declaration)) {
                add(add, *binding.target);
            }
        }
        // The types its data members, and its nested types', hold whole, and
        // that qualify a name in its own data members' initializers.
        const auto members = [&](const auto& self, const ir_declaration& type, bool direct) -> void {
            for (const auto& member : type.members) {
                if (is_type(member)) self(self, member, false);
                if (member.kind != declaration_kind::object) continue;
                for (const auto& binding : bindings_.of(member.symbol)) {
                    if (binding.kind != binding_kind::declaration || binding.target == nullptr) continue;
                    if ((binding.piece == binding_piece::type && binding.need == binding_need::complete &&
                         !member.is_lazy) ||
                        (direct && binding.piece == binding_piece::value &&
                         binding.name->use == name_use::qualifier)) {
                        add(add, *binding.target);
                    }
                }
            }
        };
        if (is_type(holder)) members(members, holder, true);
        const auto to = node(holder.symbol);
        for (const auto symbol : held) {
            if (symbol != holder.symbol) {
                const auto from = node(symbol);
                holder_edges_[from].push_back(to);
            }
        }
    });
    holder_components_ = [&] {
        auto nodes = std::vector<std::size_t>(holder_ids_.size());
        for (std::size_t index = 0; index < nodes.size(); ++index) nodes[index] = index;
        return strongly_connected_components(nodes.size(), nodes,
                                             [&](std::size_t from) { return holder_edges_[from]; });
    }();
}

auto program_layout::find_late_nested_types() -> void {
    // What `type` and its members hold whole or derive from, by their bindings.
    const auto held_by = [&](const ir_declaration& type) {
        auto result = std::vector<const scope_model::entry*>{};
        const auto add = [&](const ir_declaration& part) {
            for (const auto& binding : bindings_.of(part.symbol)) {
                if (binding.kind == binding_kind::declaration && binding.target != nullptr &&
                    binding.need == binding_need::complete && binding.piece == binding_piece::type) {
                    result.push_back(binding.target);
                }
            }
        };
        add(type);
        ir_detail::visit_declarations(type.members, add);
        return result;
    };
    auto types = std::unordered_map<symbol_id, const ir_declaration*>{};
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
        if (is_type(value)) types.emplace(value.symbol, &value);
    });
    auto held_of = std::unordered_map<symbol_id, std::vector<const scope_model::entry*>>{};
    const auto held_by_type = [&](symbol_id symbol) -> const std::vector<const scope_model::entry*>& {
        const auto [found, added] = held_of.try_emplace(symbol);
        if (added) {
            if (const auto type = types.find(symbol); type != types.end()) {
                found->second = held_by(*type->second);
            }
        }
        return found->second;
    };
    for_each_namespace_type(declarations_, [&](const ir_declaration& type) {
        const auto own = symbols_in(type);
        const auto is_own = [&](const scope_model::entry* target) { return own.contains(target->symbol); };
        // The nested types that hold a type outside `type` that holds one in
        // it, then those that hold one of them, through the members that hold
        // each nested type.
        auto found = std::vector<const ir_declaration*>{};
        auto late = std::set<symbol_id>{};
        auto holding = std::unordered_multimap<symbol_id, const ir_declaration*>{};
        for (const auto& member : type.members) {
            if (!is_type(member)) continue;
            auto needed = false;
            for (const auto* target : held_by(member)) {
                if (target->kind != scope_model::entry_kind::type) continue;
                holding.emplace(target->symbol, &member);
                needed = needed || (!is_own(target) &&
                                    std::ranges::any_of(held_by_type(target->symbol), is_own));
            }
            if (needed && late.insert(member.symbol).second) found.push_back(&member);
        }
        for (std::size_t index = 0; index < found.size(); ++index) {
            const auto [first, last] = holding.equal_range(found[index]->symbol);
            for (auto entry = first; entry != last; ++entry) {
                if (late.insert(entry->second->symbol).second) found.push_back(entry->second);
            }
        }
        placement.nested_types_defined_late.insert(found.begin(), found.end());
    });
}

auto program_layout::index_namespace_members() -> void {
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        const auto at_namespace_scope = declaration.scope == declaration_scope::file ||
            declaration.scope == declaration_scope::namespace_scope;
        if (at_namespace_scope && (declaration.kind == declaration_kind::function ||
                                   (declaration.kind == declaration_kind::object &&
                                    !declaration.alias.empty()))) {
            in_namespace_.emplace(declaration.name, &declaration);
            if (declaration.symbol != invalid_symbol) {
                in_namespace_by_symbol_.emplace(declaration.symbol, &declaration);
            }
        }
    });
}

auto program_layout::decide_late_types() -> void {
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        const auto object = declaration.kind == declaration_kind::object && declaration.alias.empty();
        if (!object && !(declaration.kind == declaration_kind::type && !declaration.alias.empty())) return;
        const auto raise = [&](std::uint32_t& line) {
            line = std::max(line, declaration.span.begin.line);
        };
        for (const auto& binding : bindings_.of(declaration.symbol)) {
            if (object ? binding.piece != binding_piece::type &&
                             !(binding.piece == binding_piece::value &&
                               declaration.scope == declaration_scope::type_scope)
                       : binding.piece != binding_piece::value) {
                continue;
            }
            visit_named(binding, [&](const scope_model::entry& target) {
                if (target.kind == scope_model::entry_kind::function) {
                    raise(overload_lines_[{target.scope, target.name}]);
                }
            }, [&](std::string_view name) { raise(unbound_name_lines_[std::string{name}]); });
        }
    });
    for (const auto& declaration : declarations_) find_types(declaration);
    const auto& index = *context_.declarations;
    const auto constrained_by_enclosing = [&](const ir_declaration& type) {
        const auto begin = type.requires_clause.position_of(0);
        return begin && std::ranges::any_of(bindings_.of(type.symbol), [&](const declaration_binding& binding) {
            if (binding.piece != binding_piece::template_head || binding.kind != binding_kind::declaration ||
                binding.target == nullptr || line_column(binding.name->span.begin) < line_column(*begin)) {
                return false;
            }
            const auto* named = declaration_of(binding.target->symbol);
            const auto* owner = named == nullptr ? nullptr : index.parent(*named);
            return owner != nullptr && owner != &type && is_type(*owner) && index.within(type, *owner);
        });
    };
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& member) {
        if (member.kind != declaration_kind::function || member.scope != declaration_scope::type_scope) return;
        for (const auto* type = index.parent(member); type != nullptr && is_type(*type);
             type = index.parent(*type)) {
            if (constrained_by_enclosing(*type)) {
                placement.members_in_constrained_class.insert(&member);
                break;
            }
        }
    });
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& member) {
        if (!in_type(member) || member.is_constexpr) return;
        if (placement.members_defined_late.erase(&member) == 0) placement.deduced_members_in_class.insert(&member);
    });
}

auto program_layout::decide_early_aliases() -> void {
    for (const auto& declaration : declarations_) {
        find_early_aliases(declaration);
    }
}

auto program_layout::may_name_in_namespace(const declaration_binding& binding,
                                           const auto& predicate) const -> bool {
    if (binding.kind == binding_kind::local || binding.name->use == name_use::qualifier) return false;
    if (binding.kind == binding_kind::declaration) {
        const auto found = in_namespace_by_symbol_.find(binding.target->symbol);
        return found != in_namespace_by_symbol_.end() && predicate(*found->second);
    }
    const auto [first, last] = in_namespace_.equal_range(detail::simple_name(binding.name->name));
    return std::any_of(first, last, [&](const auto& entry) { return predicate(*entry.second); });
}

auto program_layout::may_name(const declaration_binding& binding, const auto& bound,
                              const auto& named) -> bool {
    if (binding.kind == binding_kind::local) return false;
    if (binding.kind != binding_kind::declaration) return named(detail::simple_name(binding.name->name));
    return bound(*binding.target);
}

auto program_layout::names_one_of(const ir_declaration& declaration,
                                  const named_set& declarations) const -> bool {
    return !declarations.names.empty() &&
        std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
            return may_name(binding, [&](const scope_model::entry& target) { return declarations.contains(target); },
                            [&](std::string_view name) { return declarations.names.contains(name); });
        });
}

// The decision of the constants defined late, which makes the members, types
// and aliases that name them late too.
class program_layout::late_constants final {
public:
    explicit late_constants(program_layout& layout)
        : layout_{layout}, declarations_{layout.declarations_}, bindings_{layout.bindings_},
          parents_{*layout.context_.declarations} {
        for (const auto& declaration : declarations_) collect_members(declaration, nullptr);
        index_users();
    }

    auto decide() -> void {
        find_late();
        find_kept_after();
        do make_users_late();
        while (find_declared_at_definition());
    }

private:
    // Collects the constructors, the type-scope constants defined out of line
    // and the outermost type of each member.
    auto collect_members(const ir_declaration& declaration, const ir_declaration* outermost) -> void {
        if (is_type(declaration) && outermost == nullptr) outermost = &declaration;
        for (const auto& member : declaration.members) {
            if (outermost != nullptr) outermost_types_.emplace(&member, outermost);
            if (is_type(declaration)) {
                if (member.kind == declaration_kind::function && member.name == "operator=") {
                    layout_.constructed_types.emplace(&member, &declaration);
                }
                if (!member.is_lazy && is_alias_defined_out_of_line(member, &layout_.context_)) {
                    add_alias(member, *outermost);
                }
            }
            collect_members(member, outermost);
        }
    }

    auto add_alias(const ir_declaration& alias, const ir_declaration& outermost) -> void {
        out_of_line_.insert(&alias);
        aliases_in_.emplace(&outermost, &alias);
    }

    static auto is_namespace_constant(const ir_declaration& value) -> bool {
        return value.kind == declaration_kind::object && !value.alias.empty() &&
            (value.scope == declaration_scope::file || value.scope == declaration_scope::namespace_scope);
    }
    // Whether `value` is a constant that may become late.
    static auto is_indexed_constant(const ir_declaration& value) -> bool {
        return is_namespace_constant(value) ||
            (value.kind == declaration_kind::object && !value.alias.empty() &&
             value.scope == declaration_scope::type_scope && !value.is_lazy &&
             !value.type.is_wildcard() && value.template_parameters.empty());
    }

    // Indexes what may become late by the names and symbols it mentions.
    auto index_users() -> void {
        ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
            if ((value.kind == declaration_kind::function && value.is_constexpr) ||
                out_of_line_.contains(&value) || is_indexed_constant(value)) {
                index(value);
            }
        });
        for_each_namespace_type(declarations_, [&](const ir_declaration& type) { index_type(type); });
    }

    auto index(const ir_declaration& declaration) -> void {
        for (const auto& binding : bindings_.of(declaration.symbol)) {
            if (binding.kind == binding_kind::local || binding.name->use == name_use::qualifier) continue;
            const std::string_view text = binding.name->name;
            if (binding.kind == binding_kind::declaration) {
                by_symbol_.emplace(binding.target->symbol, &declaration);
                // `M::w::f` found only as a scope that holds `f`, as the
                // alias `w` of a template specialization, names it by name.
                if (detail::simple_name(text) == binding.target->name) continue;
            }
            for (std::size_t begin = text.starts_with("::") ? 2 : 0; begin < text.size();) {
                const auto end = std::min(text.find("::", begin), text.size());
                const auto part = text.substr(begin, end - begin);
                if (part != declaration.name) by_name_.emplace(part, &declaration);
                begin = end + 2;
            }
        }
        for (auto& name : layout_.scan_.called_operators(declaration)) {
            if (name != declaration.name) by_name_.emplace(std::move(name), &declaration);
        }
    }

    // Indexes a namespace-scope type by what its definition needs other than
    // its own members: its template heads, data members' types and bases.
    auto index_type(const ir_declaration& type) -> void {
        const auto own = symbols_in(type);
        const auto add = [&](const ir_declaration& part) {
            for (const auto& binding : bindings_.of(part.symbol)) {
                if (binding.kind == binding_kind::declaration && binding.target != nullptr &&
                    binding.need != binding_need::declared &&
                    (binding.piece == binding_piece::type || binding.piece == binding_piece::template_head) &&
                    !own.contains(binding.target->symbol)) {
                    by_symbol_.emplace(binding.target->symbol, &type);
                }
            }
        };
        add(type);
        ir_detail::visit_declarations(type.members, [&](const ir_declaration& member) {
            if (is_type(member) ||
                (member.kind == declaration_kind::object && member.alias.empty() && !member.is_lazy)) {
                add(member);
            }
        });
    }

    auto add_late(const ir_declaration& declaration) -> bool {
        if (!late_.insert(&declaration).second) return false;
        pending_.push_back(&declaration);
        return true;
    }

    auto make_late(const ir_declaration& declaration) -> void {
        if (!add_late(declaration)) return;
        auto& placement = layout_.placement;
        if (declaration.kind == declaration_kind::function) {
            if (declaration.scope != declaration_scope::type_scope) return;
            placement.members_defined_late.insert(&declaration);
            const auto found = outermost_types_.find(&declaration);
            if (found == outermost_types_.end()) return;
            for (auto [entry, last] = aliases_in_.equal_range(found->second); entry != last; ++entry) {
                placement.aliases_defined_early.erase(entry->second);
                add_late(*entry->second);
            }
        }
        else if (out_of_line_.contains(&declaration)) placement.aliases_defined_early.erase(&declaration);
        else if (is_type(declaration)) placement.types_defined_late.insert(&declaration);
        else if (declaration.scope == declaration_scope::type_scope) {
            // A typed constant defined in its class that names a late
            // constant is defined out of line, with the late constants.
            layout_.aliases_[&declaration] = true;
            add_alias(declaration, *outermost_types_.at(&declaration));
        }
        else layout_.constants_defined_late.insert(&declaration);
    }

    auto declare_at_definition(const ir_declaration& value) -> void {
        layout_.declared_at_definition.insert(&value);
        pending_.push_back(&value);
    }

    // Finds what is late whatever names it: the members and aliases already
    // decided, and the constants that call a function whose result type is
    // deduced at run time.
    auto find_late() -> void {
        const auto& placement = layout_.placement;
        ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
            if (placement.members_defined_late.contains(&value) ||
                (out_of_line_.contains(&value) && !placement.aliases_defined_early.contains(&value))) {
                add_late(value);
            }
            else if (is_namespace_constant(value) && calls_deduced_at_run_time(value)) make_late(value);
        });
    }

    // Whether the namespace-scope constant `value` names, or uses the operator
    // token of, a function whose result type is deduced at run time, which it
    // can only where that is not evaluated, as in a function expression's
    // body, which still needs that type.
    [[nodiscard]] auto calls_deduced_at_run_time(const ir_declaration& value) const -> bool {
        const auto& names = layout_.deduced_runtime_names_;
        return std::ranges::any_of(bindings_.of(value.symbol), [&](const declaration_binding& binding) {
            if (binding.kind == binding_kind::local || binding.name->use == name_use::qualifier) return false;
            if (binding.kind != binding_kind::declaration) {
                return names.contains(std::string{detail::simple_name(binding.name->name)});
            }
            const auto* other = layout_.declaration_of(binding.target->symbol);
            return other != nullptr && other->kind == declaration_kind::function && !other->is_constexpr &&
                deduces_result_type(*other);
        }) || std::ranges::any_of(layout_.scan_.called_operators(value), [&](const std::string& name) {
            return names.contains(name);
        });
    }

    // `declaration` after the declarations that hold it, outermost first.
    [[nodiscard]] auto path_to(const ir_declaration& declaration) const
        -> std::vector<const ir_declaration*> {
        auto result = std::vector<const ir_declaration*>{};
        for (const auto* at = &declaration; at != nullptr; at = parents_.parent(*at)) result.push_back(at);
        std::ranges::reverse(result);
        return result;
    }

    // Whether a binding of `declaration` may name a namespace function or
    // `==` constant that `predicate` accepts.
    [[nodiscard]] auto names_declaration(const ir_declaration& declaration, const auto& predicate) const
        -> bool {
        return std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
            return layout_.may_name_in_namespace(binding, predicate);
        });
    }

    // Whether `constant`, a constant or constexpr function outside the
    // namespace `space`, names a constant of `space` or of a namespace in it,
    // or such a function when `constant` is a constant, itself or through such
    // constants and functions: a function needs only the functions it names
    // declared.
    auto reaches_space(const ir_declaration& constant, const ir_declaration& space) -> bool {
        const auto key = std::pair{&constant, &space};
        const auto [found, added] = reaches_.try_emplace(key, false);
        if (!added) return found->second;
        const auto result = names_declaration(constant, [&](const ir_declaration& other) {
            if (parents_.within(other, space)) {
                return other.kind == declaration_kind::object || constant.kind == declaration_kind::object;
            }
            return (other.kind == declaration_kind::object || other.is_constexpr) &&
                reaches_space(other, space);
        });
        reaches_[key] = result;
        return result;
    }

    // Whether the constant or constexpr function `value` names a constant
    // or constexpr function of a later declaration than a namespace that
    // holds it, other than a block of that namespace, that `reaches_space`
    // that namespace: neither can then be defined before the other's block.
    auto names_back(const ir_declaration& value) -> bool {
        const auto own = path_to(value);
        return names_declaration(value, [&](const ir_declaration& other) {
            if (other.kind != declaration_kind::object && !other.is_constexpr) return false;
            const auto theirs = path_to(other);
            const auto shared = static_cast<std::size_t>(
                std::ranges::mismatch(own, theirs).in1 - own.begin());
            if (shared + 1 >= own.size() || shared >= theirs.size()) return false;
            const auto& space = *own[shared];
            const auto& block = *theirs[shared];
            return is_namespace(space) && block.name != space.name &&
                line_column(block.span.begin) > line_column(space.span.begin) &&
                reaches_space(other, space);
        });
    }

    // Whether the type-scope constant `value` qualifies a name with a type
    // that needs its outermost type complete, as `U` in `d: int == U::c;`
    // where `U` names `T::b`: it is defined after the types, so that
    // neither type needs the other complete.
    [[nodiscard]] auto qualifies_holder(const ir_declaration& value) const -> bool {
        if (value.scope != declaration_scope::type_scope) return false;
        const auto found = outermost_types_.find(&value);
        if (found == outermost_types_.end()) return false;
        const auto& outermost = *found->second;
        return std::ranges::any_of(bindings_.of(value.symbol), [&](const declaration_binding& binding) {
            if (binding.kind != binding_kind::declaration || binding.name->use != name_use::qualifier ||
                binding.target->kind != scope_model::entry_kind::type) {
                return false;
            }
            const auto* named = layout_.declaration_of(binding.target->symbol);
            const auto own = named != nullptr && is_type(*named) && parents_.within(*named, outermost);
            return !own && layout_.needs_complete(outermost, binding.target->symbol);
        });
    }

    // A namespace function or object whose declaration names a later
    // constant or constexpr function that a Cpp1 line or directive between
    // them keeps after it is first declared where it is defined, and a
    // constant whose value names one, or that `names_back`, is defined
    // late, as is what names a constexpr function that `names_back`, and
    // a type-scope constant whose value names a word of a later Cpp1 line,
    // as a constexpr member function that does is.
    auto find_kept_after() -> void {
        const auto& neighbors = layout_.neighbors_;
        ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
            const auto kept_after = [&](const ir_declaration& constant) {
                return (constant.kind == declaration_kind::object ||
                        (constant.kind == declaration_kind::function && constant.is_constexpr)) &&
                    constant.span.begin.line > value.span.begin.line &&
                    neighbors.cpp1_between(value.span.begin.line, constant.span.begin.line, constant);
            };
            if (is_indexed_constant(value) &&
                (layout_.names_kept_after(value) || names_back(value) || neighbors.names_later_cpp1(value) ||
                 qualifies_holder(value))) {
                make_late(value);
            }
            else if (std::ranges::any_of(bindings_.of(value.symbol), [&](const declaration_binding& binding) {
                         return in_declaration(value, binding) &&
                             layout_.may_name_in_namespace(binding, kept_after);
                     })) {
                declare_at_definition(value);
            }
            if (value.kind == declaration_kind::function && value.is_constexpr &&
                value.scope == declaration_scope::namespace_scope && names_back(value)) {
                make_late(value);
            }
        });
    }

    // Makes late what names a pending declaration, in turn.
    auto make_users_late() -> void {
        while (!pending_.empty()) {
            const auto* declaration = pending_.back();
            pending_.pop_back();
            // A constructor is named by its type.
            if (const auto found = layout_.constructed_types.find(declaration);
                found != layout_.constructed_types.end()) {
                declaration = found->second;
            }
            for (const auto* value : layout_.named_with_aliases(*declaration)) {
                make_all_late(by_name_, value->name);
                if (value->symbol != invalid_symbol) make_all_late(by_symbol_, value->symbol);
            }
        }
    }
    auto make_all_late(const auto& users, const auto& key) -> void {
        for (auto [entry, last] = users.equal_range(key); entry != last; ++entry) make_late(*entry->second);
    }

    // A namespace function or object whose declaration names a late constant
    // or a late constexpr member is first declared where it is defined, which
    // makes what names it late in turn: whether there is a new one.
    auto find_declared_at_definition() -> bool {
        auto symbols = std::unordered_set<symbol_id>{};
        auto names = std::set<std::string, std::less<>>{};
        for (const auto* set : {&layout_.constants_defined_late, &layout_.placement.members_defined_late,
                                &layout_.declared_at_definition}) {
            for (const auto* declaration : *set) {
                symbols.insert(declaration->symbol);
                names.insert(declaration->name);
            }
        }
        ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
            if (layout_.declared_at_definition.contains(&value)) return;
            if (std::ranges::any_of(bindings_.of(value.symbol), [&](const declaration_binding& binding) {
                    if (!in_declaration(value, binding) || binding.kind == binding_kind::local ||
                        binding.name->use == name_use::qualifier) {
                        return false;
                    }
                    return binding.kind == binding_kind::declaration
                        ? symbols.contains(binding.target->symbol)
                        : names.contains(detail::simple_name(binding.name->name));
                })) {
                declare_at_definition(value);
            }
        });
        return !pending_.empty();
    }

    program_layout& layout_;
    const ir_detail::emitted_declarations& declarations_;
    const declaration_bindings& bindings_;
    const declaration_index& parents_;
    // The outermost type of each declaration in a type.
    std::unordered_map<const ir_declaration*, const ir_declaration*> outermost_types_;
    // The type-scope constants defined out of line, and those of each outermost type.
    std::unordered_set<const ir_declaration*> out_of_line_;
    std::multimap<const ir_declaration*, const ir_declaration*> aliases_in_;
    // The declarations that may become late, by the names and symbols they mention.
    std::multimap<std::string, const ir_declaration*, std::less<>> by_name_;
    std::multimap<symbol_id, const ir_declaration*> by_symbol_;
    // What is late, and what is late or first declared at its definition and
    // whose users are not yet late.
    std::unordered_set<const ir_declaration*> late_;
    std::vector<const ir_declaration*> pending_;
    // The results of `reaches_space`.
    std::map<std::pair<const ir_declaration*, const ir_declaration*>, bool> reaches_;
};

auto program_layout::decide_late_constants() -> void {
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
        if (value.kind != declaration_kind::type || value.alias.empty() ||
            value.scope == declaration_scope::type_scope) {
            return;
        }
        for (const auto& binding : bindings_.of(value.symbol)) {
            if (binding.kind == binding_kind::declaration) aliases_of_.emplace(binding.target->symbol, &value);
        }
    });
    late_constants{*this}.decide();
}

auto program_layout::index_late_types() -> void {
    for (const auto* member : members_after_type_) {
        if (!placement.members_defined_late.contains(member)) placement.aliases_defined_early.insert(member);
    }
    for (const auto* type : placement.types_defined_late) {
        late_type_of.emplace(type->symbol, type);
        ir_detail::visit_declarations(type->members, [&](const ir_declaration& member) {
            if (member.symbol != invalid_symbol) late_type_of.emplace(member.symbol, type);
        });
    }
}

auto program_layout::add_directive_namespace(std::string_view target) -> void {
    const auto separator = target.rfind("::");
    auto name = separator == std::string_view::npos ? target : target.substr(separator + 2);
    // A namespace's name omits the `__identifier__` that may spell it.
    if (constexpr auto escape = std::string_view{"__identifier__"};
        name.starts_with(escape) && name.size() > escape.size()) {
        name.remove_prefix(escape.size());
    }
    directive_namespaces.emplace(name);
}

auto program_layout::add_cpp1_directive(const cpp1_model::using_directive& directive, bool declares) -> void {
    auto value = cpp1_directive{directive.line,
                                (declares ? "using " : "using namespace ") + directive.target + ";",
                                {}, declares};
    const auto parts = [](const std::string& path) {
        auto result = std::vector<std::string>{};
        for (std::size_t begin = 0; begin < path.size();) {
            const auto end = std::min(path.find("::", begin), path.size());
            result.push_back(path.substr(begin, end - begin));
            begin = end + 2;
        }
        return result;
    };
    const auto space = parts(directive.space);
    for (auto part = space.size(); part-- > 0;) {
        value.text = (part < directive.inline_parts.size() && directive.inline_parts[part] ? "inline " : "") +
            namespace_head(space[part]) + " { " + value.text + " }";
    }
    value.scope = parts(directive.scope);
    cpp1_directive_lines.push_back(std::move(value));
}

auto program_layout::collect_directives(const ir_declaration& declaration) -> void {
    if (declaration.kind == declaration_kind::using_declaration && using_declared_name(declaration) == "_") {
        cpp2_directives_.push_back(&declaration);
        const auto& target = declaration.using_name;
        add_directive_namespace(std::string_view{target}.substr(0, target.size() - 3));
    }
    if (declaration.kind != declaration_kind::namespace_node) return;
    // A namespace alias, like a using-directive, needs its namespace declared.
    if (!declaration.alias.empty()) add_directive_namespace(declaration.alias.source());
    for (const auto& member : declaration.members) collect_directives(member);
}

auto program_layout::declaration_of(symbol_id symbol) const -> const ir_declaration* {
    const auto found = declaration_of_.find(symbol);
    return found == declaration_of_.end() ? nullptr : found->second;
}

auto program_layout::bound_to(const declaration_binding& binding) const -> bound {
    using kind = scope_model::entry_kind;
    // A using-declaration or namespace alias here, also of what a header declares.
    if (const auto* via = binding.name->found;
        via != nullptr && binding.target != nullptr && !via->included &&
        (via->kind == kind::using_name || (via->kind == kind::namespace_node && !via->target.empty()))) {
        return bound::using_name;
    }
    // A header's declaration is complete and declared by its `#include`
    // line, which `cpp1_neighbors` orders.
    if (binding.kind == binding_kind::cpp1 && binding.target->included) return bound::other;
    if (binding.kind == binding_kind::cpp1) {
        return binding.target->cpp1->kind != cpp1_model::declaration_kind::function &&
            binding.target->cpp1->kind != cpp1_model::declaration_kind::object ? bound::cpp1 : bound::other;
    }
    if (binding.kind == binding_kind::maybe_cpp1 || binding.kind == binding_kind::unresolved) {
        auto text = std::string_view{binding.name->name};
        // Each qualifier `a` and `a::b` of `a::b::c` has its own binding, so
        // only its last part is checked.
        auto begin = text.starts_with("::") ? std::size_t{2} : 0;
        if (const auto last = text.rfind("::"); binding.name->use == name_use::qualifier &&
                                                last != std::string_view::npos && last >= begin) {
            begin = last + 2;
        }
        while (begin < text.size()) {
            const auto end = std::min(text.find("::", begin), text.size());
            if (cpp1_names_.contains(text.substr(begin, end - begin))) return bound::cpp1;
            begin = end + 2;
        }
        return bound::other;
    }
    if (binding.kind != binding_kind::declaration) return bound::other;
    if (binding.target->kind == kind::type || binding.target->kind == kind::concept_declaration) {
        return bound::type;
    }
    const auto* value = declaration_of(binding.target->symbol);
    if (value == nullptr || (value->scope != declaration_scope::file &&
                             value->scope != declaration_scope::namespace_scope)) {
        return bound::other;
    }
    if (value->kind == declaration_kind::object) return bound::object;
    return value->kind == declaration_kind::function ? bound::function : bound::other;
}

auto program_layout::alias_held(const ir_declaration& alias) const
    -> std::vector<const scope_model::entry*> {
    auto result = std::vector<const scope_model::entry*>{};
    for (const auto& binding : bindings_.of(alias.symbol)) {
        if (binding.kind != binding_kind::declaration || binding.target == nullptr ||
            binding.target->kind != scope_model::entry_kind::type) {
            continue;
        }
        const auto found = declaration_of_.find(binding.target->symbol);
        if (binding.held || binding.name->use == name_use::qualifier ||
            (found != declaration_of_.end() && !found->second->alias.empty())) {
            result.push_back(binding.target);
        }
    }
    return result;
}

auto program_layout::needs_complete(const ir_declaration& type, symbol_id held) const -> bool {
    const auto target = holder_ids_.find(held);
    if (target == holder_ids_.end()) return false;
    const auto bound = holder_components_.component[target->second];
    auto seen = std::unordered_set<std::size_t>{};
    auto pending = std::vector<std::size_t>{};
    const auto add = [&](const auto& self, const ir_declaration& nested) -> void {
        if (const auto found = holder_ids_.find(nested.symbol);
            found != holder_ids_.end() && holder_components_.component[found->second] >= bound &&
            seen.insert(found->second).second) {
            pending.push_back(found->second);
        }
        for (const auto& member : nested.members) {
            if (is_type(member)) self(self, member);
        }
    };
    add(add, type);
    while (!pending.empty()) {
        const auto node = pending.back();
        pending.pop_back();
        for (const auto next : holder_edges_[node]) {
            if (next == target->second) return true;
            if (holder_components_.component[next] >= bound && seen.insert(next).second) {
                pending.push_back(next);
            }
        }
    }
    return false;
}

auto program_layout::defined_before(const scope_model::entry& target,
                                          std::optional<source_order> before) const -> bool {
    const auto overloads = scopes_.declared(target.scope, target.name);
    if (overloads.empty()) return false;
    return std::ranges::all_of(overloads, [&](const scope_model::entry* entry) {
        const auto found = in_namespace_by_symbol_.find(entry->symbol);
        if (found == in_namespace_by_symbol_.end()) return false;
        const auto* value = found->second;
        if (before && scan_.end_of(*value) >= *before) return false;
        if (const auto known = in_order_.find(value); known != in_order_.end()) {
            return known->second;
        }
        // A function in a cycle is not.
        in_order_.emplace(value, false);
        const auto names_later = [&](const declaration_binding& binding) {
            const auto kind = bound_to(binding);
            if (kind == bound::cpp1 || kind == bound::using_name || kind == bound::type) return true;
            if (binding.kind != binding_kind::declaration) return false;
            const auto* other = declaration_of(binding.target->symbol);
            if (other == nullptr) return false;
            if (other->kind == declaration_kind::function && !other->is_constexpr &&
                deduces_result_type(*other)) {
                return true;
            }
            return (kind == bound::object || kind == bound::function) &&
                !defined_before(*binding.target, std::nullopt);
        };
        const auto result = (value->kind == declaration_kind::object || is_defined_in_place(*value)) &&
            std::ranges::none_of(bindings_.of(value->symbol), names_later) && !names_kept_after(*value);
        in_order_[value] = result;
        return result;
    });
}

auto program_layout::names_late(const ir_declaration& declaration,
                                      const std::unordered_set<symbol_id>& complete,
                                      const ir_declaration* before) const -> bool {
    const auto line = (before == nullptr ? declaration : *before).span.begin.line;
    const auto cpp1_before = [&](std::string_view text) {
        const auto separator = text.rfind("::");
        const auto part = std::string{separator == std::string_view::npos ? text : text.substr(separator + 2)};
        const auto word = neighbors_.words().find(part);
        return !neighbors_.cpp2_names().contains(part) && word != neighbors_.words().end() &&
            word->second.back() < line &&
            (neighbors_.include_lines().empty() || neighbors_.include_lines().back() < line);
    };
    auto constants_end = before == nullptr ? std::pair{0u, 0u} : line_column(before->span.begin);
    if (before != nullptr && declaration.scope == declaration_scope::type_scope) {
        const auto next = std::ranges::upper_bound(neighbors_.lines(), scan_.end_of(*before).first);
        constants_end = next == neighbors_.lines().end() ? std::pair{UINT32_MAX, UINT32_MAX}
                                                 : std::pair{*next, 0u};
    }
    // Through the aliases `followed` not yet followed.
    auto followed = chain<symbol_id>{};
    const auto late_type = [&](const auto& self, const ir_declaration& type) -> bool {
        if (!complete.contains(type.symbol) &&
            (before == nullptr || late_type_of.contains(type.symbol) ||
             line_column(type.span.end) >= line_column(before->span.begin) ||
             (is_type(*before) && needs_complete(*before, type.symbol)))) {
            return true;
        }
        if (type.alias.empty()) return false;
        const auto step = chain<symbol_id>::step{followed, type.symbol};
        return step.entered() && std::ranges::any_of(alias_held(type), [&](const scope_model::entry* held) {
            const auto found = declaration_of_.find(held->symbol);
            return found != declaration_of_.end() && self(self, *found->second);
        });
    };
    const auto named_late = [&](std::string_view name, const scope_model::entry* target) {
        return !cpp1_before(name) &&
            (before == nullptr || target == nullptr || !defined_before(*target, constants_end));
    };
    using kind = scope_model::entry_kind;
    const auto in_type = declaration.scope == declaration_scope::type_scope;
    // A declaration a metafunction generates names nothing late.
    const auto generated = declaration.is_generated || declaration.span.begin.column >= generated_column;
    return (!generated && std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
        const auto& name = binding.name->name;
        if (binding.kind == binding_kind::cpp1) {
            // A header's declaration is declared by its `#include` line.
            const auto& includes = neighbors_.include_lines();
            return binding.target->cpp1->kind != cpp1_model::declaration_kind::function &&
                binding.target->cpp1->kind != cpp1_model::declaration_kind::object &&
                (binding.target->included ? binding.cpp1_line >= line ||
                     (!includes.empty() && includes.back() >= line)
                                          : named_late(name, nullptr));
        }
        if (binding.kind == binding_kind::maybe_cpp1 || binding.kind == binding_kind::unresolved) {
            auto text = std::string_view{name};
            for (std::size_t begin = text.starts_with("::") ? 2 : 0; begin < text.size();) {
                const auto end = std::min(text.find("::", begin), text.size());
                const auto part = text.substr(begin, end - begin);
                if (cpp1_names_.contains(std::string{part}) && named_late(part, nullptr)) return true;
                begin = end + 2;
            }
            return false;
        }
        if (binding.kind != binding_kind::declaration || binding.target == nullptr) return false;
        const auto& target = *binding.target;
        if (const auto* via = binding.name->found;
            via != nullptr && (via->kind == kind::using_name ||
                               (via->kind == kind::namespace_node && !via->target.empty()))) {
            return named_late(name, nullptr);
        }
        const auto found = declaration_of_.find(target.symbol);
        if (found == declaration_of_.end()) return false;
        const auto& other = *found->second;
        if (target.kind == kind::type || target.kind == kind::concept_declaration) {
            return late_type(late_type, other);
        }
        const auto at_namespace_scope = other.scope == declaration_scope::file ||
            other.scope == declaration_scope::namespace_scope;
        if (other.kind == declaration_kind::function && !other.is_constexpr &&
            deduces_result_type(other) && (at_namespace_scope || !in_type)) {
            return true;
        }
        if (!at_namespace_scope) return false;
        if (other.kind == declaration_kind::function || other.kind == declaration_kind::object) {
            return named_late(name, &target);
        }
        return false;
    })) || neighbors_.names_later_cpp1(declaration);
}

auto program_layout::names_kept_after(const ir_declaration& value) const -> bool {
    const auto kept = [&](const ir_declaration& other) {
        if (other.kind == declaration_kind::function && other.is_constexpr) {
            const auto [found, added] = later_cpp1_functions_.try_emplace(&other, false);
            if (added) found->second = neighbors_.names_later_cpp1(other);
            if (found->second) return true;
        }
        return (other.kind == declaration_kind::object || other.is_constexpr) &&
            other.span.begin.line > value.span.begin.line &&
            neighbors_.cpp1_between(value.span.begin.line, other.span.begin.line, other);
    };
    return value.kind == declaration_kind::object &&
        std::ranges::any_of(bindings_.of(value.symbol), [&](const declaration_binding& binding) {
            return may_name_in_namespace(binding, kept);
        });
}

auto program_layout::declaration_naming_line(const ir_declaration& function) const -> std::uint32_t {
    const auto overloads = overload_lines_.find({scopes_.outside(function.symbol).scope, function.name});
    const auto named = unbound_name_lines_.find(function.name);
    return std::max(overloads == overload_lines_.end() ? 0 : overloads->second,
                    named == unbound_name_lines_.end() ? 0 : named->second);
}

auto program_layout::is_defined_in_place(const ir_declaration& declaration) const -> bool {
    const auto named_after = [&] {
        const auto word = neighbors_.words().find(declaration.name);
        return (word != neighbors_.words().end() && word->second.back() > declaration.span.end.line) ||
            declaration_naming_line(declaration) > declaration.span.end.line;
    };
    return declaration.kind == declaration_kind::function &&
        declaration.scope != declaration_scope::type_scope &&
        (declaration.is_constexpr || (deduces_result_type(declaration) && named_after())) &&
        !names_late(declaration, {}, &declaration);
}

auto program_layout::in_type(const ir_declaration& member) const -> bool {
    return member.kind == declaration_kind::function &&
        member.scope == declaration_scope::type_scope &&
        (member.is_constexpr ||
         (deduces_result_type(member) && (neighbors_.words().contains(member.name) ||
                                          declaration_naming_line(member) != 0)));
}

auto program_layout::find_late_members(const ir_declaration& declaration,
                                       const std::unordered_set<symbol_id>& complete,
                                       const named_set& aliases_after,
                                       const ir_declaration& outermost, bool templated,
                                       std::vector<const ir_declaration*>& functions,
                                       const enclosing_type* outer) -> void {
    templated = templated || !declaration.template_parameters.empty();
    const auto enclosing = enclosing_type{&declaration, outer};
    for (const auto& member : declaration.members) {
        if (in_type(member)) {
            const auto in_template = templated || !member.template_parameters.empty();
            const auto reads_alias = !in_template && names_one_of(member, aliases_after);
            if (names_late(member, complete, &outermost)) placement.members_defined_late.insert(&member);
            else if ((reads_alias && !deduces_result_type(member)) ||
                     (!in_template &&
                      is_named_return_struct_defined_after(member, &enclosing, &context_))) {
                members_after_type_.insert(&member);
            }
            functions.push_back(&member);
        }
        if (is_type(member)) {
            find_late_members(member, complete, aliases_after, outermost, templated, functions,
                 &enclosing);
        }
    }
}

auto program_layout::find_late_calls(const std::vector<const ir_declaration*>& functions) -> void {
    auto deduced_members = std::multimap<std::string_view, std::size_t>{};
    auto deduced_overloads = std::multimap<std::pair<std::size_t, std::string_view>, std::size_t>{};
    for (std::size_t index = 0; index < functions.size(); ++index) {
        if (deduces_result_type(*functions[index])) {
            deduced_members.emplace(functions[index]->name, index);
            deduced_overloads.emplace(std::pair{scopes_.outside(functions[index]->symbol).scope,
                                                std::string_view{functions[index]->name}}, index);
        }
    }
    // The functions that name each deduced one, and those late at first:
    // named late, or naming a later deduced one.
    auto users = std::vector<std::vector<std::size_t>>(functions.size());
    auto pending = std::vector<std::size_t>{};
    for (std::size_t index = 0; index < functions.size(); ++index) {
        const auto* member = functions[index];
        auto late = placement.members_defined_late.contains(member);
        const auto use = [&](std::size_t other) {
            const auto* callee = functions[other];
            if (callee == member) return;
            users[other].push_back(index);
            if (line_column(callee->span.begin) > line_column(member->span.begin)) late = true;
        };
        for (const auto& binding : bindings_.of(member->symbol)) {
            visit_named(binding, [&](const scope_model::entry& target) {
                for (auto [entry, last] = deduced_overloads.equal_range({target.scope, target.name});
                     entry != last; ++entry) {
                    use(entry->second);
                }
            }, [&](std::string_view name) {
                for (auto [entry, last] = deduced_members.equal_range(name); entry != last; ++entry) {
                    use(entry->second);
                }
            });
        }
        if (late) {
            placement.members_defined_late.insert(member);
            pending.push_back(index);
        }
    }
    while (!pending.empty()) {
        const auto callee = pending.back();
        pending.pop_back();
        for (const auto user : users[callee]) {
            if (placement.members_defined_late.insert(functions[user]).second) pending.push_back(user);
        }
    }
}

auto program_layout::find_types(const ir_declaration& declaration) -> void {
    if (is_type(declaration)) {
        auto complete = std::unordered_set<symbol_id>{};
        const auto collect = [&](const auto& inner, const ir_declaration& type) -> void {
            complete.insert(type.symbol);
            const auto after = nested_types_defined_after(type, &context_,
                                                          &placement.nested_types_defined_late);
            for (const auto& member : type.members) {
                if (is_type(member) && std::ranges::find(after, &member) == after.end()) {
                    inner(inner, member);
                }
            }
        };
        collect(collect, declaration);
        auto aliases_after = named_set{};
        const auto collect_aliases = [&](const auto& inner, const ir_declaration& type) -> void {
            for (const auto& member : type.members) {
                if (is_type(member)) inner(inner, member);
                else if (!member.is_lazy &&
                         is_alias_defined_out_of_line(member, &context_)) {
                    aliases_after.insert(member, scopes_);
                }
            }
        };
        collect_aliases(collect_aliases, declaration);
        auto functions = std::vector<const ir_declaration*>{};
        find_late_members(declaration, complete, aliases_after, declaration,
                          false, functions, nullptr);
        find_late_calls(functions);
        return;
    }
    for (const auto& member : declaration.members) find_types(member);
}

auto program_layout::find_early_aliases(const ir_declaration& declaration) -> void {
    if (!is_type(declaration)) {
        for (const auto& member : declaration.members) find_early_aliases(member);
        return;
    }
    auto complete = std::unordered_set<symbol_id>{};
    auto aliases = std::vector<const ir_declaration*>{};
    // The functions defined after the aliases, which they cannot call.
    auto after_aliases = named_set{};
    auto ready = true;
    const auto collect = [&](const auto& inner, const ir_declaration& type) -> void {
        complete.insert(type.symbol);
        for (const auto& member : type.members) {
            if (is_type(member)) inner(inner, member);
            else if (placement.members_defined_late.contains(&member)) ready = false;
            else if (members_after_type_.contains(&member)) after_aliases.insert(member, scopes_);
            else if (!member.is_lazy && is_alias_defined_out_of_line(member, &context_)) {
                aliases.push_back(&member);
            }
        }
    };
    collect(collect, declaration);
    if (!ready) return;
    // An alias that names a namespace function, or whose value may call a
    // namespace operator function, waits for its definition.
    const auto calls_function = [&](const ir_declaration& alias) {
        if (std::ranges::any_of(bindings_.of(alias.symbol), [&](const declaration_binding& binding) {
                return bound_to(binding) == bound::function;
            })) {
            return true;
        }
        if (!alias.alias.begin()) return false;
        const auto callees = scan_.operator_targets(alias, source_span{*alias.alias.begin(), alias.span.end});
        const auto free = [](const ir_declaration* function) {
            return function->scope != declaration_scope::type_scope;
        };
        return std::ranges::any_of(callees.functions, free) ||
            std::ranges::any_of(callees.any_named, [&](const std::string& name) {
                return std::ranges::any_of(scan_.operators().named(name), free);
            });
    };
    auto early = std::unordered_map<symbol_id, const ir_declaration*>{};
    for (const auto* alias : aliases) {
        if (!names_late(*alias, complete) && !calls_function(*alias) &&
            !names_one_of(*alias, after_aliases)) {
            early.emplace(alias->symbol, alias);
        }
    }
    // Nor is one that names another of them defined after the type.
    const auto names_later = [&](const ir_declaration& alias) {
        return std::ranges::any_of(bindings_.of(alias.symbol), [&](const declaration_binding& binding) {
            return binding.target != nullptr && binding.target->symbol != alias.symbol &&
                !early.contains(binding.target->symbol) &&
                std::ranges::any_of(aliases, [&](const ir_declaration* other) {
                    return other->symbol == binding.target->symbol;
                });
        });
    };
    for (auto changed = true; changed;) {
        changed = std::erase_if(early, [&](const auto& entry) { return names_later(*entry.second); }) > 0;
    }
    for (const auto* alias : aliases) {
        if (early.contains(alias->symbol)) placement.aliases_defined_early.insert(alias);
    }
}

auto program_layout::named_with_aliases(const ir_declaration& declaration) const
    -> std::vector<const ir_declaration*> {
    auto named = std::vector<const ir_declaration*>{&declaration};
    for (std::size_t index = 0; index < named.size(); ++index) {
        for (auto [entry, last] = aliases_of_.equal_range(named[index]->symbol); entry != last;
             ++entry) {
            if (std::ranges::find(named, entry->second) == named.end()) {
                named.push_back(entry->second);
            }
        }
    }
    return named;
}

auto in_defaulted_parameter(const ir_declaration& function, source_position at,
                            const function_expression_index& expressions, bool default_argument) -> bool {
    return std::ranges::any_of(function.parameters, [&](const auto& parameter) {
        const auto& tokens = parameter.default_value.tree().tokens;
        if (tokens.empty()) return false;
        const auto first = parameter.type.empty() || default_argument
            ? parameter.default_value.position_of(0) : std::optional{parameter.type.span.begin};
        const auto last = parameter.default_value.position_of(tokens.size() - 1);
        if (!first || !last || line_column(at) < line_column(*first)) return false;
        if (line_column(at) < std::pair{last->line, last->column + static_cast<std::uint32_t>(
                                         std::max<std::size_t>(tokens.back().text.size(), 1))}) {
            return true;
        }
        // Or in a function expression it holds.
        return std::ranges::any_of(tokens, [&](const auto& token) {
            const auto* found = expressions.named(token.text);
            return found != nullptr && line_column(found->span.begin) <= line_column(at) &&
                line_column(at) <= line_column(found->span.end);
        });
    });
}

}
