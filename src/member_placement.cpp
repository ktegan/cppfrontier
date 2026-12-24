#include "member_placement.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <ranges>
#include <string_view>
#include <utility>

#include "declaration_bindings.hpp"
#include "declaration_order.hpp"
#include "ir_walk.hpp"

namespace cppfrontier {

auto this_specifier(const ir_declaration& declaration) -> virtual_specifier {
    const auto* this_parameter = receiver(declaration);
    return this_parameter == nullptr ? virtual_specifier::none : this_parameter->this_specifier;
}

auto is_pure_virtual(const ir_declaration& declaration) -> bool {
    const auto specifier = this_specifier(declaration);
    return (specifier == virtual_specifier::virtual_function ||
            specifier == virtual_specifier::override_function) &&
        declaration.body.empty() && !declaration.function_statements;
}

auto is_pure_virtual_destructor(const ir_declaration& declaration) -> bool {
    return declaration.special_member == ir_declaration::special_member_kind::destructor &&
        !declaration.is_generated && is_pure_virtual(declaration);
}

auto is_defaulted_comparison(const ir_declaration& declaration) -> bool {
    return declaration.scope == declaration_scope::type_scope &&
        (declaration.name == "operator==" || declaration.name == "operator<=>") &&
        declaration.body.empty() && !declaration.function_statements &&
        !is_pure_virtual(declaration);
}

auto is_defaulted_value_set(const ir_declaration& declaration) -> bool {
    using kind = ir_declaration::special_member_kind;
    return declaration.is_generated && declaration.cpp1_body.empty() &&
        declaration.body.empty() && declaration.contracts.empty() &&
        (!declaration.function_statements ||
         declaration.function_statements->statements.empty()) &&
        declaration.parameters.size() == 2 && is_that_parameter(declaration.parameters[1]) &&
        (declaration.special_member == kind::copy_constructor ||
         declaration.special_member == kind::move_constructor ||
         declaration.special_member == kind::copy_assignment ||
         declaration.special_member == kind::move_assignment);
}

auto is_friend_operator(const ir_declaration& declaration) -> bool {
    static const auto members_only = std::set<std::string_view>{
        "operator=", "operator()", "operator[]", "operator->", "operator new",
        "operator new[]", "operator delete", "operator delete[]"};
    return declaration.kind == declaration_kind::function &&
        declaration.scope == declaration_scope::type_scope &&
        declaration.name.starts_with("operator") && declaration.name.size() > 8 &&
        declaration.name[8] != '_' &&
        std::isalnum(static_cast<unsigned char>(declaration.name[8])) == 0 &&
        receiver(declaration) == nullptr &&
        declaration.special_member == ir_declaration::special_member_kind::none &&
        !declaration.is_static_function && !members_only.contains(declaration.name);
}

auto is_nested_type(const ir_declaration& member) -> bool {
    return member.kind == declaration_kind::type && member.alias.empty();
}

auto is_data_member(const ir_declaration& member) -> bool {
    return member.kind == declaration_kind::object && member.alias.empty() && member.name != "this";
}

declaration_index::declaration_index(const ir_program& program) {
    const auto visit = [&](const auto& self, const ir_declaration& value,
                           const ir_declaration* parent) -> void {
        if (value.symbol != invalid_symbol) by_symbol_.emplace(value.symbol, &value);
        if (parent != nullptr) parents_.emplace(&value, parent);
        for (const auto& member : value.members) self(self, member, &value);
    };
    for (const auto& declaration : program.declarations) visit(visit, declaration, nullptr);
}

auto declaration_index::of(symbol_id symbol) const -> const ir_declaration* {
    const auto found = by_symbol_.find(symbol);
    return found == by_symbol_.end() ? nullptr : found->second;
}

auto declaration_index::parent(const ir_declaration& declaration) const -> const ir_declaration* {
    const auto found = parents_.find(&declaration);
    return found == parents_.end() ? nullptr : found->second;
}

auto declaration_index::within(const ir_declaration& inner, const ir_declaration& outer) const
    -> bool {
    for (const auto* at = &inner; at != nullptr; at = parent(*at)) {
        if (at == &outer) return true;
    }
    return false;
}

namespace {

// The declaration a binding names, by the index of `context`; null if none.
auto bound_declaration(const declaration_binding& binding, const lowering_context& context)
    -> const ir_declaration* {
    if (binding.kind != binding_kind::declaration || binding.target == nullptr ||
        context.declarations == nullptr) {
        return nullptr;
    }
    return context.declarations->of(binding.target->symbol);
}

// Adds to `held` the types the type alias `alias` holds whole or qualifies a
// name by, by its bindings, through the aliases among them.
auto add_alias_held(const ir_declaration& alias, const lowering_context& context,
                    std::vector<const ir_declaration*>& held,
                    std::set<const ir_declaration*>& seen) -> void {
    if (!seen.insert(&alias).second || context.bindings == nullptr) return;
    for (const auto& binding : context.bindings->of(alias.symbol)) {
        const auto* target = bound_declaration(binding, context);
        if (target == nullptr || target->kind != declaration_kind::type) continue;
        if (!target->alias.empty()) {
            add_alias_held(*target, context, held, seen);
            continue;
        }
        if (binding.held || binding.name->use == name_use::qualifier) held.push_back(target);
    }
}

// The nested types of `type` defined after it, by the bindings of their
// declarations: one whose data members, at any depth, need `type` complete,
// other than to qualify a name, or need complete or defined what is in
// another so defined, or those in `late`; and one whose template head,
// signatures, data members' types or type aliases evaluate a member
// function of `type` or of a type in it, which is defined only once `type`
// is complete, when `type` needs it complete in none of its own members'
// declarations.
auto nested_types_after(const ir_declaration& type, const lowering_context& context,
                                      const std::set<const ir_declaration*>* late)
    -> std::vector<const ir_declaration*> {
    if (context.bindings == nullptr || context.declarations == nullptr) return {};
    const auto& index = *context.declarations;
    const auto& bindings = *context.bindings;
    auto nested = std::vector<const ir_declaration*>{};
    for (const auto& member : type.members) {
        if (member.kind == declaration_kind::type && member.alias.empty()) nested.push_back(&member);
    }
    if (nested.empty()) return {};
    // The nested type of `type` that is or holds `value`; null if none.
    const auto child_of = [&](const ir_declaration& value) -> const ir_declaration* {
        for (const auto* at = &value; at != nullptr;) {
            const auto* parent = index.parent(*at);
            if (parent == &type) {
                return at->kind == declaration_kind::type && at->alias.empty() ? at : nullptr;
            }
            at = parent;
        }
        return nullptr;
    };
    // The bindings of a declaration's text that are evaluated or needed
    // complete where it is declared.
    const auto declared_in = [](const ir_declaration& owner, const declaration_binding& binding) {
        return binding.piece == binding_piece::template_head ||
            binding.piece == binding_piece::signature || binding.piece == binding_piece::type ||
            (binding.piece == binding_piece::value && owner.kind == declaration_kind::type &&
             !owner.alias.empty());
    };
    // For each nested type, the nested types (or `type`) whose declarations
    // its own need, and whether it evaluates a member function in `type`.
    auto needs = std::map<const ir_declaration*, std::set<const ir_declaration*>>{};
    auto evaluates = std::set<const ir_declaration*>{};
    for (const auto* member : nested) {
        auto& needed = needs[member];
        const auto add = [&](const ir_declaration& target) {
            if (&target == &type) needed.insert(&type);
            else if (const auto* child = child_of(target); child != nullptr && child != member) {
                needed.insert(child);
            }
        };
        const auto visit = [&](const auto& self, const ir_declaration& value) -> void {
            for (const auto& binding : bindings.of(value.symbol)) {
                const auto* target = bound_declaration(binding, context);
                const auto alias = target != nullptr && target->kind == declaration_kind::type &&
                    !target->alias.empty();
                if (target == nullptr ||
                    (!alias && (!index.within(*target, type) || index.within(*target, *member)))) {
                    continue;
                }
                if (binding.need == binding_need::defined && declared_in(value, binding) &&
                    target->kind == declaration_kind::function) {
                    evaluates.insert(member);
                    add(*target);
                }
                if (value.kind != declaration_kind::object || value.is_lazy ||
                    binding.piece != binding_piece::type || binding.need != binding_need::complete ||
                    (binding.name->use == name_use::qualifier && index.within(*member, *target))) {
                    continue;
                }
                if (alias) {
                    auto held = std::vector<const ir_declaration*>{};
                    auto seen = std::set<const ir_declaration*>{};
                    add_alias_held(*target, context, held, seen);
                    for (const auto* inner : held) {
                        if (index.within(*inner, type) && !index.within(*inner, *member)) add(*inner);
                    }
                    continue;
                }
                add(*target);
            }
            for (const auto& inner : value.members) self(self, inner);
        };
        visit(visit, *member);
    }
    // The nested types that the declarations of `type`'s other members need
    // complete or evaluate, which are defined in it.
    auto in_class = std::set<const ir_declaration*>{};
    for (const auto& binding : bindings.of(type.symbol)) {
        const auto* target = bound_declaration(binding, context);
        if (target == nullptr || binding.need == binding_need::declared) continue;
        if (const auto* child = child_of(*target)) in_class.insert(child);
    }
    for (const auto& member : type.members) {
        if (member.kind == declaration_kind::type && member.alias.empty()) continue;
        for (const auto& binding : bindings.of(member.symbol)) {
            const auto* target = bound_declaration(binding, context);
            if (target == nullptr || binding.need == binding_need::declared ||
                !(declared_in(member, binding) || (member.kind == declaration_kind::object &&
                                                   binding.piece == binding_piece::value))) {
                continue;
            }
            if (const auto* child = child_of(*target)) in_class.insert(child);
        }
    }
    auto after = std::set<const ir_declaration*>{};
    auto pending = std::vector<const ir_declaration*>{};
    for (const auto* member : nested) {
        if ((late != nullptr && late->contains(member)) || needs[member].contains(&type) ||
            (evaluates.contains(member) && !in_class.contains(member))) {
            after.insert(member);
            pending.push_back(member);
        }
    }
    auto users = std::multimap<const ir_declaration*, const ir_declaration*>{};
    for (const auto& [member, needed] : needs) {
        for (const auto* other : needed) users.emplace(other, member);
    }
    while (!pending.empty()) {
        const auto* placed = pending.back();
        pending.pop_back();
        for (auto [user, last] = users.equal_range(placed); user != last; ++user) {
            if (after.insert(user->second).second) pending.push_back(user->second);
        }
    }
    auto position = std::unordered_map<const ir_declaration*, std::size_t>{};
    for (std::size_t at = 0; at < nested.size(); ++at) position.emplace(nested[at], at);
    auto order = std::vector<const ir_declaration*>{};
    auto placed = std::set<const ir_declaration*>{};
    for (const auto* member : nested) {
        visit_needs_first(member,
            [&](const ir_declaration* value) {
                return after.contains(value) && placed.insert(value).second;
            },
            [&](const ir_declaration* value) {
                auto named = std::vector<const ir_declaration*>{};
                for (const auto* other : needs[value]) {
                    if (other != &type) named.push_back(other);
                }
                std::ranges::sort(named, {}, [&](const ir_declaration* other) {
                    return position.at(other);
                });
                return std::optional{std::move(named)};
            },
            [&](const ir_declaration* value) { order.push_back(value); });
    }
    return order;
}

}

auto nested_types_defined_after(const ir_declaration& type, const lowering_context* context,
                                const std::set<const ir_declaration*>* late)
    -> std::vector<const ir_declaration*> {
    return nested_types_after(type, context_or_default(context), late);
}

auto is_named_return_struct_defined_after(const ir_declaration& function,
                                          const enclosing_type* types,
                                          const lowering_context* context) -> bool {
    if (function.kind != declaration_kind::function || function.named_returns.size() < 2) {
        return false;
    }
    if (context == nullptr || context->bindings == nullptr || context->declarations == nullptr) {
        return false;
    }
    // The declarations the named return types name, and the types the type
    // aliases among them hold.
    auto held = std::vector<const ir_declaration*>{};
    auto seen = std::set<const ir_declaration*>{};
    for (const auto& binding : context->bindings->of(function.symbol)) {
        const auto at = binding.name->span.begin;
        const auto in_return = std::ranges::any_of(function.named_returns, [&](const auto& named) {
            const auto& span = named.value.type.span;
            return std::pair{span.begin.line, span.begin.column} <= std::pair{at.line, at.column} &&
                std::pair{at.line, at.column} < std::pair{span.end.line, span.end.column};
        });
        const auto* target = in_return ? bound_declaration(binding, *context) : nullptr;
        if (target == nullptr) continue;
        held.push_back(target);
        if (target->kind == declaration_kind::type && !target->alias.empty()) {
            add_alias_held(*target, *context, held, seen);
        }
    }
    for (; types != nullptr; types = types->outer) {
        if (std::ranges::find(held, types->type) != held.end()) return true;
        for (const auto* nested : nested_types_defined_after(*types->type, context)) {
            if (std::ranges::find(held, nested) != held.end()) return true;
        }
    }
    return false;
}

auto is_deferred_object(const ir_declaration& declaration) -> bool {
    return declaration.kind == declaration_kind::object && declaration.alias.empty() &&
        declaration.cpp1_text.empty() && declaration.template_parameters.empty() &&
        !declaration.type.is_wildcard() &&
        (declaration.scope == declaration_scope::file ||
         declaration.scope == declaration_scope::namespace_scope);
}

auto is_defined_out_of_line(const ir_declaration& declaration,
                            const declaration_placement& placement) -> bool {
    using kind = ir_declaration::special_member_kind;
    return declaration.kind == declaration_kind::function &&
        declaration.scope == declaration_scope::type_scope && declaration.cpp1_text.empty() &&
        declaration.alias.empty() && !is_friend_operator(declaration) &&
        !placement.members_in_constrained_class.contains(&declaration) &&
        ((!declaration.is_constexpr && !placement.deduced_members_in_class.contains(&declaration)) ||
         placement.members_defined_late.contains(&declaration) ||
         placement.aliases_defined_early.contains(&declaration)) &&
        declaration.special_member != kind::defaulted_default_constructor &&
        declaration.special_member != kind::deleted_copy_constructor &&
        declaration.special_member != kind::deleted_copy_assignment &&
        !is_defaulted_value_set(declaration) &&
        (!is_pure_virtual(declaration) || is_pure_virtual_destructor(declaration)) &&
        !is_defaulted_comparison(declaration);
}

namespace {

// Decides by its bindings whether a type-scope object alias is declared
// `static const` in its type and defined after all type definitions, as
// upstream, rather than defined in the class. Its outermost type, and each
// type in it, is incomplete in the class: so is one whose declared type names
// such a type, also through type aliases. So is a typed one whose value, also
// in the body of a function expression it holds, names a member function of
// such a type, which the class cannot evaluate before it is complete, or such
// a type, other than as the operand of `sizeof` or `alignof` of a nested type
// complete in the class, or names another alias that is out of line: one of
// its type, one of a nested type not defined in the class, or one of an
// enclosing type that names the nested type enclosing it there, which is then
// defined after it, or an alias of another type in the outermost one. A
// deduced alias, which stays in the class, is decided too: whether its value
// names one of these. `decided` holds the aliases decided or being decided.
class alias_decider final {
public:
    alias_decider(alias_decisions& decided, const lowering_context& context)
        : decided_{decided}, context_{context}, index_{*context.declarations},
          bindings_{*context.bindings} {}

    auto decide(const ir_declaration& member) -> nested_call<bool>;

private:
    // Whether `target` is a type in `outer`, or a type alias that names one.
    auto names_type_in(const ir_declaration& target, const ir_declaration& outer,
                       std::set<const ir_declaration*>& seen) const -> bool;
    // Whether the type `scope`, `type` or a type in it, is complete in
    // `type`: each type from it to `type` is defined in its enclosing type.
    auto complete_in(const ir_declaration& scope, const ir_declaration& type) -> bool;
    // Whether `binding` names the operand of `sizeof` or `alignof` in the value
    // of `member`, as `sizeof(inner)`.
    auto in_size_operand(const ir_declaration& member, const declaration_binding& binding) const
        -> bool;
    // Whether the value of `constant`, through the constants it names, names
    // `nested` or a declaration in it.
    auto reaches(const ir_declaration& constant, const ir_declaration& nested) -> nested_call<bool>;

    alias_decisions& decided_;
    const lowering_context& context_;
    const declaration_index& index_;
    const declaration_bindings& bindings_;
    std::map<const ir_declaration*, std::vector<const ir_declaration*>> after_;
    std::map<std::pair<const ir_declaration*, const ir_declaration*>, bool> reached_;
};

auto alias_decider::names_type_in(const ir_declaration& target, const ir_declaration& outer,
                                  std::set<const ir_declaration*>& seen) const -> bool {
    if (target.kind != declaration_kind::type || !seen.insert(&target).second) return false;
    if (target.alias.empty()) return index_.within(target, outer);
    return std::ranges::any_of(bindings_.of(target.symbol), [&](const declaration_binding& binding) {
        const auto* named = bound_declaration(binding, context_);
        return named != nullptr && names_type_in(*named, outer, seen);
    });
}

auto alias_decider::complete_in(const ir_declaration& scope, const ir_declaration& type) -> bool {
    for (const auto* at = &scope; at != &type;) {
        const auto* parent = index_.parent(*at);
        if (parent == nullptr) return false;
        auto found = after_.find(parent);
        if (found == after_.end()) {
            found = after_.emplace(parent, nested_types_after(*parent, context_, nullptr)).first;
        }
        if (std::ranges::find(found->second, at) != found->second.end()) return false;
        at = parent;
    }
    return true;
}

auto alias_decider::in_size_operand(const ir_declaration& member,
                                    const declaration_binding& binding) const -> bool {
    if (!member.alias.begin()) return false;
    const auto value = member.alias;
    const auto& tokens = value.tree().tokens;
    const auto at = binding.name->span.begin;
    for (std::size_t index = 2; index + 1 < tokens.size(); ++index) {
        const auto position = value.position_of(index);
        if (!position || position->line != at.line || position->column != at.column) continue;
        auto end = index + 1;
        while (end + 1 < tokens.size() && tokens[end].text == "::") end += 2;
        return tokens[index - 1].text == "(" && end < tokens.size() && tokens[end].text == ")" &&
            (tokens[index - 2].text == "sizeof" || tokens[index - 2].text == "alignof");
    }
    return false;
}

auto alias_decider::reaches(const ir_declaration& constant, const ir_declaration& nested)
    -> nested_call<bool> {
    const auto key = std::pair{&constant, &nested};
    if (const auto found = reached_.find(key); found != reached_.end()) co_return found->second;
    reached_.emplace(key, false);
    auto result = false;
    for (const auto& binding : bindings_.of(constant.symbol)) {
        const auto* target = bound_declaration(binding, context_);
        if (target == nullptr) continue;
        if (index_.within(*target, nested)) {
            result = true;
            break;
        }
        if (target->kind != declaration_kind::object || target->alias.empty()) continue;
        const auto named = co_await reaches(*target, nested);
        if (named) {
            result = true;
            break;
        }
    }
    reached_[key] = result;
    co_return result;
}

auto alias_decider::decide(const ir_declaration& member) -> nested_call<bool> {
    if (member.kind != declaration_kind::object || member.alias.empty()) co_return false;
    if (const auto found = decided_.find(&member); found != decided_.end()) {
        co_return found->second.value_or(false);
    }
    const auto* type = index_.parent(member);
    if (type == nullptr || !is_nested_type(*type)) co_return false;
    // The outermost type, which is incomplete in it, as are the types in it.
    const auto* outer = type;
    for (const auto* at = index_.parent(*type); at != nullptr && is_nested_type(*at);
         at = index_.parent(*at)) {
        outer = at;
    }
    for (const auto& binding : bindings_.of(member.symbol)) {
        if (binding.piece != binding_piece::type) continue;
        const auto* target = bound_declaration(binding, context_);
        auto seen = std::set<const ir_declaration*>{};
        if (target != nullptr && names_type_in(*target, *outer, seen)) {
            decided_[&member] = true;
            co_return true;
        }
    }
    decided_.emplace(&member, std::nullopt);
    auto result = false;
    // The name that a qualifier qualifies, which precedes it.
    const declaration_binding* named = nullptr;
    for (const auto& binding : bindings_.of(member.symbol)) {
        if (result) break;
        if (binding.piece != binding_piece::value) continue;
        const auto qualifier = binding.name->use == name_use::qualifier;
        if (!qualifier) named = &binding;
        const auto* target = bound_declaration(binding, context_);
        if (target == nullptr) continue;
        if (qualifier) {
            // A qualifier of a constant or a type is decided by what it qualifies.
            const auto& span = binding.name->span;
            const auto* qualified = named != nullptr ? bound_declaration(*named, context_) : nullptr;
            if (qualified != nullptr &&
                ((qualified->kind == declaration_kind::object && !qualified->alias.empty()) ||
                 is_nested_type(*qualified)) &&
                std::pair{named->name->span.begin.line, named->name->span.begin.column} <=
                    std::pair{span.begin.line, span.begin.column} &&
                std::pair{span.end.line, span.end.column} <=
                    std::pair{named->name->span.end.line, named->name->span.end.column}) {
                continue;
            }
            result = target->kind == declaration_kind::type && index_.within(*target, *outer);
            continue;
        }
        if (target->kind == declaration_kind::type && !target->alias.empty()) {
            auto seen = std::set<const ir_declaration*>{};
            result = names_type_in(*target, *outer, seen);
            continue;
        }
        if (!index_.within(*target, *outer)) continue;
        if (target->kind == declaration_kind::function) {
            result = true;
            continue;
        }
        if (target->kind == declaration_kind::type) {
            result = target == type || !complete_in(*target, *type) ||
                !in_size_operand(member, binding);
            continue;
        }
        if (target->kind != declaration_kind::object || target->alias.empty()) continue;
        const auto* owner = index_.parent(*target);
        if (owner == type) {
            result = co_await decide(*target);
        }
        else if (index_.within(*owner, *type)) {
            result = !complete_in(*owner, *type);
            if (!result) result = co_await decide(*target);
        }
        else if (index_.within(*type, *owner)) {
            // A constant of an enclosing type, defined in it before the type
            // that encloses `member` there, unless it names that type.
            const auto* nested = type;
            while (index_.parent(*nested) != owner) nested = index_.parent(*nested);
            result = co_await decide(*target);
            if (!result && complete_in(*nested, *owner)) result = co_await reaches(*target, *nested);
        }
        else {
            result = true;
        }
    }
    decided_[&member] = result;
    co_return result;
}

}

auto decide_aliases(const ir_program& program, const lowering_context& context)
    -> alias_decisions {
    auto result = alias_decisions{};
    auto decider = alias_decider{result, context};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
        run_nested(decider.decide(value));
    });
    return result;
}

auto is_alias_defined_out_of_line(const ir_declaration& member, const lowering_context* context)
    -> bool {
    if (member.type.is_wildcard()) return false;
    const auto& lowering = context_or_default(context);
    if (const auto* decisions = lowering.alias_decisions) {
        if (const auto found = decisions->find(&member); found != decisions->end()) {
            return found->second.value_or(false);
        }
    }
    if (lowering.bindings == nullptr || lowering.declarations == nullptr) return false;
    auto decided = alias_decisions{};
    return run_nested(alias_decider{decided, lowering}.decide(member));
}

namespace {

// The member of `type` that is or holds `value`; null if none.
auto member_of(const ir_declaration& type, const ir_declaration* value, const declaration_index& index)
    -> const ir_declaration* {
    for (; value != nullptr; value = index.parent(*value)) {
        if (index.parent(*value) == &type) return value;
    }
    return nullptr;
}

using member_binding_use =
    std::function<void(const ir_declaration& owner, const declaration_binding& binding,
                       const ir_declaration* target, const ir_declaration* named)>;

// Calls `use(owner, binding, target, named)` for each binding in the
// declaration of `member`, a member of `type`, and of the declarations
// nested in it (a nested type's members, at any depth), an alias's value
// included: `owner` has it, `target` is the declaration it names and
// `named` the member of `type` that is or holds `target`, null if none.
auto for_each_member_binding(const ir_declaration& type, const ir_declaration& member,
                             const lowering_context& context,
                             const member_binding_use& use) -> void {
    if (context.bindings == nullptr || context.declarations == nullptr) return;
    const auto declares = [](const ir_declaration& owner, const declaration_binding& binding) {
        const auto value = binding.piece == binding_piece::value && !owner.alias.empty();
        switch (owner.kind) {
        case declaration_kind::function:
            return binding.piece == binding_piece::template_head ||
                binding.piece == binding_piece::signature;
        case declaration_kind::object:
            return binding.piece == binding_piece::type || value;
        case declaration_kind::type:
            return binding.piece == binding_piece::template_head || value;
        default:
            return false;
        }
    };
    const auto visit = [&](const auto& self, const ir_declaration& owner) -> void {
        for (const auto& binding : context.bindings->of(owner.symbol)) {
            if (!declares(owner, binding)) continue;
            const auto* target = bound_declaration(binding, context);
            use(owner, binding, target, member_of(type, target, *context.declarations));
        }
        if (owner.kind != declaration_kind::type || !owner.alias.empty()) return;
        for (const auto& inner : owner.members) self(self, inner);
    };
    visit(visit, member);
}

// The members of `type` that the in-class declaration of its member
// `member` needs before it, by the bindings of its declaration and of the
// declarations in it (a nested type's members, at any depth): each in-class
// type alias or `==` constant it names, each nested type whose template head
// names a nested type, and, for a constant, each member function its value
// names (the constructors generated under the type's name when it names the
// type); then each nested type it needs complete or that its template head
// or a constant's value names, also through the types the type aliases it so
// names hold. Each group is in order of name, then of declaration.
auto class_member_needs(const ir_declaration& type, const ir_declaration& member,
                        const lowering_context& context) -> std::vector<const ir_declaration*> {
    auto needs = std::vector<const ir_declaration*>{};
    auto complete_needs = std::vector<const ir_declaration*>{};
    const auto is_constant = [](const ir_declaration& value) {
        return value.kind == declaration_kind::object && !value.alias.empty();
    };
    const auto is_type_alias = [](const ir_declaration& value) {
        return value.kind == declaration_kind::type && !value.alias.empty();
    };
    const auto is_class_alias = [&](const ir_declaration& value) {
        return (is_constant(value) || is_type_alias(value)) &&
            !is_alias_defined_out_of_line(value, &context);
    };
    // Whether the template head of `nested` names another nested type.
    const auto head_names_nested = [&](const ir_declaration& nested) {
        return std::ranges::any_of(context.bindings->of(nested.symbol), [&](const auto& binding) {
            const auto* named =
                member_of(type, bound_declaration(binding, context), *context.declarations);
            return binding.piece == binding_piece::template_head && named != nullptr &&
                named != &nested && is_nested_type(*named);
        });
    };
    const auto add_nested = [&](const ir_declaration* value) {
        if (value != nullptr && value != &member && is_nested_type(*value)) {
            complete_needs.push_back(value);
        }
    };
    // Whether `at` is in a template parameter's default of `member`.
    const auto in_default = [&](source_position at) {
        const auto within = [&](const source_span& span) {
            return std::pair{span.begin.line, span.begin.column} <= std::pair{at.line, at.column} &&
                std::pair{at.line, at.column} < std::pair{span.end.line, span.end.column};
        };
        return std::ranges::none_of(member.template_parameters, [&](const template_parameter& value) {
            return within(value.type.span) || within(value.constraint.span);
        });
    };
    // Whether a named return of `member`, held by its result struct, holds
    // `binding`; a qualified name, through its qualifier.
    const auto in_named_return = [&](const declaration_binding& binding) {
        const auto at = binding.name->span.begin;
        if (member.kind != declaration_kind::function || member.named_returns.size() < 2 ||
            (binding.name->use != name_use::qualifier &&
             binding.name->name.find("::") != std::string::npos)) {
            return false;
        }
        return std::ranges::any_of(member.named_returns, [&](const auto& named) {
            const auto& span = named.value.type.span;
            return std::pair{span.begin.line, span.begin.column} <= std::pair{at.line, at.column} &&
                std::pair{at.line, at.column} < std::pair{span.end.line, span.end.column};
        });
    };
    for_each_member_binding(type, member, context,
        [&](const ir_declaration& owner, const declaration_binding& binding,
            const ir_declaration*, const ir_declaration* named) {
            const auto& name = binding.name->name;
            if (&owner == &member && is_constant(member) &&
                std::string_view{name}.substr(0, name.find("::")) == type.name) {
                for (const auto& function : type.members) {
                    if (function.kind == declaration_kind::function && function.name == type.name) {
                        needs.push_back(&function);
                    }
                }
            }
            if (named == nullptr || named == &member) return;
            const auto complete = (&owner == &member &&
                                   ((binding.piece == binding_piece::template_head &&
                                     (member.kind == declaration_kind::type ||
                                      in_default(binding.name->span.begin))) ||
                                    is_constant(member) || in_named_return(binding))) ||
                (&owner != &member && is_class_alias(owner) && is_constant(owner) &&
                 binding.piece == binding_piece::value) ||
                // An alias's value defined out of line needs nothing complete
                // in the class.
                (binding.need != binding_need::declared && owner.kind != declaration_kind::function &&
                 (binding.piece != binding_piece::value || &owner == &member ||
                  !is_alias_defined_out_of_line(owner, &context)));
            if (is_class_alias(*named)) needs.push_back(named);
            if (is_nested_type(*named) && head_names_nested(*named)) needs.push_back(named);
            if (is_nested_type(*named) && complete) add_nested(named);
            if (is_type_alias(*named) && complete) {
                auto held = std::vector<const ir_declaration*>{};
                auto seen = std::set<const ir_declaration*>{};
                add_alias_held(*named, context, held, seen);
                for (const auto* inner : held) add_nested(member_of(type, inner, *context.declarations));
            }
            if (named->kind == declaration_kind::function && &owner == &member && is_constant(member)) {
                needs.push_back(named);
            }
            // A declaration, or a nested type's, that names a member function,
            // with its overloads, or, other than a data member's, a data
            // member follows it.
            if (named->kind == declaration_kind::function ||
                (is_data_member(*named) && !is_data_member(member))) {
                for (const auto& other : type.members) {
                    if (other.kind == named->kind && other.name == named->name && &other != &member) {
                        needs.push_back(&other);
                    }
                }
            }
        });
    const auto by_name = [](const ir_declaration* left, const ir_declaration* right) {
        return std::pair{std::string_view{left->name}, left} < std::pair{std::string_view{right->name}, right};
    };
    std::ranges::sort(needs, by_name);
    std::ranges::sort(complete_needs, by_name);
    needs.insert(needs.end(), complete_needs.begin(), complete_needs.end());
    return needs;
}

}

auto order_class_members(const ir_declaration& type, const lowering_context* context)
    -> class_member_order {
    auto result = class_member_order{};
    auto& order = result.members;
    auto placed = std::set<const ir_declaration*>{};
    auto emitted = std::set<const ir_declaration*>{};
    const auto needs_of = [&](const ir_declaration* placing) {
        auto needs = std::vector<const ir_declaration*>{};
        if (context == nullptr) return std::optional{needs};
        for (const auto* need : class_member_needs(type, *placing, *context)) {
            if (!is_data_member(*need)) {
                needs.push_back(need);
                continue;
            }
            auto before = std::vector<const ir_declaration*>{};
            for (const auto& other : type.members) {
                if (is_data_member(other) && !emitted.contains(&other)) {
                    if (placed.contains(&other)) {
                        before.clear();
                        break;
                    }
                    before.push_back(&other);
                }
                if (&other == need) break;
            }
            needs.insert(needs.end(), before.begin(), before.end());
        }
        return std::optional{needs};
    };
    for (const auto& member : type.members) {
        visit_needs_first(&member,
            [&](const ir_declaration* value) { return placed.insert(value).second; }, needs_of,
            [&](const ir_declaration* value) {
                order.push_back(value);
                emitted.insert(value);
            });
    }
    // Whether the helper base of a data member of `nested`, which precedes it, names it.
    const auto helper_names = [&](const ir_declaration& nested) {
        return context != nullptr && std::ranges::any_of(nested.members, [&](const ir_declaration& member) {
            return !member.base_helper.empty() &&
                std::ranges::any_of(context->bindings->of(member.symbol), [&](const auto& binding) {
                    return bound_declaration(binding, *context) == &nested;
                });
        });
    };
    // The members that the declarations of the members placed so far name.
    auto earlier_names = std::set<const ir_declaration*>{};
    for (const auto* member : order) {
        if (member->kind == declaration_kind::type && member->alias.empty() &&
            (earlier_names.contains(member) || helper_names(*member))) {
            result.declared_first.insert(member);
        }
        if (context != nullptr) {
            for_each_member_binding(type, *member, *context,
                [&](const ir_declaration&, const declaration_binding&, const ir_declaration*,
                    const ir_declaration* named) {
                    if (named != nullptr && named != member) earlier_names.insert(named);
                });
        }
    }
    return result;
}

auto out_of_line_order(const ir_declaration& type, const lowering_context* context)
    -> std::vector<const ir_declaration*> {
    const auto& lowering = context_or_default(context);
    auto ordered = std::set<const ir_declaration*>{};
    for (const auto& member : type.members) {
        if (is_nested_type(member) || is_alias_defined_out_of_line(member, context)) {
            ordered.insert(&member);
        }
    }
    auto result = std::vector<const ir_declaration*>{};
    auto placed = std::set<const ir_declaration*>{};
    const auto needs_of = [&](const ir_declaration* member) {
        auto needs = std::vector<const ir_declaration*>{};
        if (lowering.bindings == nullptr || lowering.declarations == nullptr) {
            return std::optional{std::move(needs)};
        }
        const auto& index = *lowering.declarations;
        const auto add_named = [&](const ir_declaration& alias) {
            for (const auto& binding : lowering.bindings->of(alias.symbol)) {
                if (binding.piece != binding_piece::type && binding.piece != binding_piece::value) {
                    continue;
                }
                // The member of `type` that holds what it names.
                for (const auto* at = bound_declaration(binding, lowering); at != nullptr;
                     at = index.parent(*at)) {
                    const auto* parent = index.parent(*at);
                    if (parent != &type) continue;
                    if (ordered.contains(at)) needs.push_back(at);
                    break;
                }
            }
        };
        const auto add_nested = [&](const auto& inner, const ir_declaration& nested) -> void {
            for (const auto& value : nested.members) {
                if (is_nested_type(value)) inner(inner, value);
                else if (is_alias_defined_out_of_line(value, context)) add_named(value);
            }
        };
        if (is_nested_type(*member)) add_nested(add_nested, *member);
        else if (ordered.contains(member)) add_named(*member);
        return std::optional{std::move(needs)};
    };
    for (const auto& member : type.members) {
        visit_needs_first(&member,
            [&](const ir_declaration* value) { return placed.insert(value).second; }, needs_of,
            [&](const ir_declaration* value) { result.push_back(value); });
    }
    return result;
}

}
