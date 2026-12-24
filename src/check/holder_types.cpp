#include "holder_types.hpp"

#include "../chain.hpp"
#include "../expression_queries.hpp"

#include <algorithm>
#include <array>
#include <set>

namespace cppfrontier::safety_detail {

namespace {

// The number of types `type` is written with: itself and those it names.
auto type_nodes(const type_id& type) -> std::size_t {
    auto result = std::size_t{1};
    for (const auto& child : type.children) result += type_nodes(child);
    for (const auto& component : type.components) {
        for (const auto& argument : component.arguments) result += type_nodes(argument);
    }
    return result;
}

}

holder_types::holder_types(const ir_program& program, const scope_model& scopes, const known_types& types)
    : program_{program}, scopes_{scopes}, types_{types} {
    for (const auto* declarations : {&program.declarations, &program.included}) {
        ir_detail::visit_declarations(*declarations, [&](const ir_declaration& value) {
            if (value.kind == declaration_kind::type) declared_types_.emplace(value.symbol, &value);
        });
    }
}

auto holder_types::move_only(const scope_entry& entry) const -> bool {
    const auto type = types_.type_of(entry);
    if (!type) return false;
    const auto named = unaliased(type->type, scopes_, type->point);
    const auto& core = named.core();
    if (core.kind != type_kind::name || pointer_depth(named) != 0) return false;
    if (core.components.size() == 2 && core.components.front().identifier == "std") {
        static constexpr auto standard = std::array<std::string_view, 7>{
            "unique_ptr", "move_only_function", "thread", "jthread", "future", "promise",
            "packaged_task"};
        return std::ranges::find(standard, core.components.back().identifier) !=
            standard.end();
    }
    const auto* declared = types_.declared_type({named, type->point});
    const auto found = declared != nullptr ? declared_types_.find(declared->symbol) : declared_types_.end();
    if (found == declared_types_.end()) return false;
    const auto has = [&](ir_declaration::special_member_kind kind) {
        return std::ranges::any_of(found->second->members, [&](const ir_declaration& member) {
            return member.special_member == kind;
        });
    };
    using enum ir_declaration::special_member_kind;
    return has(move_constructor) && !has(copy_constructor);
}

auto holder_types::std_type_name(const type_id& type, scope_point point) const -> std::string {
    const auto named = in_std(unaliased(type, scopes_, point), scopes_, point);
    const auto& names = named.core().components;
    return named.core().kind == type_kind::name && pointer_depth(named) == 0 &&
            names.size() == 2 && names[0].identifier == "std"
        ? names[1].identifier : std::string{};
}

auto holder_types::is_atomic_ref(const type_id& type, scope_point point) const -> bool {
    return std_type_name(type, point) == "atomic_ref";
}

auto holder_types::may_be_of(const scope_entry* target, const scope_entry& constructed) const
    -> bool {
    const auto& types = types_;
    const auto type = target != nullptr ? types.type_of(*target) : std::nullopt;
    if (!type) return true;
    if (types.is_scalar(*type)) return false;
    const auto* declared = types.declared_type(*type);
    if (declared != nullptr) declared = scopes_.aliased(*declared);
    return declared == nullptr || declared == &constructed || !declared->bases.empty();
}

auto holder_types::same_class_type(const known_type& first, const known_type& second) const
    -> bool {
    const auto core = [&](const known_type& known) {
        auto result = unaliased(known.type, scopes_, known.point).core();
        std::erase_if(result.text, [](char c) { return c == ' '; });
        return result;
    };
    const auto from = core(first);
    const auto to = core(second);
    return from.kind == type_kind::name && to.kind == type_kind::name &&
        from.text == to.text &&
        types_.declared_type({from, first.point}) ==
            types_.declared_type({to, second.point});
}

auto holder_types::declared_type_of(const scope_entry& entry) const
    -> std::optional<known_type> {
    const auto type = types_.type_of(entry);
    return type ? std::optional{undecltyped(*type)} : std::nullopt;
}

auto holder_types::undecltyped(known_type type) const -> known_type {
    // The locals followed: `decltype(p)` of a `p` that leads back to itself stays.
    auto followed = chain<const scope_entry*>{};
    while (true) {
        const auto named = unaliased(type.type, scopes_, type.point);
        const auto& core = named.core();
        auto operand = std::string_view{core.text};
        if (core.kind != type_kind::decltype_of || !operand.starts_with("decltype(") ||
            !operand.ends_with(")")) {
            break;
        }
        operand = operand.substr(9, operand.size() - 10);
        while (operand.starts_with(' ')) operand.remove_prefix(1);
        while (operand.ends_with(' ')) operand.remove_suffix(1);
        const auto* source = scopes_.lookup(operand, type.point);
        if (source == nullptr || source->cpp1 != nullptr || !followed.add(source)) break;
        const auto next = types_.type_of(*source);
        if (!next || next->type.text == type.type.text) break;
        type = *next;
    }
    return type;
}

auto holder_types::unseen_type(const type_id& type, scope_point point) const -> bool {
    const auto named = unaliased(type, scopes_, point);
    const auto& core = named.core();
    if (pointer_depth(named) != 0) return false;
    if (dependent_type(named, point) || core.is_dependent) return true;
    return core.kind == type_kind::name && !core.components.empty() &&
        core.components.front().identifier != "std" &&
        types_.declared_type({named, point}) == nullptr &&
        cpp1_class(core, point) == nullptr;
}

auto holder_types::type_erased_callable(const type_id& type, scope_point point) const -> bool {
    const auto named = unaliased(type, scopes_, point);
    const auto& names = named.core().components;
    return named.core().kind == type_kind::name && pointer_depth(named) == 0 &&
        names.size() == 2 && names[0].identifier == "std" &&
        (names[1].identifier == "function" || names[1].identifier == "move_only_function" ||
         names[1].identifier == "copyable_function" ||
         names[1].identifier == "function_ref");
}

auto holder_types::receiver_cpp1_class(const expression_text& tree, const expression& receiver,
                                       scope_point point) const
    -> const cpp1_model::declaration* {
    const auto type = types_.type_of(tree, receiver, point);
    if (!type) return nullptr;
    const auto named = unaliased(type->type, scopes_, type->point);
    return pointer_depth(named) == 0 ? cpp1_class(named.core(), type->point) : nullptr;
}

auto holder_types::cpp1_class(const type_id& core, scope_point point) const
    -> const cpp1_model::declaration* {
    if (core.kind != type_kind::name || core.components.empty()) return nullptr;
    auto name = std::string{core.is_global ? "::" : ""};
    for (const auto& component : core.components) {
        name += (name.empty() || name == "::" ? "" : "::") + component.identifier;
    }
    if (scopes_.lookup(name, point) != nullptr) return nullptr;
    for (const auto* declared : cpp1_declarations(name, point)) {
        if (declared->kind == cpp1_model::declaration_kind::type) return declared;
    }
    return nullptr;
}

auto holder_types::cpp1_declarations(std::string_view name, scope_point point) const
    -> std::vector<const cpp1_model::declaration*> {
    auto result = std::vector<const cpp1_model::declaration*>{};
    for (const auto* entry : scopes_.lookup_cpp1(name, point)) result.push_back(entry->cpp1);
    return result;
}

auto holder_types::is_decltype(const type_id& type, scope_point point) const -> bool {
    return unaliased(type, scopes_, point).core().kind == type_kind::decltype_of;
}

auto holder_types::dependent_type(const type_id& type, scope_point point) const -> bool {
    const auto named = unaliased(type, scopes_, point);
    const auto& core = named.core();
    if (core.kind == type_kind::decltype_of) return true;
    if (core.kind != type_kind::name || core.components.size() != 1) return false;
    const auto* entry = scopes_.lookup(core.components.front().identifier, point);
    return entry != nullptr && entry->kind == scope_model::entry_kind::template_parameter;
}

auto holder_types::holder_result(const type_id& type, scope_point point) const -> bool {
    const auto named = unaliased(type, scopes_, point);
    return pointer_depth(named) > 0 || is_holder_type(named, point);
}

auto holder_types::mutable_span(const std::optional<known_type>& type) const -> bool {
    if (!type) return false;
    const auto named = unaliased(type->type, scopes_, type->point);
    const auto& components = named.core().components;
    return named.core().kind == type_kind::name && pointer_depth(named) == 0 &&
        components.size() == 2 &&
        components.front().identifier == "std" && components.back().identifier == "span" &&
        (components.back().arguments.empty() ||
         components.back().arguments.front().kind != type_kind::constant);
}

auto holder_types::holds_pointers(const type_id& type, scope_point point,
                                  bool wrappers) const -> bool {
    const auto named = unaliased(type, scopes_, point);
    if (pointer_depth(named) > 0) return !wrappers;
    const auto& core = named.core();
    if (core.kind != type_kind::name) return false;
    if (core.components.size() == 2 && core.components[0].identifier == "std" &&
        core.components[1].identifier == "reference_wrapper") {
        return true;
    }
    return std::ranges::any_of(core.components, [&](const type_name_component& component) {
        return std::ranges::any_of(component.arguments, [&](const type_id& argument) {
            return holds_pointers(argument, point, wrappers);
        });
    });
}

auto holder_types::is_weak_pointer(const type_id& type) -> bool {
    const auto& core = type.core();
    return core.kind == type_kind::name && pointer_depth(type) == 0 &&
        core.components.size() == 2 && core.components.front().identifier == "std" &&
        core.components.back().identifier == "weak_ptr";
}

auto holder_types::observes(const scope_entry& entry) const -> bool {
    if (const auto found = observes_.find(&entry); found != observes_.end()) {
        return found->second;
    }
    // False while it is found, for a cycle of `decltype`s.
    observes_.emplace(&entry, false);
    const auto result = find_observes(entry);
    observes_[&entry] = result;
    return result;
}

auto holder_types::find_observes(const scope_entry& entry) const -> bool {
    const auto type = types_.type_of(entry);
    if (observes(type)) return true;
    if (entry.declaring_statement == nullptr) return false;
    const parsed_expression* initializer = nullptr;
    auto point = scopes_.at(*entry.declaring_statement);
    if (const auto* form =
            std::get_if<statement::declaration_form>(&entry.declaring_statement->form)) {
        if (form->declaration) initializer = &form->declaration->initializer;
    }
    else if (const auto* block =
                 std::get_if<statement::block_form>(&entry.declaring_statement->form)) {
        for (const auto& parameter : block->parameters) {
            if (&parameter.value == entry.declared_parameter) {
                initializer = &parameter.initializer;
                point = scopes_.at(parameter);
            }
        }
    }
    if (initializer == nullptr || initializer->empty()) return false;
    const auto& tree = initializer->tree();
    auto captures = false;
    for_each_mention(tree, scopes_, [&](const mention& value) {
        if (captures || value.capture == nullptr) return;
        const auto& capture = value.capture->tree();
        const auto* whole = whole_expression(capture);
        if (whole == nullptr || !is_single_name(*whole)) return;
        const auto* named = scopes_.lookup(capture.tokens[whole->first].text, point);
        captures = named != nullptr && named != &entry && observes(*named);
    }, &program_.function_expressions);
    if (captures) return true;
    if (type && !dependent(*type) && !deduced_arguments(*type)) return false;
    const auto* whole = whole_expression(tree);
    return whole != nullptr && observing_value(tree, *whole, point, entry);
}

auto holder_types::deduced_arguments(const known_type& type) const -> bool {
    const auto named = unaliased(type.type, scopes_, type.point);
    const auto& components = named.core().components;
    return named.core().kind == type_kind::name && pointer_depth(named) == 0 &&
        components.size() == 2 && components.front().identifier == "std" &&
        components.back().arguments.empty();
}

auto holder_types::dependent(const known_type& type) const -> bool {
    const auto named = unaliased(type.type, scopes_, type.point);
    return pointer_depth(named) == 0 &&
        (dependent_type(named, type.point) || named.core().is_dependent);
}

auto holder_types::observing_value(const expression_text& tree, const expression& node,
                                   scope_point point, const scope_entry& entry) const
    -> bool {
    const auto& value = ungrouped(tree.tokens, node);
    if (is_single_name(value)) {
        const auto* named = scopes_.lookup(tree.tokens[value.first].text, point);
        return named != nullptr && named != &entry && observes(*named);
    }
    const auto type = types_.type_of(tree, value, point);
    if (observes(type)) return true;
    if (type && !dependent(*type) && !deduced_arguments(*type)) return false;
    // A member of one, `p.first` for `p := std::pair(h, 1);`.
    if (value.kind == expression_kind::member && tree.tokens[value.op].text == "." &&
        value.children.size() == 2) {
        return observing_value(tree, value.children.front(), point, entry);
    }
    if (value.kind != expression_kind::call ||
        (tree.tokens[value.op].text != "(" && tree.tokens[value.op].text != "{")) {
        return false;
    }
    if (std::ranges::any_of(element_parts(value), [&](const expression& argument) {
            return observing_value(tree, argument, point, entry);
        })) {
        return true;
    }
    if (tree.tokens[value.op].text != "(") return false;
    const auto candidates = types_.callees(tree, value, point);
    return std::ranges::any_of(candidates.functions, [&](const ir_declaration* function) {
        return function->deduction == return_deduction::by_value &&
            returns_observing(*function);
    });
}

auto holder_types::returns_observing(const ir_declaration& function) const -> bool {
    if (const auto known = observing_returns_.find(&function);
        known != observing_returns_.end()) {
        return known->second;
    }
    observing_returns_[&function] = false;
    const auto observing = [&](const parsed_expression& text, scope_point point) {
        if (text.empty()) return false;
        const auto* whole = whole_expression(text.tree());
        return whole != nullptr && observes(types_.type_of(text.tree(), *whole, point));
    };
    auto result = false;
    if (const auto* body = function.function_statements.get()) {
        ir_detail::visit_statements(body->statements, [&](const statement& value) {
            const auto* returned = std::get_if<statement::expression_form>(&value.form);
            result = result || (returned != nullptr &&
                                value.kind == statement_kind::return_statement &&
                                observing(returned->text, scopes_.at(value)));
        });
    }
    else {
        result = observing(expression_body_text(function.body), scopes_.inside(function.symbol));
    }
    observing_returns_[&function] = result;
    return result;
}

auto holder_types::observing_decltype(const known_type& type) const -> bool {
    const auto& core = type.type.core();
    auto operand = std::string_view{core.text};
    if (core.kind != type_kind::decltype_of || !operand.starts_with("decltype(") ||
        !operand.ends_with(")")) {
        return false;
    }
    operand = operand.substr(9, operand.size() - 10);
    while (operand.starts_with(' ')) operand.remove_prefix(1);
    while (operand.ends_with(' ')) operand.remove_suffix(1);
    const auto* source = scopes_.lookup(operand, type.point);
    return source != nullptr && source->cpp1 == nullptr &&
        source->kind == scope_model::entry_kind::object && observes(*source);
}

auto holder_types::observes(const std::optional<known_type>& type) const -> bool {
    auto path = std::vector<std::pair<const scope_entry*, std::size_t>>{};
    return observes(type, path);
}

auto holder_types::observes(const std::optional<known_type>& type,
                            std::vector<std::pair<const scope_entry*, std::size_t>>& path) const -> bool {
    if (!type) return false;
    const auto resolved = undecltyped(*type);
    if (observing_decltype(resolved)) return true;
    const auto named = unaliased(resolved.type, scopes_, resolved.point);
    const auto& components = named.core().components;
    if (named.core().kind != type_kind::name || pointer_depth(named) != 0) return false;
    const auto* declared = types_.declared_type({named, resolved.point});
    const auto standard = components.size() == 2 && components.front().identifier == "std";
    if (is_weak_pointer(named) ||
        ((standard || (declared == nullptr && cpp1_class(named.core(), resolved.point))) &&
         std::ranges::any_of(components.back().arguments, [&](const type_id& argument) {
             return observes(known_type{argument, resolved.point}, path);
         }))) {
        return true;
    }
    const auto found = declared != nullptr ? declared_types_.find(declared->symbol) : declared_types_.end();
    if (found == declared_types_.end()) return false;
    const auto& value = *found->second;
    // A `decltype(x)` argument names a local where it is written, so it
    // is substituted as the type it stands for, or as a `std::weak_ptr`
    // for a local of unknown type that observes.
    auto written = components.back();
    auto size = std::size_t{0};
    for (auto& argument : written.arguments) {
        const auto held = undecltyped({argument, resolved.point});
        argument = observing_decltype(held) ? parse_type("std::weak_ptr<void>") : held.type;
        size += type_nodes(argument);
    }
    if (std::ranges::any_of(path, [&](const auto& reached) {
            return reached.first == declared && reached.second <= size;
        })) {
        return false;
    }
    path.emplace_back(declared, size);
    const auto held = [&](const type_id& member, scope_point point) {
        return observes(types_.specialized({member, point},
                                                     declared->template_parameters,
                                                     written, resolved.point),
                        path);
    };
    const auto result = std::ranges::any_of(value.members, [&](const ir_declaration& member) {
               return member.kind == declaration_kind::object && member.alias.empty() &&
                   held(member.type, scopes_.inside(member.symbol));
           }) ||
        std::ranges::any_of(value.held_types, [&](const type_id& alternative) {
            return held(alternative, scopes_.inside(value.symbol));
        }) ||
        std::ranges::any_of(declared->bases, [&](const type_id& base) {
            return held(base, declared->point());
        });
    path.pop_back();
    return result;
}

auto holder_types::is_holder_type(const type_id& type, scope_point point) const -> bool {
    const auto named = unaliased(type, scopes_, point);
    if (known_types::contains_standard_view(named)) return true;
    const auto& core = named.core();
    if (core.kind != type_kind::name || pointer_depth(named) != 0) return false;
    for (const auto& component : core.components) {
        for (const auto& argument : component.arguments) {
            if (pointer_depth(unaliased(argument, scopes_, point)) > 0 ||
                is_holder_type(argument, point)) {
                return true;
            }
        }
    }
    const auto* declared = types_.declared_type({named, point});
    return declared != nullptr && holder_members(*declared);
}

auto holder_types::holder_members(const scope_entry& type) const -> bool {
    if (const auto known = holder_types_.find(&type); known != holder_types_.end()) {
        return known->second;
    }
    holder_types_[&type] = false;
    const auto declaration = declared_types_.find(type.symbol);
    if (declaration == declared_types_.end()) return false;
    const auto refers = [&](const type_id& member, scope_point point) {
        const auto named = unaliased(member, scopes_, point);
        return pointer_depth(named) > 0 || named.core().kind == type_kind::decltype_of ||
            is_reference_type(member, scopes_, point) || is_holder_type(member, point);
    };
    const auto& value = *declaration->second;
    const auto result =
        std::ranges::any_of(value.members, [&](const ir_declaration& member) {
            return member.kind == declaration_kind::object && member.alias.empty() &&
                refers(member.type, scopes_.inside(member.symbol));
        }) ||
        std::ranges::any_of(value.held_types, [&](const type_id& held) {
            return refers(held, scopes_.inside(value.symbol));
        }) ||
        std::ranges::any_of(type.bases, [&](const type_id& base) {
            return refers(base, type.point());
        });
    holder_types_[&type] = result;
    return result;
}

auto holder_types::owns_data(const known_type& type) const -> bool {
    if (const auto* function = type.returned_by) {
        const auto inside = scopes_.inside(function->symbol);
        return std::ranges::all_of(function->named_returns,
            [&](const initialized_parameter& named) {
                return owns_data(named.value.type, inside);
            });
    }
    return owns_data(type.type, type.point);
}

auto holder_types::owns_data(const type_id& type, scope_point point) const -> bool {
    const auto named = unaliased(type, scopes_, point);
    const auto& core = named.core();
    if (pointer_depth(named) > 0) return false;
    if (core.kind == type_kind::fundamental) return !core.is_void();
    if (core.kind != type_kind::name) return false;
    if (is_standard_integer_alias(core.text)) return true;
    const auto& names = core.components;
    const auto arguments_own = std::ranges::all_of(names, [&](const auto& component) {
        return std::ranges::all_of(component.arguments, [&](const type_id& argument) {
            return argument.kind == type_kind::expression || owns_data(argument, point);
        });
    });
    if (!arguments_own) return false;
    if (names.size() == 2 && names.front().identifier == "std") {
        // A string, or a class that holds no data.
        static const auto plain = std::set<std::string_view>{
            "string", "wstring", "u8string", "u16string", "u32string", "char_traits",
            "allocator", "less", "greater", "hash", "equal_to", "default_delete", "monostate"};
        // A template whose arguments are written: `std::pair(a, b)` deduces them.
        static const auto templates = std::set<std::string_view>{
            "basic_string", "vector", "deque", "list", "forward_list", "map", "multimap",
            "set", "multiset", "unordered_map", "unordered_multimap", "unordered_set",
            "unordered_multiset", "unique_ptr", "shared_ptr", "optional", "variant",
            "tuple", "pair", "array", "expected", "bitset", "complex"};
        const auto& last = names.back();
        return plain.contains(last.identifier) ||
            (templates.contains(last.identifier) && !last.arguments.empty());
    }
    // A duration or time point of `std::chrono` holds a number.
    if (names.size() == 3 && names[0].identifier == "std" && names[1].identifier == "chrono") {
        static const auto chrono = std::set<std::string_view>{
            "duration", "time_point", "nanoseconds", "microseconds", "milliseconds", "seconds",
            "minutes", "hours", "days", "weeks", "months", "years", "sys_days", "sys_seconds"};
        return chrono.contains(names.back().identifier);
    }
    // The runtime's Taylor series, which `@autodiff` uses, holds an array of its `R`.
    if (names.size() == 2 && names.front().identifier == "cpp2" &&
        names.back().identifier == "taylor" && names.back().arguments.size() == 2) {
        return true;
    }
    const auto* declared = types_.declared_type({named, point});
    return declared != nullptr && owning_members(*declared);
}

auto holder_types::owning_members(const scope_entry& type) const -> bool {
    if (const auto known = owning_types_.find(&type); known != owning_types_.end()) {
        return known->second;
    }
    owning_types_[&type] = true;
    const auto declaration = declared_types_.find(type.symbol);
    const auto result = declaration != declared_types_.end() && declaration->second->alias.empty() &&
        std::ranges::all_of(declaration->second->members, [&](const ir_declaration& member) {
            if (member.kind == declaration_kind::function) {
                return member.parameters.empty() ||
                    member.parameters.front().this_specifier == virtual_specifier::none;
            }
            return member.kind != declaration_kind::object || !member.alias.empty() ||
                owns_data(member.type, scopes_.inside(member.symbol));
        }) &&
        std::ranges::all_of(declaration->second->held_types, [&](const type_id& held) {
            return owns_data(held, scopes_.inside(type.symbol));
        }) &&
        std::ranges::all_of(type.bases, [&](const type_id& base) {
            return owns_data(base, type.point());
        });
    owning_types_[&type] = result;
    return result;
}

}  // namespace cppfrontier::safety_detail
