// The safety checks of what may dangle: returns and escaping captures that
// refer into the function, and temporaries that a view or pointer outlives.

#include "../diagnostic_codes.hpp"
#include "../expression_queries.hpp"
#include "../interpolation.hpp"
#include "../metafunction_names.hpp"
#include "../name_spelling.hpp"
#include "../source_nodes.hpp"
#include "dangling.hpp"
#include "program_texts.hpp"
#include "../chain.hpp"
#include "typed_detail.hpp"

namespace cppfrontier::safety_detail {

namespace {

constexpr auto interpolation_lifetime_code = "interpolation-lifetime";

// The member functions that return an iterator, a pair of iterators or a
// pointer into the object they are called on, or into the object a smart pointer owns (`get`).
constexpr auto iterator_members = std::array<std::string_view, 15>{
    "begin", "end", "cbegin", "cend", "rbegin", "rend", "crbegin", "crend", "find",
    "lower_bound", "upper_bound", "equal_range", "data", "c_str", "get"};

// The inserting member functions of a standard container that return an
// iterator into it or a pair of one and a `bool`.
constexpr auto inserting_members = std::array<std::string_view, 4>{
    "emplace", "try_emplace", "insert", "insert_or_assign"};

// The name a returned value refers into: the leading name of a chain of member
// accesses, subscripts, calls, postfix operators and `as` casts, which may
// return the value a `std::variant`, `std::any` or `std::optional` holds,
// through parentheses and `move` and `forward`, up to a postfix `*`, which
// dereferences and so leaves the name.
auto returned_value(const expression_text& tree, const expression* value) -> const expression* {
    while (value != nullptr &&
           (value->kind == expression_kind::call || value->kind == expression_kind::subscript ||
            value->kind == expression_kind::member ||
            (value->kind == expression_kind::is_as && tree.tokens[value->op].text == "as") ||
            (value->kind == expression_kind::postfix && tree.tokens[value->op].text != "*") ||
            (value->kind == expression_kind::argument && tree.tokens[value->op].text != "out" &&
             tree.tokens[value->op].text != "copy") ||
            (value->kind == expression_kind::group && value->children.size() == 1))) {
        value = &value->children.front();
    }
    return value;
}

auto returned_name(const expression_text& tree, const expression* value) -> std::string_view {
    value = returned_value(tree, value);
    if (value == nullptr || value->kind != expression_kind::name ||
        tree.tokens[value->first].kind != expression_token_kind::identifier) {
        return {};
    }
    return tree.tokens[value->first].text;
}

auto returned_name(const parsed_expression& text) -> std::string_view {
    return returned_name(text.tree(), whole_expression(text.tree()));
}

// Adds the referents of the statement, range and catch parameters of `statements`.
auto add_parameter_referents(const statement_list& statements, const scope_model& scopes,
                             parameter_referents& referents) -> void {
    for (const auto& statement_ptr : statements) {
        const auto& statement = *statement_ptr;
        if (const auto* block = std::get_if<statement::block_form>(&statement.form)) {
            for (const auto& parameter : block->parameters) {
                const auto at = scopes.at(parameter);
                referents.parameters[&parameter.value] = constructs_object(parameter)
                    ? parameter_referent{}
                    : parameter_referent{&parameter.initializer, at,
                                         parameter.value.passing == passing_style::copy &&
                                             !is_reference_type(parameter.value.type, scopes, at)};
            }
            for (const auto& handler : block->handlers) referents.parameters[&handler.caught] = {};
        }
        else if (const auto* loop = std::get_if<statement::loop_form>(&statement.form);
                 loop != nullptr && loop->range_parameter) {
            const auto at = scopes.at(statement);
            referents.parameters[&*loop->range_parameter] =
                loop->range_parameter->passing == passing_style::copy &&
                    !is_reference_type(loop->range_parameter->type, scopes, at)
                ? parameter_referent{} : parameter_referent{&loop->condition, at};
        }
        for_each_nested_list(statement, [&](const statement_list& nested) {
            add_parameter_referents(nested, scopes, referents);
        });
    }
}

}  // namespace

auto referents_of(const ir_declaration& function, const scope_model& scopes, const known_types& types)
    -> parameter_referents {
    auto result = parameter_referents{{}, {}, &types};
    add_parameter_referents(function.function_statements->statements, scopes, result);
    auto checked = std::set<const function_body*>{};
    visit_declaration_texts(function, scopes, [&](const parsed_expression& text, source_span, scope_point point) {
        for_each_mention(text.tree(), scopes, [&](const mention& value) {
            if (value.role != mention_role::assigned && value.role != mention_role::out) return;
            if (const auto* entry = scopes.lookup(value.name(), point)) result.assigned.insert(entry);
        });
    }, checked);
    return result;
}

namespace {

// The value that the local `entry` is bound to when it is a reference: a
// condition binding's subject, or the
// initializer of a local whose type is visibly a reference; else null.
auto bound_value(const scope_model::entry& entry, const scope_model& scopes)
    -> std::pair<const expression_text*, const expression*> {
    const auto& declaring = *entry.declaring_statement;
    if (const auto* condition = condition_of(declaring)) {
        const auto& tree = condition->tree();
        return {&tree, bound_subject(tree, tree.root, entry.name).first};
    }
    const auto* form = std::get_if<statement::declaration_form>(&declaring.form);
    if (form != nullptr && form->declaration && !form->declaration->initializer.empty() &&
        is_reference_type(form->declaration->type, scopes, scopes.at(declaring))) {
        const auto& tree = form->declaration->initializer.tree();
        return {&tree, whole_expression(tree)};
    }
    return {nullptr, nullptr};
}

}  // namespace

// The name that the local `entry` refers into when it is a reference (see
// `bound_value`); else empty.
auto bound_name(const scope_model::entry& entry, const scope_model& scopes) -> std::string_view {
    const auto [tree, value] = bound_value(entry, scopes);
    return tree == nullptr ? std::string_view{} : returned_name(*tree, value);
}

// Whether a value of `type` holds its elements: of an owning standard type
// (`known_types::is_owning_standard`), as a standard string or container, or
// a `std::array`.
auto holds_elements(const type_id& type) -> bool {
    const auto& core = type.core();
    return pointer_depth(type) == 0 &&
        (known_types::is_owning_standard(type) ||
         (core.kind == type_kind::name && core.components.size() == 2 &&
          core.components[0].identifier == "std" && core.components[1].identifier == "array"));
}

namespace {

// Whether `cpp2::impl::in` passes a value of `type`, looked up at `at`, by
// reference, as it does every class: a standard string or container
// (`holds_elements`), smart pointer, `std::function` or `std::any`
// (`known_types::is_owning_standard`), a standard view, a `std::optional`, `std::expected`,
// `std::pair`, `std::tuple` or `std::variant`, or a type declared here, in
// Cpp2, or a type or alias that Cpp1 lines declare, which may be a class;
// a Cpp1 enumeration is passed by value.
auto in_passes_by_reference(const type_id& type, const scope_model& scopes, scope_point at) -> bool {
    if (holds_elements(type) || known_types::is_standard_view(type)) return true;
    const auto& core = type.core();
    if (core.kind == type_kind::name && pointer_depth(type) == 0 &&
        core.components.size() == 2 && core.components[0].identifier == "std" &&
        std::set<std::string_view>{"optional", "expected", "pair", "tuple", "variant"}.contains(
            core.components[1].identifier)) {
        return true;
    }
    if (core.kind != type_kind::name || pointer_depth(type) > 0 || !at.valid()) return false;
    auto name = std::string{core.is_global ? "::" : ""};
    for (const auto& component : core.components) {
        name += (name.empty() || name == "::" ? "" : "::") + component.identifier;
    }
    const auto* found = scopes.lookup(name, at);
    if (found == nullptr) {
        const auto cpp1 = scopes.lookup_cpp1(name, at);
        // A Cpp1 enumeration is passed by value, as a scalar.
        return !cpp1.empty() && std::ranges::all_of(cpp1, [&](const scope_model::entry* value) {
            return value->cpp1->kind == cpp1_model::declaration_kind::alias ||
                (value->cpp1->kind == cpp1_model::declaration_kind::type && !value->cpp1->enumeration);
        });
    }
    found = scopes.resolve(*found);
    if (found != nullptr) found = scopes.aliased(*found);
    return found != nullptr && found->kind == scope_model::entry_kind::type &&
        found->alias.empty() && found->cpp1 == nullptr;
}

// Whether a value returned from `function` that leads with `name`, looked up
// at `at`, refers into an object the function owns: a local or a `copy` or
// `move` parameter, and, with `reference`, an `in` parameter, which may be
// passed by value (`in_parameter_by_reference`, `in_passes_by_reference`); `this` and a parameter whose
// type is visibly a reference are always the caller's object. A statement,
// range or catch parameter refers into what its referent does, except that, with `reference`, a typed
// `in` one not of a reference type is owned, as `cpp2::impl::in<T>` may be a
// copy, and so does a local that is a reference (`bound_name`); one bound to
// what names nothing, such as a literal, is owned. An invalid `at` is an
// expression body, which has no locals.
auto refers_into_function(std::string_view name, const ir_declaration& function,
                          const scope_model& scopes, scope_point at, bool reference,
                          const parameter_referents& referents = {},
                          std::set<const scope_model::entry*> followed = {}) -> bool;

// Whether `function` takes its `in` parameter of `type` as `T const&`, not
// `cpp2::impl::in<T>`: the type names a template parameter of the function,
// of the class template whose constructor it is, or of a function template
// enclosing a function expression.
auto in_parameter_by_reference(const ir_declaration& function, const type_id& type) -> bool {
    const auto names = [&](const std::vector<template_parameter>& parameters) {
        return std::ranges::any_of(parameters, [&](const template_parameter& value) {
            return !value.name.empty() && mentions_name(type, value.name);
        });
    };
    return names(function.template_parameters) || names(function.owner_template_parameters) ||
        std::ranges::any_of(function.enclosing_function_template_names,
                            [&](const std::string& name) { return mentions_name(type, name); });
}

// Whether `value` of `tree`, looked up at `at`, holds what it points to, as
// a `std::optional`, `std::expected` or `std::unique_ptr` does, so that `o*`
// refers into `o`.
auto owns_pointee(const expression_text& tree, const expression& value,
                  const ir_declaration& function, const scope_model& scopes, scope_point at,
                  const parameter_referents& referents) -> bool {
    const auto type = referents.types == nullptr ? std::nullopt
        : referents.types->type_of(tree, value, at.valid() ? at : scopes.inside(function.symbol));
    if (!type || pointer_depth(type->type) > 0) return false;
    const auto& core = type->type.core();
    return core.kind == type_kind::name && core.components.size() == 2 &&
        core.components[0].identifier == "std" &&
        (core.components[1].identifier == "optional" ||
         core.components[1].identifier == "expected" ||
         core.components[1].identifier == "unique_ptr");
}

// The initializer of the local or statement parameter `found`, with the point
// it is looked up at; null for another name, one the function assigns or
// one without an initializer to follow (`parameter_referent`).
auto local_initializer(const scope_model::entry& found, const scope_model& scopes,
                       const parameter_referents& referents)
    -> std::pair<const parsed_expression*, scope_point> {
    if ((found.kind != scope_model::entry_kind::object &&
         found.kind != scope_model::entry_kind::statement_parameter) || found.is_static_or_alias ||
        referents.assigned.contains(&found)) {
        return {};
    }
    if (const auto referent = referents.parameters.find(found.declared_parameter);
        referent != referents.parameters.end()) {
        return {referent->second.text, referent->second.at};
    }
    const auto* form = found.declared_parameter != nullptr ||
            found.declaring_statement == nullptr ? nullptr
        : std::get_if<statement::declaration_form>(&found.declaring_statement->form);
    if (form == nullptr || !form->declaration || form->declaration->initializer.empty()) return {};
    return {&form->declaration->initializer, scopes.at(*found.declaring_statement)};
}

// The standard algorithms that return an iterator into the range they are
// given first, `std::find(x.begin(), x.end(), v)` or `std::ranges::max_element(x)`.
constexpr auto iterator_algorithms = std::array<std::string_view, 19>{
    "find", "find_if", "find_if_not", "find_end", "find_first_of", "adjacent_find", "search",
    "search_n", "lower_bound", "upper_bound", "partition_point", "min_element", "max_element",
    "is_sorted_until", "is_heap_until", "remove", "remove_if", "unique", "partition"};

}  // namespace

// The object that `node` of `tree` is an iterator or pointer into, or an
// inserting iterator of: `x` of `x.begin()` or another of
// `iterator_members` but `get`, of `inserting_members`, also the `first`
// of a pair one returns or either of `x.equal_range(k)` or
// `std::minmax_element(x.begin(), x.end())`, `std::begin(x)`, `std::ranges::begin(x)`,
// `std::next(x.begin())`, `x.begin() + 1`, `std::back_inserter(x)`,
// `std::front_inserter(x)`, `std::inserter(x, i)` or a call of one of
// `iterator_algorithms`, `std::find(x.begin(), x.end(), v)`; else null.
[[nodiscard]] auto iterated_object(const expression_text& tree, const expression& node)
    -> const expression* {
    const auto& value = ungrouped(tree.tokens, node);
    // An offset, but not a distance `x.end() - x.begin()`.
    if (value.kind == expression_kind::binary && value.children.size() >= 2) {
        for (auto index = std::size_t{1}; index < value.children.size(); ++index) {
            const auto& operand = value.children[index];
            const auto& op = tree.tokens[operand.first - 1].text;
            if ((op != "+" && op != "-") || iterated_object(tree, operand)) return nullptr;
        }
        return iterated_object(tree, value.children.front());
    }
    const auto member_name = [&](const expression& member) {
        return member.kind == expression_kind::member && tree.tokens[member.op].text == "." &&
                member.children.size() == 2 && is_single_name(member.children.back())
            ? std::string_view{tree.tokens[member.children.back().first].text}
            : std::string_view{};
    };
    const auto inserting = [](std::string_view name) {
        return std::ranges::find(inserting_members, name) != inserting_members.end();
    };
    // The iterator of the pair an inserting member returns, `m.emplace(k, v).first`,
    // either of the pair of `m.equal_range(k)`, or one of those an algorithm returns.
    if (const auto part = member_name(value); part == "first" || part == "second") {
        const auto& pair = ungrouped(tree.tokens, value.children.front());
        if (pair.kind != expression_kind::call || tree.tokens[pair.op].text != "(") return nullptr;
        const auto algorithm = name_spelling(tree, pair.children.front());
        if (pair.children.size() > 1 && (algorithm == "std::minmax_element" || algorithm == "std::equal_range" ||
                                         (algorithm == "std::mismatch" && part == "first"))) {
            const auto* first = iterated_object(tree, pair.children[1]);
            return first != nullptr ? first : &pair.children[1];
        }
        const auto called = member_name(pair.children.front());
        return called == "equal_range" || (part == "first" && inserting(called))
            ? &pair.children.front().children.front() : nullptr;
    }
    if (value.kind != expression_kind::call || tree.tokens[value.op].text != "(") return nullptr;
    const auto& callee = value.children.front();
    const auto iterating = [](std::string_view name) {
        return name != "get" &&
            std::ranges::find(iterator_members, name) != iterator_members.end();
    };
    if (const auto member = member_name(callee); !member.empty()) {
        return iterating(member) || inserting(member) ? &callee.children.front() : nullptr;
    }
    const auto name = name_spelling(tree, callee);
    if (!name.starts_with(std_qualifier) || value.children.size() < 2) return nullptr;
    const auto function = without_prefix(without_prefix(name, std_qualifier), "ranges::");
    if (function == "next" || function == "prev") {
        return iterated_object(tree, value.children[1]);
    }
    if (std::ranges::find(iterator_algorithms, function) != iterator_algorithms.end()) {
        const auto* first = iterated_object(tree, value.children[1]);
        return first != nullptr ? first : &value.children[1];
    }
    return iterating(function) || function == "back_inserter" ||
            function == "front_inserter" || function == "inserter"
        ? &value.children[1] : nullptr;
}

// Whether a callee may write through `found` into the argument it binds: an
// `inout` or `forward` parameter, or a `std::span` of elements it may write,
// `std::span<std::string_view>`, which views the argument's elements.
[[nodiscard]] auto writes_through(const parameter& found) -> bool {
    if (found.passing == passing_style::inout || found.passing == passing_style::forward) {
        return true;
    }
    const auto& components = found.type.core().components;
    return found.type.core().kind == type_kind::name && pointer_depth(found.type) == 0 &&
        components.size() == 2 && components.front().identifier == "std" &&
        components.back().identifier == "span" && !components.back().arguments.empty() &&
        components.back().arguments.front().kind != type_kind::constant;
}

namespace {

// Whether the object that the pointer `pointer` of `tree`, looked up at
// `at`, points to is one `function` owns: for an address `x&`, what `x`
// refers into (`refers_into_function`); with `iterators`, for an iterator or
// pointer into `c` (`iterated_object`), `c.begin()` or `std::next(c.begin())`,
// or `c.get()`, where `c` holds its elements (`holds_elements`), what `c`
// refers into, but not for a string's `find` or `insert`, which return an
// index or the string; and for a local or statement parameter, possibly through members, calls and casts as
// `returned_name` follows them, what its initializer points to.
auto points_into_function(const expression_text& tree, const expression& pointer,
                          const ir_declaration& function, const scope_model& scopes,
                          scope_point at, bool reference, const parameter_referents& referents,
                          std::set<const scope_model::entry*>& followed,
                          bool iterators = false) -> bool {
    const auto& value = ungrouped(tree.tokens, pointer);
    if (value.kind == expression_kind::postfix && tree.tokens[value.op].text == "&") {
        return refers_into_function(returned_name(tree, &value), function, scopes, at, reference,
                                    referents, followed);
    }
    const auto& callee = value.children.empty() ? value : value.children.front();
    const auto member = value.kind == expression_kind::call && tree.tokens[value.op].text == "(" &&
            callee.kind == expression_kind::member && tree.tokens[callee.op].text == "." &&
            callee.children.size() == 2 && is_single_name(callee.children.back())
        ? std::string_view{tree.tokens[callee.children.back().first].text} : std::string_view{};
    const auto* object = !iterators ? nullptr
        : member == "get" ? &callee.children.front() : iterated_object(tree, value);
    while (object != nullptr && iterated_object(tree, *object) != nullptr) {
        object = iterated_object(tree, *object);
    }
    if (object != nullptr) {
        const auto type = referents.types == nullptr ? std::nullopt
            : referents.types->type_of(tree, *object,
                                       at.valid() ? at : scopes.inside(function.symbol));
        return type && holds_elements(type->type) &&
            !((member == "find" ||
               std::ranges::find(inserting_members, member) != inserting_members.end()) &&
              type->type.core().components.back().identifier.ends_with("string")) &&
            refers_into_function(returned_name(tree, object), function, scopes, at, reference,
                                 referents, followed);
    }
    const auto name = returned_name(tree, &value);
    const auto* found = name.empty() || !at.valid() ? nullptr : scopes.lookup(name, at);
    if (found == nullptr || !followed.insert(found).second) return false;
    const auto [initializer, point] = local_initializer(*found, scopes, referents);
    const auto* whole = initializer == nullptr ? nullptr : whole_expression(initializer->tree());
    return whole != nullptr && points_into_function(initializer->tree(), *whole, function,
                                                    scopes, point, reference, referents,
                                                    followed, iterators);
}

// Whether a reference bound to `value` of `tree`, looked up at `at`, refers
// into an object `function` owns: what its leading name does
// (`refers_into_function`); for a dereference `o*` of a `std::optional`,
// `std::expected` or `std::unique_ptr`, which holds what it points to, what
// `o` refers into; for another dereference `p*`, the pointee
// (`points_into_function`), which is owned only where `p` is the address
// `x&` of an owned `x` or an iterator `c.begin()` into an owned `c`, or a
// local or statement parameter initialized with one, or with another such
// pointer; and for a value that names nothing, as
// a literal, the temporary it binds.
auto binds_into_function(const expression_text& tree, const expression* value,
                         const ir_declaration& function, const scope_model& scopes,
                         scope_point at, bool reference, const parameter_referents& referents,
                         std::set<const scope_model::entry*>& followed) -> bool {
    const auto* leading = returned_value(tree, value);
    if (leading == nullptr) return false;
    if (leading->kind == expression_kind::postfix) {
        const auto& pointer = ungrouped(tree.tokens, leading->children.front());
        return owns_pointee(tree, pointer, function, scopes, at, referents)
            ? binds_into_function(tree, &pointer, function, scopes, at, reference, referents,
                                  followed)
            : points_into_function(tree, pointer, function, scopes, at, reference, referents,
                                   followed, true);
    }
    if (leading->kind != expression_kind::name ||
        tree.tokens[leading->first].kind != expression_token_kind::identifier) {
        return true;
    }
    return refers_into_function(tree.tokens[leading->first].text, function, scopes, at,
                                reference, referents, followed);
}

auto refers_into_function(std::string_view name, const ir_declaration& function,
                          const scope_model& scopes, scope_point at, bool reference,
                          const parameter_referents& referents,
                          std::set<const scope_model::entry*> followed) -> bool {
    if (name.empty()) return false;
    const auto* parameter = scopes.parameter_of(function.symbol, name);
    const auto* found = !at.valid() ? parameter : scopes.lookup(name, at);
    if (found == nullptr) return false;
    if (found == parameter) {
        if (is_this_parameter(*found->declared_parameter) ||
            is_reference_type(found->type, scopes, scopes.inside(function.symbol))) {
            return false;
        }
        const auto passing = found->declared_parameter->passing;
        const auto& type = found->declared_parameter->type;
        return (reference && passing == passing_style::in && !type.core().is_wildcard() &&
                !in_parameter_by_reference(function, type) &&
                !in_passes_by_reference(type, scopes, scopes.inside(function.symbol))) ||
            passing == passing_style::copy ||
            passing == passing_style::move;
    }
    if (const auto referent = referents.parameters.find(found->declared_parameter);
        referent != referents.parameters.end()) {
        const auto& [text, point, object] = referent->second;
        const auto& declared = *referent->first;
        // Each referent is followed once, so `(a := a)` ends.
        return text == nullptr || object ||
            (reference && declared.passing == passing_style::in &&
             !declared.type.core().is_wildcard() &&
             !in_passes_by_reference(declared.type, scopes, point) &&
             !is_reference_type(declared.type, scopes, point)) ||
            (followed.insert(found).second &&
             binds_into_function(text->tree(), whole_expression(text->tree()), function, scopes,
                                 point, reference, referents, followed));
    }
    if (found->kind != scope_model::entry_kind::object || found->declaring_statement == nullptr ||
        found->is_static_or_alias) {
        return false;
    }
    const auto [tree, bound] = bound_value(*found, scopes);
    return tree == nullptr ||
        (followed.insert(found).second &&
         binds_into_function(*tree, bound, function, scopes,
                             scopes.at(*found->declaring_statement), reference, referents,
                             followed));
}

// Whether a returned `value` of `tree`, looked up at `at`, refers into an
// object `function` owns: what its leading name does, or for a dereference
// `p*`, the pointee (`binds_into_function`).
auto returned_refers_into(const expression_text& tree, const expression* value,
                          const ir_declaration& function, const scope_model& scopes,
                          scope_point at, bool reference, const parameter_referents& referents)
    -> bool {
    const auto* leading = returned_value(tree, value);
    if (leading == nullptr || leading->kind != expression_kind::postfix) {
        return refers_into_function(returned_name(tree, value), function, scopes, at, reference,
                                    referents);
    }
    auto followed = std::set<const scope_model::entry*>{};
    return binds_into_function(tree, value, function, scopes, at, reference, referents, followed);
}

// Whether `value` is a call `f(args)` of a local `f` initialized with a
// function expression that captures nothing, which holds no object for the
// call's result to refer into, as a function does not.
auto calls_local_function(const expression_text& tree, const expression* value,
                          const ir_program& program, const scope_model& scopes,
                          scope_point at) -> bool {
    if (value == nullptr || !at.valid() || value->kind != expression_kind::call ||
        tree.tokens[value->op].text != "(" ||
        value->children.front().kind != expression_kind::name) {
        return false;
    }
    const auto* found = scopes.lookup(name_spelling(tree, value->children.front()), at);
    if (found == nullptr || found->kind != scope_model::entry_kind::object ||
        found->declared_parameter != nullptr || found->declaring_statement == nullptr ||
        found->is_static_or_alias) {
        return false;
    }
    const auto* form = std::get_if<statement::declaration_form>(&found->declaring_statement->form);
    if (form == nullptr || !form->declaration || form->declaration->initializer.empty()) {
        return false;
    }
    const auto& initializer = form->declaration->initializer.tree();
    const auto* whole = whole_expression(initializer);
    const auto name = whole == nullptr || whole->kind != expression_kind::name
        ? std::string_view{} : initializer.tokens[whole->first].text;
    const auto* expression = is_function_expression_name(name)
        ? find_function_expression(program.function_expressions, name) : nullptr;
    return expression != nullptr && expression->captures.empty();
}

// Whether `value` is a call `f(args)` of a function not declared here or of a
// local function expression (`calls_local_function`) whose arguments, at
// least one, are each an object `function` owns or a function expression
// that captures, as `std::max(a, b)` of `in` parameters, or a cast `x as T`
// of one, which may return a reference to one.
auto returns_owned_call(const expression_text& tree, const expression* value,
                        const ir_declaration& function, const ir_program& program,
                        const scope_model& scopes,
                        scope_point at, const parameter_referents& referents) -> bool {
    if (value == nullptr) return false;
    const auto cast = value->kind == expression_kind::is_as &&
        tree.tokens[value->op].text == "as" && !value->children.empty();
    if (!cast && (value->kind != expression_kind::call || tree.tokens[value->op].text != "(" ||
                  value->children.size() < 2 ||
                  value->children.front().kind != expression_kind::name)) {
        return false;
    }
    const auto point = at.valid() ? at : scopes.inside(function.symbol);
    if (!cast &&
        scopes.lookup(name_spelling(tree, value->children.front()), point) != nullptr &&
        !calls_local_function(tree, value, program, scopes, at)) {
        return false;
    }
    const auto arguments = cast ? std::span{value->children}.first(1)
                                : std::span{value->children}.subspan(1);
    auto owned = false;
    return std::all_of(arguments.begin(), arguments.end(),
                       [&](const expression& argument) {
        // A function, such as a comparator, is no object to refer into; a
        // function expression that captures is a temporary closure holding
        // the captures, which may be addresses of owned objects.
        if (const auto name = returned_name(tree, &argument); !name.empty()) {
            const auto* found = scopes.lookup(name, point);
            if (is_function_expression_name(name)) {
                const auto* expression = find_function_expression(program.function_expressions,
                                                                  name);
                owned = owned || (expression != nullptr && !expression->captures.empty());
                return true;
            }
            if (found != nullptr && found->kind == scope_model::entry_kind::function) return true;
        }
        auto followed = std::set<const scope_model::entry*>{};
        owned = true;
        return binds_into_function(tree, &argument, function, scopes, at, true, referents,
                                   followed);
    }) && owned;
}

}  // namespace

// Whether the returned `value` of `tree` refers into an object `function`
// owns, as `refers_into_function` for its leading name, except that a call of
// a local function expression refers only into its arguments; for an `inspect`,
// whether any alternative's value does, where a name the alternative binds
// refers into what the subject does.
auto returns_into_function(const expression_text& tree, const expression* value,
                           const ir_declaration& function, const ir_program& program,
                           const scope_model& scopes,
                           scope_point at, bool reference,
                           const parameter_referents& referents) -> bool {
    while (value != nullptr && value->kind == expression_kind::group &&
           value->children.size() == 1) {
        value = &value->children.front();
    }
    if (value == nullptr || value->kind != expression_kind::inspect) {
        return returns_owned_call(tree, value, function, program, scopes, at, referents) ||
            (!calls_local_function(tree, value, program, scopes, at) &&
             returned_refers_into(tree, value, function, scopes, at, reference, referents));
    }
    const auto& subject = value->children.front();
    return std::any_of(value->children.begin() + 2, value->children.end(),
                       [&](const expression& alternative) {
        if (alternative.kind != expression_kind::alternative) return false;
        const auto parts = inspect_alternative_of(tree.tokens, alternative);
        const auto name = returned_name(tree, parts.value);
        const auto binds = [&](const expression* bound) {
            return bound != nullptr && !name.empty() && tree.tokens[bound->first].text == name;
        };
        const auto bound = binds(parts.binding) ||
            (parts.destructuring != nullptr &&
             std::any_of(parts.destructuring->children.begin(),
                         parts.destructuring->children.end(),
                         [&](const expression& item) { return binds(&item); }));
        return returns_into_function(tree, bound ? &subject : parts.value, function, program,
                                     scopes, at, reference, referents);
    });
}

auto returns_into_function(const parsed_expression& text, const ir_declaration& function,
                           const ir_program& program, const scope_model& scopes,
                           scope_point at, bool reference,
                           const parameter_referents& referents) -> bool {
    return returns_into_function(text.tree(), whole_expression(text.tree()), function, program,
                                 scopes, at, reference, referents);
}

// Whether a returned `text` is a list, `()`, `(a, b)` or `(xs...)`, which
// initializes a temporary.
auto is_returned_list(const parsed_expression& text) -> bool {
    const auto& tree = text.tree();
    const auto* value = whole_expression(tree);
    return value != nullptr && is_list_group(tree.tokens, *value);
}

namespace {

// The declaration of the reference local that a returned `text`, looked up
// at `at`, leads with, when its initializer is a call `f(args)` of what is
// not an object, as `r` in `r: cpp1_ref<const int> = make(); return r;`, so
// that it refers into the call's result; else null.
auto returned_call_binding(const parsed_expression& text, const scope_model& scopes,
                           scope_point at) -> const statement* {
    const auto name = returned_name(text);
    const auto* found = name.empty() ? nullptr : scopes.lookup(name, at);
    if (found == nullptr || found->kind != scope_model::entry_kind::object ||
        found->declared_parameter != nullptr || found->declaring_statement == nullptr ||
        found->is_static_or_alias) {
        return nullptr;
    }
    const auto& declaring = *found->declaring_statement;
    const auto* form = std::get_if<statement::declaration_form>(&declaring.form);
    if (form == nullptr || !form->declaration || form->declaration->initializer.empty() ||
        !is_reference_type(form->declaration->type, scopes, scopes.at(declaring))) {
        return nullptr;
    }
    const auto& tree = form->declaration->initializer.tree();
    const auto* call = whole_expression(tree);
    while (call != nullptr && call->kind == expression_kind::group && call->children.size() == 1) {
        call = &call->children.front();
    }
    if (call == nullptr || call->kind != expression_kind::call ||
        call->children.front().kind != expression_kind::name) {
        return nullptr;
    }
    const auto* callee = scopes.lookup(tree.tokens[call->children.front().first].text,
                                       scopes.at(declaring));
    return callee != nullptr && callee->kind == scope_model::entry_kind::object ? nullptr
                                                                                : &declaring;
}

}  // namespace

// The forwarding returns of `function` that refer into it: an error when the
// return type is a reference, `-> forward T` or `-> forward_ref _`, and
// otherwise, for `-> forward _`, a text whose type must not be a reference
// (a by-value `in` parameter then returns a value).
auto check_forward_returns(const statement_list& statements, const ir_declaration& function,
                           const ir_program& program, const scope_model& scopes, const parameter_referents& referents,
                           bool reference, initialization_plan& plan,
                           std::vector<diagnostic>& diagnostics) -> void {
    for (const auto& statement_ptr : statements) {
        const auto& statement = *statement_ptr;
        const auto* text = statement.kind == statement_kind::return_statement
            ? &statement.as<statement::expression_form>().text : nullptr;
        if (const auto* bound = text == nullptr ? nullptr
                : returned_call_binding(*text, scopes, scopes.at(statement))) {
            plan.reference_results.insert(statement_key(*bound, text_key::part::initializer));
        }
        if (text != nullptr && reference && is_returned_list(*text)) {
            diagnostics.push_back({forward_return_reference_code, diagnostic_severity::error,
                statement.span, std::string{forward_temporary_message}});
        }
        else if (text != nullptr &&
                 returns_into_function(*text, function, program, scopes, scopes.at(statement),
                                       reference, referents)) {
            if (reference) {
                diagnostics.push_back({forward_return_reference_code, diagnostic_severity::error,
                    statement.span, std::string{forward_return_message}});
            }
            else {
                plan.value_returns.insert(statement_key(statement));
            }
        }
        for_each_nested_list(statement, [&](const statement_list& nested) {
            check_forward_returns(nested, function, program, scopes, referents, reference, plan,
                                  diagnostics);
        });
    }
}

// The returns of a list in `statements` of a function that deduces its return type.
auto check_deduced_list_returns(const statement_list& statements,
                                std::vector<diagnostic>& diagnostics) -> void {
    for (const auto& statement_ptr : statements) {
        const auto& statement = *statement_ptr;
        if (statement.kind == statement_kind::return_statement &&
            is_returned_list(statement.as<statement::expression_form>().text)) {
            diagnostics.push_back({deduced_return_list_code, diagnostic_severity::error,
                statement.span, std::string{deduced_list_message}});
        }
        for_each_nested_list(statement, [&](const statement_list& nested) {
            check_deduced_list_returns(nested, diagnostics);
        });
    }
}

namespace {

constexpr auto owned_address_message = std::string_view{
    "a return cannot return the address of a local variable or an 'in', 'copy', or 'move' "
    "parameter - return the value instead, or take the object as an 'in_ref' or 'inout' parameter so the caller owns it"};
constexpr auto owned_view_message = std::string_view{
    "a return cannot return a view of a local variable, a temporary, or an 'in', 'copy', or "
    "'move' parameter - return an owning value, as a std::string, or take the object as an 'in_ref' or 'inout' parameter so the caller owns it"};

// The operand that `value` of `tree`, at `point`, makes a view of: `x` of a
// construction `V(x)`, `V{x}` or `:V = x`, or of a cast `x as V`, of a view
// type `V` (`is_view_type`); else null.
auto viewed_operand(const expression_text& tree, const expression& value,
                    const scope_model& scopes, scope_point point) -> const expression* {
    const auto cast = value.kind == expression_kind::is_as && tree.tokens[value.op].text == "as";
    if (value.children.size() != 2 ||
        (!cast && value.kind != expression_kind::typed_value &&
         (value.kind != expression_kind::call ||
          value.children.front().kind != expression_kind::name))) {
        return nullptr;
    }
    const auto& type = cast ? value.children.back() : value.children.front();
    return type.first < type.last &&
            is_view_type(parse_type(tree.tokens, type.first, type.last), scopes, point)
        ? &(cast ? value.children.front() : value.children.back()) : nullptr;
}

// Whether `value` of `tree` is a part of an object that a reference may
// bind to: an element `v[i]`, `v.front()`, `v.back()` or `v.at(i)`, a value
// `o.value()` or `o*`, a member `r.m`, or the string `p.native()` of a path.
auto is_object_part(const expression_text& tree, const expression& value) -> bool {
    const auto& op = tree.tokens[value.op].text;
    if (value.kind == expression_kind::subscript ||
        (value.kind == expression_kind::member && op == "." && value.children.size() == 2) ||
        (value.kind == expression_kind::postfix && op == "*" && value.children.size() == 1)) {
        return true;
    }
    if (value.kind != expression_kind::call || op != "(") return false;
    const auto& callee = value.children.front();
    static constexpr auto accessors =
        std::array<std::string_view, 5>{"front", "back", "at", "value", "native"};
    return callee.kind == expression_kind::member && tree.tokens[callee.op].text == "." &&
        callee.children.size() == 2 && is_single_name(callee.children.back()) &&
        std::ranges::find(accessors, tree.tokens[callee.children.back().first].text) !=
            accessors.end();
}

// Whether `type`, looked up at `point`, is a class (`in_passes_by_reference`)
// other than a standard view or a view declared here
// (`known_types::view_class`), which a temporary of it owns.
auto owning_class(const type_id& type, const known_types& types, scope_point point) -> bool {
    const auto& scopes = types.scopes();
    return pointer_depth(type) == 0 && !known_types::is_standard_view(type) &&
        !is_reference_type(type, scopes, point) && in_passes_by_reference(type, scopes, point) &&
        !types.view_class({type, point});
}

// Whether the part of an object `part` of `tree` (`is_object_part`), looked
// up at `point`, is taken, possibly through other parts and the pointee of a
// `std::optional`, `std::expected` or `std::unique_ptr`, from the temporary
// result of a call that returns a class (`owning_class`) by value, as
// `val().name`, `vec()[0]` or `opt()*`.
auto part_of_temporary(const expression_text& tree, const expression& part,
                       const ir_declaration& function, const scope_model& scopes,
                       scope_point point, const parameter_referents& referents) -> bool {
    if (referents.types == nullptr) return false;
    const auto* object = &part;
    while (is_object_part(tree, *object)) {
        const auto& base = ungrouped(tree.tokens, object->kind == expression_kind::call
            ? object->children.front().children.front() : object->children.front());
        if (object->kind == expression_kind::postfix &&
            !owns_pointee(tree, base, function, scopes, point, referents)) {
            return false;
        }
        object = &base;
    }
    if (object->kind != expression_kind::call || tree.tokens[object->op].text != "(") {
        return false;
    }
    const auto type = referents.types->type_of(tree, *object, point);
    if (!type || !owning_class(type->type, *referents.types, type->point)) return false;
    return std::ranges::none_of(referents.types->callees(tree, *object, point).functions,
                                [](const ir_declaration* callee) {
        return return_form_of(*callee) == return_form::declared_forwarding;
    });
}

// Whether the view that `view` of `tree`, looked up at `at`, converts to
// views an object `function` owns: a value that holds its elements
// (`holds_elements`) and refers into the function (`refers_into_function`),
// also a part of an object (`is_object_part`) that binds into it
// (`binds_into_function`) or is taken from a temporary (`part_of_temporary`),
// `v[0]` of a local `std::vector<std::string>`, a
// view made of one (`viewed_operand`), or a local or statement parameter
// initialized with one.
auto views_into_function(const expression_text& tree, const expression& view,
                         const ir_declaration& function, const scope_model& scopes,
                         scope_point at, const parameter_referents& referents,
                         std::set<const scope_model::entry*>& followed) -> bool {
    const auto& value = ungrouped(tree.tokens, view);
    const auto point = at.valid() ? at : scopes.inside(function.symbol);
    if (const auto* operand = viewed_operand(tree, value, scopes, point)) {
        return views_into_function(tree, *operand, function, scopes, at, referents, followed);
    }
    // Whether the value holds its elements, by the type known here or else
    // the compiler's.
    const auto holds = [&](const expression& part) {
        const auto type = referents.types == nullptr ? std::nullopt
            : referents.types->type_of(tree, part, point);
        return type ? holds_elements(type->type)
                    : referents.holds != nullptr && (*referents.holds)(tree, part);
    };
    if (is_object_part(tree, value)) {
        return holds(value) &&
            (part_of_temporary(tree, value, function, scopes, point, referents) ||
             binds_into_function(tree, &value, function, scopes, at, true, referents, followed));
    }
    if (!is_single_name(value) || tree.tokens[value.first].kind != expression_token_kind::identifier) {
        return false;
    }
    const auto name = tree.tokens[value.first].text;
    if (holds(value)) return refers_into_function(name, function, scopes, at, true, referents, followed);
    const auto* found = !at.valid() ? nullptr : scopes.lookup(name, at);
    if (found == nullptr || !followed.insert(found).second) return false;
    const auto [initializer, initializer_at] = local_initializer(*found, scopes, referents);
    const auto* whole = initializer == nullptr ? nullptr : whole_expression(initializer->tree());
    return whole != nullptr && views_into_function(initializer->tree(), *whole, function, scopes,
                                                   initializer_at, referents, followed);
}

}  // namespace

// What a returned `text`, looked up at `at`, returns that dangles once
// `function` returns, as the message that reports it: the address `x&` of an
// object the function owns, or a local holding one, or, for a result of a
// view type, a view of such an object (`views_into_function`); else empty.
auto owned_return_message(const parsed_expression& text, const ir_declaration& function,
                          const scope_model& scopes, scope_point at,
                          const parameter_referents& referents) -> std::string_view {
    const auto* value = whole_expression(text.tree());
    if (value == nullptr) return {};
    auto followed = std::set<const scope_model::entry*>{};
    if (function.deduction == return_deduction::none &&
        is_view_type(function.type, scopes, scopes.inside(function.symbol)) &&
        views_into_function(text.tree(), *value, function, scopes, at, referents, followed)) {
        return owned_view_message;
    }
    followed.clear();
    if (value->kind == expression_kind::postfix && text.tree().tokens[value->op].text == "&") {
        return returned_refers_into(text.tree(), value, function, scopes, at, true, referents)
            ? owned_address_message : std::string_view{};
    }
    // A local or statement parameter holding such an address, `p := x&; return p;`.
    return is_single_name(*value) &&
            points_into_function(text.tree(), *value, function, scopes, at, true, referents,
                                 followed)
        ? owned_address_message : std::string_view{};
}

// The returns in `statements` of `function`: one of the address of an object
// it owns, and a `return;` where a local or parameter hides one of its named
// return values, which the return names to return them.
auto check_returns(const statement_list& statements, const ir_declaration& function,
                   const scope_model& scopes, const parameter_referents& referents,
                   std::vector<diagnostic>& diagnostics) -> void {
    for (const auto& statement_ptr : statements) {
        const auto& statement = *statement_ptr;
        if (statement.kind == statement_kind::return_statement) {
            const auto point = scopes.at(statement);
            if (const auto message = owned_return_message(
                    statement.as<statement::expression_form>().text, function, scopes, point,
                    referents);
                !message.empty()) {
                diagnostics.push_back({owned_address_return_code, diagnostic_severity::error,
                    statement.span, std::string{message}});
            }
            for (const auto& named : function.named_returns) {
                const auto* found = scopes.lookup(named.value.name, point);
                const auto* declared = found != nullptr && found->declaring_statement != nullptr
                    ? std::get_if<statement::declaration_form>(&found->declaring_statement->form)
                    : nullptr;
                if (declared == nullptr || !declared->declaration ||
                    !declared->declaration->is_named_return) {
                    diagnostics.push_back({"hidden-named-return", diagnostic_severity::error,
                        statement.span, "'return;' returns named return value " +
                            named.value.name + ", which a local or parameter of the same "
                            "name hides here - rename that local or parameter"});
                }
            }
        }
        for_each_nested_list(statement, [&](const statement_list& nested) {
            check_returns(nested, function, scopes, referents, diagnostics);
        });
    }
}

// Whether `value` of `tree`, looked up at `at`, returned from `function` or
// stored where it outlives it, is a function expression, or a local
// initialized with one, also as the argument of a `std::function`,
// `std::move_only_function` or `std::copyable_function` it constructs,
// `std::function(:() = s&$*)`, or of a typed value of one,
// `:std::function<() -> int> = :() = s&$*`, with a capture that holds the address of, or
// an iterator into, an object the function owns (`points_into_function`),
// `s&$` or `it$` for `it := v.begin();`, or is a view of one
// (`views_into_function`), `w$` for `w: std::string_view = s;`.
auto captures_into_function(const expression_text& tree, const expression& value,
                            const ir_declaration& function,
                            const std::vector<function_expression>& expressions,
                            const scope_model& scopes, scope_point at,
                            const parameter_referents& referents) -> bool {
    // `node` of `text`, at `point`, or the function a wrapper it constructs
    // or a typed value of one, `:std::function<() -> int> = f`, is given.
    const auto unwrapped = [&](const expression_text& text, const expression& node,
                               scope_point point) -> const expression& {
        const auto* value = &ungrouped(text.tokens, node);
        while (((value->kind == expression_kind::call && text.tokens[value->op].text == "(") ||
                value->kind == expression_kind::typed_value) &&
               value->children.size() == 2) {
            const auto& callee = value->children.front();
            const auto type = unaliased(parse_type(text.tokens, callee.first, callee.last),
                                        scopes, point);
            const auto& names = type.components;
            if (type.kind != type_kind::name || names.size() != 2 ||
                names[0].identifier != "std" || scopes.lookup("std", point) != nullptr ||
                (names[1].identifier != "function" && names[1].identifier != "move_only_function" &&
                 names[1].identifier != "copyable_function")) {
                break;
            }
            value = &ungrouped(text.tokens, value->children[1]);
        }
        return *value;
    };
    const auto& whole = unwrapped(tree, value, at.valid() ? at : scopes.inside(function.symbol));
    if (!is_single_name(whole)) return false;
    const auto* expression = find_function_expression(expressions, tree.tokens[whole.first].text);
    if (expression == nullptr && at.valid()) {
        const auto* found = scopes.lookup(tree.tokens[whole.first].text, at);
        const auto [initializer, point] = found != nullptr
            ? local_initializer(*found, scopes, referents)
            : std::pair<const parsed_expression*, scope_point>{};
        const auto* initial = initializer != nullptr ? whole_expression(initializer->tree())
                                                     : nullptr;
        if (initial == nullptr) return false;
        const auto& named = unwrapped(initializer->tree(), *initial, point);
        expression = is_single_name(named)
            ? find_function_expression(expressions, initializer->tree().tokens[named.first].text)
            : nullptr;
        at = point;
    }
    if (expression == nullptr) return false;
    return std::ranges::any_of(expression->captures, [&](const function_expression::capture& c) {
        const auto& captured_tree = c.expression.tree();
        const auto* captured = whole_expression(captured_tree);
        if (captured == nullptr) return false;
        auto followed = std::set<const scope_model::entry*>{};
        if (points_into_function(captured_tree, *captured, function, scopes, at, true, referents,
                                 followed, true)) {
            return true;
        }
        const auto point = at.valid() ? at : scopes.inside(function.symbol);
        const auto type = referents.types == nullptr ? std::nullopt
            : referents.types->type_of(captured_tree, *captured, point);
        followed.clear();
        return type && is_view_type(type->type, scopes, type->point) &&
            views_into_function(captured_tree, *captured, function, scopes, at, referents,
                                followed);
    });
}

namespace {

// Whether the target of an assignment, `target` of `tree` at `point`,
// outlives the function: `this.x`, an `out` or `inout` parameter, a named
// return value, or an object that is not a local, at namespace scope or a
// `static` local.
auto outlives_function(const expression_text& tree, const expression& target,
                       const scope_model& scopes, scope_point point) -> bool {
    const auto& value = ungrouped(tree.tokens, target);
    if (value.kind == expression_kind::member && value.children.size() == 2 &&
        tree.tokens[value.op].text == "." && is_single_name(value.children.front()) &&
        tree.tokens[value.children.front().first].text == "this") {
        return true;
    }
    if (!is_single_name(value)) return false;
    const auto* found = scopes.lookup(tree.tokens[value.first].text, point);
    if (found == nullptr || found->cpp1 != nullptr) return false;
    if (const auto* parameter = found->declared_parameter) {
        return parameter->passing == passing_style::out ||
            parameter->passing == passing_style::inout;
    }
    if (found->kind != scope_model::entry_kind::object || found->declared_capture != nullptr) {
        return false;
    }
    const auto* declared = found->declaring_statement != nullptr
        ? std::get_if<statement::declaration_form>(&found->declaring_statement->form)
        : nullptr;
    return found->declaring_statement == nullptr || found->is_static_or_alias ||
        (declared != nullptr && declared->declaration && declared->declaration->is_named_return);
}

}  // namespace

// The returns in `statements` of `function`, and its assignments to objects
// that outlive it (`outlives_function`), of a function expression that
// captures an object it owns (`captures_into_function`).
auto check_escaping_captures(const statement_list& statements, const ir_declaration& function,
                             const ir_program& program, const scope_model& scopes,
                             const parameter_referents& referents,
                             std::vector<diagnostic>& diagnostics) -> void {
    ir_detail::visit_statements(statements, [&](const statement& value) {
        const auto* form = std::get_if<statement::expression_form>(&value.form);
        if (form == nullptr || form->text.empty()) return;
        const auto& tree = form->text.tree();
        const auto* whole = whole_expression(tree);
        if (whole == nullptr) return;
        const auto point = scopes.at(value);
        const auto* stored = whole;
        if (value.kind != statement_kind::return_statement) {
            if (whole->kind != expression_kind::assignment || whole->children.size() != 2 ||
                tree.tokens[whole->op].text != "=" ||
                !outlives_function(tree, whole->children.front(), scopes, point)) {
                return;
            }
            stored = &whole->children.back();
        }
        if (captures_into_function(tree, *stored, function, program.function_expressions, scopes,
                                   point, referents)) {
            diagnostics.push_back({dangling_capture_code, diagnostic_severity::error, value.span,
                                   std::string{dangling_capture_message}});
        }
    });
}

namespace {

// Whether `node` of `tree` is one string literal with an interpolation, which
// makes a temporary std::string.
auto is_interpolated_literal(const expression_text& tree, const expression* node) -> bool {
    if (node == nullptr || node->kind != expression_kind::literal) return false;
    auto interpolates = false;
    for (auto index = node->first; index < node->last; ++index) {
        const auto& token = tree.tokens[index];
        if (token.kind != expression_token_kind::string) return false;
        interpolates = interpolates || !interpolated_expressions(token.text).empty();
    }
    return interpolates;
}

}  // namespace

// Whether the type `type`, written at `point`, names a view, as
// `std::string_view` or `std::span<T>`, also through a type alias declared here.
auto is_view_type(const type_id& type, const scope_model& scopes, scope_point point) -> bool {
    auto current = type;
    auto followed = chain<const scope_model::entry*>{};
    while (true) {
        const auto* core = &current;
        while (core->kind == type_kind::constant && !core->children.empty()) {
            core = &core->children.front();
        }
        if (core->kind != type_kind::name || core->components.empty()) return false;
        const auto& name = core->components.back().identifier;
        if (name.ends_with("string_view") || name == "span") return true;
        auto spelling = std::string{core->is_global ? "::" : ""};
        for (const auto& component : core->components) {
            if (&component != &core->components.front()) spelling += "::";
            spelling += component.identifier;
        }
        const auto* found = scopes.lookup(spelling, point);
        if (found != nullptr) found = scopes.resolve(*found);
        if (found == nullptr || found->kind != scope_model::entry_kind::type ||
            found->alias.empty() || !followed.add(found)) {
            return false;
        }
        point = found->point();
        current = parse_type(found->alias);
    }
}

namespace {

// What a stored value holds of the temporary std::string an interpolation
// makes: the string itself, a view of it or a pointer into it (`lit as V`
// for a view type `V`, `lit.c_str()`, `lit.data()`), or a view constructed
// from it (`V(lit)` or `V{lit}`).
enum class interpolation_hold : std::uint8_t { none, string, view, constructed };

}  // namespace

// An interpolation makes a temporary std::string, which a `==` constant cannot
// hold, and a view, a `std::optional` of a view or a pointer initialized,
// assigned or returned from it, or from a view of or pointer into it,
// outlives. Other temporaries are the typed `dangling-view` check's.
auto check_temporary_lifetimes(const ir_program& program, const known_types& types,
                               std::vector<diagnostic>& diagnostics) -> void {
    const auto& scopes = types.scopes();
    // The returns that `owned-address-return` reports, by where they begin,
    // which are not reported again.
    auto owned_returns = std::set<std::pair<std::uint32_t, std::uint32_t>>{};
    for (const auto& reported : diagnostics) {
        if (reported.code == owned_address_return_code) {
            owned_returns.emplace(reported.span.begin.line, reported.span.begin.column);
        }
    }
    const auto owned = [&](source_span span) {
        return owned_returns.contains({span.begin.line, span.begin.column});
    };
    // Whether `type`, written at `point`, is a view (`is_view_type`), a
    // `std::optional` of one, or a `std::variant` with a view alternative
    // and none of an owning standard type (`known_types::is_owning_standard`),
    // which a temporary of that type would initialize.
    const auto view_type = [&](const type_id& type, scope_point point) {
        if (is_view_type(type, scopes, point)) return true;
        const auto whole = unaliased(type, scopes, point);
        const auto& core = whole.core();
        if (core.kind != type_kind::name || pointer_depth(whole) != 0 ||
            core.components.size() != 2 || core.components.front().identifier != "std") {
            return false;
        }
        const auto& last = core.components.back();
        const auto view = [&](const type_id& argument) {
            return is_view_type(argument, scopes, point);
        };
        if (last.identifier == "optional") {
            return last.arguments.size() == 1 && view(last.arguments.front());
        }
        return last.identifier == "variant" && std::ranges::any_of(last.arguments, view) &&
            std::ranges::none_of(last.arguments, [&](const type_id& argument) {
                return known_types::is_owning_standard(unaliased(argument, scopes, point));
            });
    };
    // Whether an object of `type`, written at `point`, copies what a view
    // or pointer refers to: a standard string, container or path, a
    // `std::optional` of one, or a `std::variant` with an alternative of one
    // and none of a view type (`view_type`) or a pointer, which would take
    // the view or pointer itself.
    const auto copies = [&](const auto& self, const type_id& type, scope_point point) -> bool {
        const auto whole = unaliased(type, scopes, point);
        const auto& core = whole.core();
        if (core.kind != type_kind::name || pointer_depth(whole) != 0 ||
            core.components.empty() || core.components.front().identifier != "std") {
            return false;
        }
        const auto& last = core.components.back();
        if (core.components.size() == 2 && last.identifier == "optional") {
            return last.arguments.size() == 1 && self(self, last.arguments.front(), point);
        }
        if (core.components.size() == 2 && last.identifier == "variant") {
            return std::ranges::any_of(last.arguments, [&](const type_id& argument) {
                return self(self, argument, point);
            }) && std::ranges::none_of(last.arguments, [&](const type_id& argument) {
                return view_type(argument, point) ||
                    pointer_depth(unaliased(argument, scopes, point)) != 0;
            });
        }
        return known_types::is_owning_standard(whole) && last.identifier != "function" &&
            last.identifier != "any" && !last.identifier.ends_with("_ptr");
    };
    // The interpolated literal that `node` is, through parentheses; else null.
    const auto temporary = [&](const expression_text& tree, const expression* node,
                               scope_point) -> const expression* {
        if (node == nullptr) return nullptr;
        node = &ungrouped(tree.tokens, *node);
        return is_interpolated_literal(tree, node) ? node : nullptr;
    };
    // The temporary that `value` at `point` holds, and how.
    const auto held = [&](const expression_text& tree, const expression* value,
                          scope_point point) -> std::pair<const expression*, interpolation_hold> {
        const auto into = [&](const expression* node) { return temporary(tree, node, point); };
        if (value != nullptr) value = &ungrouped(tree.tokens, *value);
        if (const auto* literal = into(value)) return {literal, interpolation_hold::string};
        if (value == nullptr || value->children.empty()) return {};
        const auto& operand = value->children.front();
        const auto& other = value->children.back();
        const auto written_view = [&](const expression& node) {
            return node.first < node.last &&
                view_type(parse_type(tree.tokens, node.first, node.last), point);
        };
        if (value->kind == expression_kind::is_as && value->children.size() == 2 &&
            tree.tokens[value->op].text == "as" && written_view(other)) {
            if (const auto* literal = into(&operand)) return {literal, interpolation_hold::view};
        }
        if (((value->kind == expression_kind::call && operand.kind == expression_kind::name) ||
             value->kind == expression_kind::typed_value) &&
            value->children.size() == 2 && written_view(operand)) {
            if (const auto* literal = into(&other)) {
                return {literal, interpolation_hold::constructed};
            }
        }
        if (value->kind == expression_kind::call && value->children.size() == 1 &&
            tree.tokens[value->op].text == "(" && operand.kind == expression_kind::member &&
            operand.children.size() == 2 && is_single_name(operand.children.back())) {
            const auto& member = tree.tokens[operand.children.back().first].text;
            if (member == "c_str" || member == "data") {
                if (const auto* literal = into(&operand.children.front())) {
                    return {literal, interpolation_hold::view};
                }
            }
        }
        return {};
    };
    // The `@struct` types declared here: aggregates, which a list `(a, b)`
    // initializes member by member.
    auto structs = std::unordered_map<symbol_id, const ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
        if (value.kind == declaration_kind::type && value.symbol != invalid_symbol &&
            has_metafunction(value, metafunction_name::struct_type)) {
            structs.emplace(value.symbol, &value);
        }
    });
    // The types of the elements of `type`, written at `point`, that a list
    // or a construction initializes in order, and where they are written: a
    // `std::pair`'s or `std::tuple`'s, or the data members of a `@struct`
    // type declared here that has no base, with the template arguments
    // `type` gives substituted.
    using element_types = std::pair<std::vector<type_id>, scope_point>;
    const auto elements_of = [&](const type_id& type, scope_point point) -> element_types {
        const auto whole = unaliased(type, scopes, point);
        const auto& core = whole.core();
        if (core.kind != type_kind::name || pointer_depth(whole) != 0) return {};
        if (core.components.size() == 2 && core.components.front().identifier == "std" &&
            (core.components.back().identifier == "pair" ||
             core.components.back().identifier == "tuple")) {
            return {core.components.back().arguments, point};
        }
        const auto* found = types.declared_type(known_type{whole, point});
        if (found == nullptr) return {};
        const auto structure = structs.find(found->symbol);
        if (structure == structs.end()) return {};
        auto result = element_types{{}, scopes.inside(found->symbol)};
        for (const auto& member : structure->second->members) {
            if (member.kind != declaration_kind::object || !member.alias.empty()) continue;
            if (member.name == "this") return {};
            result.first.push_back(types.specialized(known_type{member.type, result.second},
                                                     found->template_parameters,
                                                     core.components.back(), point).type);
        }
        return result;
    };
    // The values that `value` at `point` stores in the elements of an object
    // of the type `type`, written at `type_point`, with those elements'
    // types: a list `(a, b)` initializes the elements of `type`, and a
    // construction `T(a, b)` or `:T = (a, b)` those of `type`, or of `T` when
    // `type` is deduced.
    const auto element_values = [&](const expression_text& tree, const expression* value,
                                     scope_point point, const type_id& type,
                                     scope_point type_point) {
        auto result = std::pair{std::vector<const expression*>{}, element_types{}};
        if (value == nullptr) return result;
        const auto& node = ungrouped(tree.tokens, *value);
        const auto* list = static_cast<const expression*>(nullptr);
        auto constructed = std::optional<type_id>{};
        if (node.kind == expression_kind::group && is_list_group(tree.tokens, node)) {
            list = &node;
        }
        else if (node.kind == expression_kind::typed_value && node.children.size() == 2 &&
                 is_list_group(tree.tokens, ungrouped(tree.tokens, node.children.back()))) {
            const auto& written = node.children.front();
            constructed = parse_type(tree.tokens, written.first, written.last);
            list = &ungrouped(tree.tokens, node.children.back());
        }
        else if (node.kind == expression_kind::call && tree.tokens[node.op].text == "(" &&
                 node.children.size() > 1 && node.children.front().kind == expression_kind::name) {
            const auto& callee = node.children.front();
            constructed = parse_type(tree.tokens, callee.first, callee.last);
        }
        if (list == nullptr && !constructed) return result;
        if (constructed) {
            result.second = elements_of(*constructed, point);
            if (result.second.first.empty()) return result;
        }
        if (!constructed || (type.kind != type_kind::none && type.kind != type_kind::deduced)) {
            result.second = elements_of(type, type_point);
        }
        const auto& items = list != nullptr ? list->children : node.children;
        for (auto index = list != nullptr ? std::size_t{0} : std::size_t{1};
             index < items.size(); ++index) {
            result.first.push_back(&items[index]);
        }
        return result;
    };
    // Reports `value` at `point`, stored in a constant or in an object or
    // result of the type `type`, written at `type_point`, or in its elements.
    // A `rooted` object holds the values its initializer refers into, as a
    // statement parameter that binds a reference does.
    const auto report_stored = [&](const auto& self, const parsed_expression& text,
                                   const expression* value, source_span span, scope_point point,
                                   bool constant, const type_id& type, scope_point type_point,
                                   bool rooted) -> void {
        const auto [values, elements] =
            element_values(text.tree(), value, point, type, type_point);
        if (!elements.first.empty()) {
            for (auto index = std::size_t{0};
                 index < values.size() && index < elements.first.size(); ++index) {
                self(self, text, values[index], span, point, constant, elements.first[index],
                     elements.second, rooted);
            }
            return;
        }
        const auto [literal, hold] = held(text.tree(), value, point);
        if (hold == interpolation_hold::none || (rooted && hold == interpolation_hold::view)) {
            return;
        }
        if (!constant && !view_type(type, type_point) &&
            (hold == interpolation_hold::string || copies(copies, type, type_point))) {
            return;
        }
        if (text.position_of(literal->first)) {
            span = {token_span(text, literal->first, span).begin,
                    token_span(text, literal->last - 1, span).end};
        }
        diagnostics.push_back({interpolation_lifetime_code, diagnostic_severity::error, span,
            constant ? "a '==' constant cannot hold a string interpolation '(...)$', which "
                       "makes a std::string at run time - declare it with '='"
                     : "a string interpolation '(...)$' makes a temporary std::string, which "
                       "this view or pointer would outlive - use std::string"});
    };
    const auto report_value = [&](const parsed_expression& text, const expression* value,
                                  source_span span, scope_point point, bool constant,
                                  const type_id& type, scope_point type_point,
                                  bool rooted = false) {
        report_stored(report_stored, text, value, span, point, constant, type, type_point,
                      rooted);
    };
    const auto report =[&](const parsed_expression& text, source_span span, scope_point point,
                            bool constant, const type_id& type, scope_point type_point) {
        report_value(text, whole_expression(text.tree()), span, point, constant, type,
                     type_point);
    };
    // The object that an assignment `x = value`, `this.x = value` or
    // `o.x = value` at `point` assigns, as a deferred local's, an `out`
    // parameter's or a member's initialization does, or null.
    const auto assigned_object = [&](const expression_text& tree, const expression& target,
                                     scope_point point) {
        const auto* entry = static_cast<const scope_model::entry*>(nullptr);
        if (is_single_name(target)) {
            entry = scopes.lookup(tree.tokens[target.first].text, point);
        }
        else if (target.kind == expression_kind::member && target.children.size() == 2 &&
                 is_single_name(target.children.front()) &&
                 is_single_name(target.children.back())) {
            const auto& object = tree.tokens[target.children.front().first].text;
            const auto& member = tree.tokens[target.children.back().first].text;
            if (object == "this") {
                if (const auto* type = scopes.enclosing_type(point)) {
                    entry = scopes.member(*type, member);
                }
            }
            // A member of an object of a type declared here.
            else if (const auto* found = scopes.lookup(object, point);
                     found != nullptr && (found->kind == scope_model::entry_kind::object ||
                                          found->kind == scope_model::entry_kind::parameter) &&
                     pointer_depth(found->type) == 0 &&
                     found->type.core().kind == type_kind::name) {
                const auto* type = scopes.lookup(found->type.core().text, found->point());
                if (type != nullptr) type = scopes.aliased(*type);
                if (type != nullptr && type->kind == scope_model::entry_kind::type) {
                    entry = scopes.member(*type, member);
                }
            }
        }
        return entry != nullptr &&
            (entry->kind == scope_model::entry_kind::object ||
             entry->kind == scope_model::entry_kind::parameter) ? entry : nullptr;
    };
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.is_generated) return;
        const auto inside = scopes.inside(declaration.symbol);
        if (declaration.kind == declaration_kind::object) {
            if (!declaration.alias.empty()) {
                report(declaration.alias, declaration.span, inside, true, declaration.type, inside);
            }
            else {
                report(declaration.body, declaration.span, inside, false, declaration.type,
                       inside);
            }
            return;
        }
        if (declaration.kind != declaration_kind::function) return;
        const auto form = return_form_of(declaration);
        auto result = declaration.type;
        if (form != return_form::declared && form != return_form::declared_forwarding) {
            result = type_id{};
            result.kind = type_kind::deduced;
        }
        if (!declaration.function_statements) {
            if (form != return_form::implicit_void &&
                !owned(token_span(declaration.body, 0, declaration.span))) {
                report(expression_body_text(declaration.body), declaration.span, inside, false,
                       result, inside);
            }
            return;
        }
        ir_detail::visit_statements(declaration.function_statements->statements,
                                    [&](const statement& value) {
            const auto point = scopes.at(value);
            if (const auto* form = std::get_if<statement::declaration_form>(&value.form);
                form != nullptr && form->declaration) {
                const auto& local = *form->declaration;
                report(local.initializer, value.span, point,
                       local.is_alias && local.kind == declaration_kind::object, local.type,
                       point);
            }
            if (const auto* block = std::get_if<statement::block_form>(&value.form)) {
                for (const auto& parameter : block->parameters) {
                    report_value(parameter.initializer, whole_expression(parameter.initializer.tree()),
                                 value.span, point, false, parameter.value.type, point,
                                 parameter.value.passing != passing_style::copy &&
                                     !constructs_object(parameter));
                }
            }
            const auto* returned = std::get_if<statement::expression_form>(&value.form);
            if (returned == nullptr) return;
            if (value.kind == statement_kind::return_statement) {
                if (form != return_form::implicit_void && !owned(value.span)) {
                    report(returned->text, value.span, point, false, result, inside);
                }
                return;
            }
            const auto& tree = returned->text.tree();
            const auto* whole = whole_expression(tree);
            if (whole == nullptr || whole->kind != expression_kind::assignment ||
                whole->children.size() != 2 || tree.tokens[whole->op].text != "=") {
                return;
            }
            if (const auto* target = assigned_object(tree, whole->children.front(), point)) {
                report_value(returned->text, &whole->children.back(), value.span, point, false,
                             target->type, target->point());
            }
        });
    });
    // A value inserted into a standard container of views or pointers is
    // stored there: `v.push_back(x)`, `v.emplace_back(x)`, `v.insert(at, x)`
    // or `s.insert(x)` stores an element, `m[k]` a key, and
    // `m.emplace(k, x)`, `m.try_emplace(k, x)` or `m.insert_or_assign(k, x)`
    // a key and a mapped value.
    const auto inserted = [&](const parsed_expression& text, const expression& node,
                              source_span span, scope_point point) {
        const auto& tree = text.tree();
        const auto* object = static_cast<const expression*>(nullptr);
        auto member = std::string_view{};
        auto arguments = std::vector<const expression*>{};
        if (node.kind == expression_kind::subscript && node.children.size() == 2) {
            object = &node.children.front();
            member = "[]";
            arguments.push_back(&node.children.back());
        }
        else if (node.kind == expression_kind::call && tree.tokens[node.op].text == "(" &&
                 node.children.front().kind == expression_kind::member &&
                 node.children.front().children.size() == 2 &&
                 is_single_name(node.children.front().children.back())) {
            object = &node.children.front().children.front();
            member = tree.tokens[node.children.front().children.back().first].text;
            for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
                arguments.push_back(&node.children[index]);
            }
        }
        if (object == nullptr || arguments.empty()) return;
        const auto known = types.type_of(tree, ungrouped(tree.tokens, *object), point);
        if (!known || pointer_depth(known->type) != 0) return;
        const auto container = unaliased(known->type, scopes, known->point);
        const auto& core = container.core();
        if (core.kind != type_kind::name || core.components.size() != 2 ||
            core.components.front().identifier != "std" ||
            !known_types::is_owning_standard(container)) {
            return;
        }
        const auto& name = core.components.back().identifier;
        const auto& elements = core.components.back().arguments;
        const auto keyed = name.ends_with("map");
        const auto store = [&](const expression* value, std::size_t element) {
            if (element < elements.size()) {
                report_value(text, value, span, point, false, elements[element], known->point);
            }
        };
        if (keyed && member == "[]") store(arguments.front(), 0);
        else if (keyed && arguments.size() == 2 &&
                 (member == "emplace" || member == "try_emplace" ||
                  member == "insert_or_assign")) {
            store(arguments.front(), 0);
            store(arguments.back(), 1);
        }
        else if (!keyed && arguments.size() <= 2 &&
                 (member == "insert" || (arguments.size() == 1 &&
                  (member == "push_back" || member == "push_front" || member == "push" ||
                   member == "emplace_back" || member == "emplace_front" ||
                   member == "emplace")))) {
            store(arguments.back(), 0);
        }
        // `v.emplace_back(a, b)` constructs an element from `a` and `b`.
        else if (!keyed && arguments.size() > 1 && !elements.empty() &&
                 (member == "emplace_back" || member == "emplace_front")) {
            const auto [types, at] = elements_of(elements.front(), known->point);
            for (auto index = std::size_t{0};
                 index < arguments.size() && index < types.size(); ++index) {
                report_value(text, arguments[index], span, point, false, types[index], at);
            }
        }
    };
    // An inspect's alternative values initialize its result type, and a
    // `static_assert` message is a constant.
    visit_texts(program, scopes, [&](const parsed_expression& text, source_span span,
                                     scope_point point) {
        const auto& tree = text.tree();
        const auto walk = [&](const auto& self, const expression& node) -> void {
            if (node.kind == expression_kind::call && node.children.size() == 3 &&
                tree.tokens[node.op].text == "(" && is_single_name(node.children.front()) &&
                tree.tokens[node.children.front().first].text == "static_assert") {
                const auto* message = &ungrouped(tree.tokens, node.children.back());
                if (is_interpolated_literal(tree, message)) {
                    const auto begin = text.position_of(message->first);
                    diagnostics.push_back({interpolation_lifetime_code, diagnostic_severity::error,
                        begin ? source_span{*begin, *begin} : span,
                        "a 'static_assert' message cannot be a string interpolation '(...)$', "
                        "which makes a std::string at run time - write a string literal"});
                }
            }
            if (node.kind == expression_kind::inspect && node.children.size() > 1 &&
                node.children[1].first < node.children[1].last) {
                const auto& result = node.children[1];
                const auto type = parse_type(tree.tokens, result.first, result.last);
                for (auto index = std::size_t{2}; index < node.children.size(); ++index) {
                    if (node.children[index].kind != expression_kind::alternative) continue;
                    const auto parts = inspect_alternative_of(tree.tokens, node.children[index]);
                    report_value(text, parts.value, span, point, false, type, point);
                }
            }
            inserted(text, node, span, point);
            for (const auto& child : node.children) self(self, child);
        };
        walk(walk, tree.root);
    });
}

// The returns of a view of an object the function owns that only the
// compiler's types tell (`check_returned_views`).
auto check_returned_views(const check_input& input, std::vector<diagnostic>& diagnostics) -> void {
    auto texts = typed_detail::typed_texts{input};
    const auto types = known_types{input.program, input.scopes};
    // A standard string or container, or a `std::array`, not a reference to one.
    const auto holds = std::function<bool(const expression_text&, const expression&)>{
        [&](const expression_text& tree, const expression& value) {
            const auto& written = ungrouped(tree.tokens, value);
            const auto* type = texts.type_at(tree, written);
            // An operator's facts are at its token, `o*`.
            if (type == nullptr && (written.kind == expression_kind::postfix ||
                                    written.kind == expression_kind::prefix)) {
                type = texts.type_at(expression_node(tree, written.op, written.op + 1, node_kind::operator_));
            }
            return type != nullptr && !type->pointer && !type->reference &&
                (type->owner || type->cpp1.starts_with("std::array<"));
        }};
    auto found = texts.each_declaration([&](const ir_declaration& declaration, bool body,
                                                          std::vector<diagnostic>& output) {
        if (declaration.kind != declaration_kind::function || declaration.is_generated ||
            declaration.deduction != return_deduction::none) {
            return;
        }
        auto referents = parameter_referents{{}, {}, &types, &holds};
        if (declaration.function_statements) {
            if (!body) return;
            referents = referents_of(declaration, input.scopes, types);
            referents.holds = &holds;
            check_returns(declaration.function_statements->statements, declaration, input.scopes, referents,
                          output);
            std::erase_if(output, [](const diagnostic& value) { return value.code != owned_address_return_code; });
        }
        else if (!declaration.body.empty() &&
                 owned_return_message(declaration.body, declaration, input.scopes, {}, referents) ==
                     owned_view_message) {
            output.push_back({owned_address_return_code, diagnostic_severity::error,
                              token_span(declaration.body, 0, declaration.span), std::string{owned_view_message}});
        }
    });
    // A temporary that a returned view refers into is `dangling-view`'s to
    // report, which names it.
    std::erase_if(found, [&](const diagnostic& returned) {
        return std::ranges::any_of(diagnostics, [&](const diagnostic& value) {
            return value.code == dangling_view_code && returned.span.begin <= value.span.begin &&
                (value.span.begin <= returned.span.end || value.span.begin.line == returned.span.begin.line);
        });
    });
    diagnostics.insert(diagnostics.end(), found.begin(), found.end());
}

}  // namespace cppfrontier::safety_detail

namespace cppfrontier {

auto check_returned_views(const check_input& input, std::vector<diagnostic>& diagnostics) -> void {
    safety_detail::check_returned_views(input, diagnostics);
}

}  // namespace cppfrontier
