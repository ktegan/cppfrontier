#include "known_types.hpp"

#include <algorithm>
#include <array>
#include <set>
#include <string_view>
#include <variant>

#include "cpp1_text.hpp"
#include "ir_walk.hpp"
#include "mentions.hpp"

namespace cppfrontier {
namespace {

using entry_kind = scope_model::entry_kind;

constexpr auto max_depth = 16;

// The standard containers whose first template argument is their element type.
constexpr auto containers = std::array<std::string_view, 11>{
    "vector", "array", "deque", "list", "forward_list", "span", "set", "multiset",
    "unordered_set", "unordered_multiset", "initializer_list"};

// The template argument `index` of `type` when it names `std::name<...>` for
// one of `names`.
auto standard_argument(const known_type& type, auto names, std::size_t index)
    -> std::optional<known_type> {
    const auto& components = type.type.core().components;
    if (type.type.core().kind != type_kind::name || pointer_depth(type.type) > 0 ||
        components.size() != 2 ||
        components.front().identifier != "std" ||
        std::find(names.begin(), names.end(), components.back().identifier) == names.end() ||
        components.back().arguments.size() <= index) {
        return std::nullopt;
    }
    return known_type{components.back().arguments[index], type.point};
}

auto is_object(const scope_model::entry& value) -> bool {
    return value.kind == entry_kind::object || value.kind == entry_kind::parameter ||
        value.kind == entry_kind::statement_parameter;
}

// Whether a parameter of `function` takes the receiver of a call, the
// object of `x.f()` when `receiver`: its `this`, or the first parameter of
// a function other than a member function without `this`, which `x.f()`
// calls without `x`.
auto binds_receiver(const ir_declaration& function, bool receiver) -> bool {
    return cppfrontier::receiver(function) != nullptr ||
        (receiver && function.scope != declaration_scope::type_scope);
}

// The candidates of `found` viable for `arguments` arguments besides the receiver.
// With `spread`, the last of the `arguments` is a pack expansion `xs...`,
// which passes any number of arguments.
auto viable(const call_candidates& found, std::size_t arguments, bool spread = false)
    -> call_candidates {
    auto result = found;
    result.functions.clear();
    for (const auto* function : found.functions) {
        const auto& parameters = function->parameters;
        const auto count = arguments - (spread ? 1 : 0) +
            (binds_receiver(*function, found.receiver) ? 1 : 0);
        const auto variadic = std::any_of(parameters.begin(), parameters.end(),
            [](const parameter& value) { return value.is_variadic; });
        const auto required = static_cast<std::size_t>(std::count_if(
            parameters.begin(), parameters.end(), [](const parameter& value) {
                return value.default_value.empty() && !value.is_variadic;
            }));
        if ((spread || count >= required) && (variadic || count <= parameters.size())) {
            result.functions.push_back(function);
        }
    }
    return result;
}

// `text` without the whitespace around it, as a multi-line initializer's.
auto trimmed(std::string_view text) -> std::string {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string_view::npos) return {};
    return std::string{text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1)};
}

}

auto call_candidates::parameter_for(const ir_declaration& function, std::size_t argument) const
    -> const parameter* {
    const auto offset = binds_receiver(function, receiver) ? 0 : 1;
    if (argument < static_cast<std::size_t>(offset) || (constructs && argument == 0)) {
        return nullptr;
    }
    const auto& parameters = function.parameters;
    const auto index = argument - static_cast<std::size_t>(offset);
    if (index < parameters.size()) return &parameters[index];
    return !parameters.empty() && parameters.back().is_variadic ? &parameters.back() : nullptr;
}

known_types::known_types(const ir_program& program, const scope_model& scopes)
    : scopes_{scopes}, cpp1_words_{program.cpp1_words},
      no_return_functions_{program.no_return_functions} {
    auto objects = std::vector<const ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
        if (value.kind == declaration_kind::object && value.symbol != invalid_symbol &&
            value.type.is_wildcard()) {
            objects.push_back(&value);
        }
        using enum ir_declaration::special_member_kind;
        if (value.kind == declaration_kind::type && value.symbol != invalid_symbol &&
            std::ranges::none_of(value.members, [](const ir_declaration& member) {
                return member.special_member == copy_constructor ||
                    member.special_member == move_constructor;
            })) {
            uncopied_.insert(value.symbol);
        }
        if (value.kind != declaration_kind::function) return;
        if (is_function_expression_name(value.name)) function_expressions_.emplace(value.name, &value);
        if (value.symbol == invalid_symbol) return;
        const auto scope = scopes.outside(value.symbol).scope;
        // A constructor is named `operator=`, as in the scope model.
        const auto name = is_constructor(value) ? std::string{"operator="} : value.name;
        if (scope != scope_point::none) functions_[{scope, name}].push_back(&value);
        if (value.scope == declaration_scope::file ||
            value.scope == declaration_scope::namespace_scope) {
            namespace_functions_[value.name].push_back(&value);
        }
    }, [&](const statement& value) {
        if (const auto* block = std::get_if<statement::block_form>(&value.form)) {
            for (const auto& parameter : block->parameters) {
                initializers_[&parameter.value] = {&parameter.initializer, scopes.at(parameter)};
            }
        }
        const auto* loop = std::get_if<statement::loop_form>(&value.form);
        if (loop != nullptr && loop->range_parameter &&
            value.kind == statement_kind::for_statement) {
            ranges_[&*loop->range_parameter] = {&loop->condition, scopes.at(value)};
        }
    });
    for (const auto* object : objects) {
        const auto found = function_expressions_.find(trimmed(
            object->alias.empty() ? object->body.source() : object->alias));
        const auto scope = scopes.outside(object->symbol).scope;
        if (found != function_expressions_.end() && scope != scope_point::none) {
            function_objects_.emplace(std::pair{scope, object->name}, found->second);
        }
    }
}

auto known_types::type_of(const scope_model::entry& value) const -> std::optional<known_type> {
    return type_of(value, 0);
}

auto known_types::type_of(const expression_text& text, const expression& node,
                          scope_point point) const -> std::optional<known_type> {
    return type_of(text, node, point, 0);
}

auto known_types::type_of(const scope_model::entry& value, int depth) const
    -> std::optional<known_type> {
    if (depth > max_depth) return std::nullopt;
    if (!value.type.is_wildcard()) {
        return known_type{value.type, {value.scope, value.ordinal}};
    }
    const auto deduced = [&](const initializer& from) -> std::optional<known_type> {
        const auto* whole = from.text != nullptr ? whole_expression(from.text->tree()) : nullptr;
        return whole != nullptr ? type_of(from.text->tree(), *whole, from.point, depth + 1)
                                : std::nullopt;
    };
    if (value.declared_parameter != nullptr) {
        if (const auto found = initializers_.find(value.declared_parameter);
            found != initializers_.end()) {
            return deduced(found->second);
        }
        const auto range = ranges_.find(value.declared_parameter);
        if (range == ranges_.end()) return std::nullopt;
        const auto type = deduced(range->second);
        return type ? standard_argument(*type, containers, 0) : std::nullopt;
    }
    const auto* declaring = value.declaring_statement;
    if (declaring == nullptr) return std::nullopt;
    if (const auto* form = std::get_if<statement::declaration_form>(&declaring->form)) {
        return form->declaration ? deduced({&form->declaration->initializer, scopes_.at(*declaring)})
                                 : std::nullopt;
    }
    const auto* form = std::get_if<statement::destructuring_form>(&declaring->form);
    if (form == nullptr) return std::nullopt;
    const auto binding = std::find_if(form->bindings.begin(), form->bindings.end(),
        [&](const auto& item) { return item.name == value.name; });
    const auto index = static_cast<std::size_t>(binding - form->bindings.begin());
    const auto& tree = form->initializer.tree();
    const auto* whole = whole_expression(tree);
    if (whole == nullptr || index == form->bindings.size()) return std::nullopt;
    const auto type = type_of(tree, *whole, scopes_.at(*declaring), depth + 1);
    constexpr auto tuples = std::array<std::string_view, 2>{"pair", "tuple"};
    return type ? standard_argument(*type, tuples, index) : std::nullopt;
}

auto known_types::type_of(const expression_text& text, const expression& node, scope_point point,
                          int depth) const -> std::optional<known_type> {
    if (depth > max_depth || !point.valid()) return std::nullopt;
    const auto& tokens = text.tokens;
    switch (node.kind) {
    case expression_kind::group:
    case expression_kind::argument:
        return node.children.size() == 1
            ? type_of(text, node.children.front(), point, depth + 1) : std::nullopt;
    case expression_kind::literal: {
        // A user-defined literal, `"abc"s` or `10_km`, may be of any type.
        for (auto at = node.first; at < node.last; ++at) {
            if (tokens[at].kind == expression_token_kind::identifier ||
                (tokens[at].kind == expression_token_kind::number &&
                 detail::has_user_defined_suffix(tokens[at].text))) {
                return std::nullopt;
            }
        }
        auto scalar = known_type{};
        scalar.type.kind = type_kind::fundamental;
        return scalar;
    }
    case expression_kind::typed_value:
        return known_type{parse_type(tokens, node.children[0].first, node.children[0].last), point};
    case expression_kind::is_as:
        if (tokens[node.op].text != "as" || node.children.size() != 2) return std::nullopt;
        return known_type{parse_type(tokens, node.children[1].first, node.children[1].last), point};
    case expression_kind::name: {
        if (!is_single_name(node)) return std::nullopt;
        if (tokens[node.first].text == "this") {
            const auto* type = scopes_.enclosing_type(point);
            if (type == nullptr) return std::nullopt;
            return known_type{parse_type(type->name), {type->scope, type->ordinal}};
        }
        const auto& name = tokens[node.first].text;
        const auto* found = scopes_.lookup(name, point);
        if (found != nullptr) found = scopes_.resolve(*found);
        return found != nullptr && is_object(*found) && !scopes_.in_unseen_base(name, point)
            ? type_of(*found, depth + 1) : std::nullopt;
    }
    case expression_kind::member: {
        if (tokens[node.op].text != "." || node.children.size() != 2 ||
            !is_single_name(node.children[1])) {
            return std::nullopt;
        }
        const auto object = type_of(text, node.children[0], point, depth + 1);
        const auto* type = object ? declared_type(*object) : nullptr;
        const auto* member = type != nullptr
            ? scopes_.member(*type, tokens[node.children[1].first].text) : nullptr;
        return member != nullptr && is_object(*member) ? type_of(*member, depth + 1)
                                                        : std::nullopt;
    }
    case expression_kind::call: {
        if (tokens[node.op].text != "(") return std::nullopt;
        const auto& callee = node.children.front();
        if (callee.kind == expression_kind::name) {
            const auto* found = scopes_.lookup(name_spelling(text, callee), point);
            if (found != nullptr) found = scopes_.resolve(*found);
            if (found != nullptr && found->kind == entry_kind::type) {
                return known_type{parse_type(tokens, callee.first, callee.last), point};
            }
            // `std::string(...)` constructs a standard class.
            auto constructed = parse_type(tokens, callee.first, callee.last);
            if (found == nullptr && is_owning_standard(constructed) &&
                scopes_.lookup("std", point) == nullptr) {
                return known_type{std::move(constructed), point};
            }
        }
        const auto found =
            viable(callee_functions(text, node, point, depth + 1), node.children.size() - 1);
        const auto& functions = found.functions;
        if (found.unseen_function || functions.empty() || functions.front()->type.is_wildcard()) {
            return std::nullopt;
        }
        // A Cpp1 line may declare another overload of a namespace function,
        // and argument-dependent lookup of an unqualified call may find one of
        // Cpp1 code for an argument whose type may be of any namespace.
        const auto namespace_function = [](const ir_declaration* function) {
            return function->scope == declaration_scope::file ||
                function->scope == declaration_scope::namespace_scope;
        };
        if (std::ranges::any_of(functions, namespace_function) &&
            (cpp1_words_.contains(functions.front()->name) ||
             (callee.kind == expression_kind::name &&
              name_spelling(text, callee).find("::") == std::string::npos &&
              !associated_namespaces(text, node, point, depth + 1)))) {
            return std::nullopt;
        }
        // Overloads that return different types leave the call's type unknown.
        const auto same_type = [&](const ir_declaration* function) {
            return function->type.text == functions.front()->type.text &&
                scopes_.outside(function->symbol).scope ==
                    scopes_.outside(functions.front()->symbol).scope;
        };
        if (!std::ranges::all_of(functions, same_type)) return std::nullopt;
        // The return type is named where the function's template parameters are seen.
        return known_type{functions.front()->type, scopes_.inside(functions.front()->symbol)};
    }
    default:
        return std::nullopt;
    }
}

auto known_types::declared_type(const known_type& type) const -> const scope_model::entry* {
    const auto& core = type.type.core();
    if (core.kind != type_kind::name || pointer_depth(type.type) > 0 || !type.point.valid()) {
        return nullptr;
    }
    auto name = std::string{};
    for (const auto& component : core.components) {
        name += (name.empty() ? "" : "::") + component.identifier;
    }
    // A base of Cpp1 code may declare a type of an unqualified name.
    if (!core.is_global && core.components.size() == 1 &&
        scopes_.in_unseen_base(name, type.point)) {
        return nullptr;
    }
    const auto* found = scopes_.lookup(name, type.point);
    if (found != nullptr) found = scopes_.resolve(*found);
    return found != nullptr && found->kind == entry_kind::type &&
            !scopes_.cpp1_specialized(*found, core, cpp1_words_)
        ? found : nullptr;
}

auto known_types::is_owning_standard(const type_id& type) -> bool {
    const auto& core = type.core();
    return core.kind == type_kind::name && core.components.size() == 2 &&
        core.components.front().identifier == "std" &&
        std::set<std::string_view>{"string", "wstring", "u8string", "u16string", "u32string",
            "basic_string", "vector", "deque", "list", "forward_list", "map", "multimap",
            "set", "multiset", "unordered_map", "unordered_multimap", "unordered_set",
            "unordered_multiset", "function", "any", "unique_ptr", "shared_ptr",
            "weak_ptr"}.contains(core.components.back().identifier);
}

auto known_types::is_range(const expression_text& text, const expression& node,
                           scope_point point) const -> bool {
    if (node.kind == expression_kind::range || is_list_group(text.tokens, node)) return true;
    const auto type = type_of(text, node, point);
    if (!type) return false;
    const auto& core = type->type.core();
    return core.kind == type_kind::name && pointer_depth(type->type) == 0 &&
        core.components.size() == 2 && core.components.front().identifier == "std" &&
        (std::ranges::find(containers, core.components.back().identifier) !=
             containers.end() ||
         std::set<std::string_view>{"map", "multimap", "unordered_map", "unordered_multimap",
             "string", "string_view", "basic_string", "basic_string_view"}.contains(
             core.components.back().identifier));
}

auto known_types::is_scalar(const known_type& type) -> bool {
    const auto kind = type.type.core().kind;
    return kind == type_kind::fundamental || kind == type_kind::reference ||
        pointer_depth(type.type) > 0;
}

auto known_types::overloads(const scope_model::entry* found) const
    -> std::vector<const ir_declaration*> {
    if (found == nullptr) return {};
    return functions_of(scopes_.overloads(*found));
}

auto known_types::functions_of(const std::vector<const scope_model::entry*>& set) const
    -> std::vector<const ir_declaration*> {
    auto result = std::vector<const ir_declaration*>{};
    auto scopes = std::vector<std::size_t>{};
    for (const auto* entry : set) {
        const auto* found = scopes_.resolve(*entry);
        // An object that a function expression initializes calls it.
        if (found != nullptr && found->kind == entry_kind::object) {
            if (const auto object = function_objects_.find({found->scope, found->name});
                object != function_objects_.end()) {
                result.push_back(object->second);
                continue;
            }
            const auto* form = found->declaring_statement == nullptr ? nullptr
                : std::get_if<statement::declaration_form>(&found->declaring_statement->form);
            if (form != nullptr && form->declaration && form->declaration->type.is_wildcard()) {
                const auto lambda =
                    function_expressions_.find(trimmed(form->declaration->initializer.source()));
                if (lambda != function_expressions_.end()) result.push_back(lambda->second);
            }
            continue;
        }
        if (found == nullptr || found->kind != entry_kind::function ||
            std::ranges::find(scopes, found->scope) != scopes.end()) {
            continue;
        }
        scopes.push_back(found->scope);
        if (const auto functions = functions_.find({found->scope, found->name});
            functions != functions_.end()) {
            result.insert(result.end(), functions->second.begin(), functions->second.end());
        }
    }
    return result;
}

auto known_types::unseen_overloads(const std::vector<const scope_model::entry*>& set) const
    -> bool {
    return std::ranges::any_of(set, [&](const scope_model::entry* entry) {
        return entry->kind == entry_kind::using_name &&
            scopes_.resolve(*entry)->kind == entry_kind::using_name;
    });
}

auto known_types::associated_namespaces(const expression_text& text, const expression& call,
                                        scope_point point, int depth) const
    -> std::optional<std::vector<std::size_t>> {
    auto arguments = std::vector<const expression*>{};
    // The operands of an operator, `a + b` or `-a`.
    if (call.kind == expression_kind::binary || call.kind == expression_kind::prefix) {
        for (auto index = std::size_t{0}; index < std::min<std::size_t>(call.children.size(), 2);
             ++index) {
            arguments.push_back(&call.children[index]);
        }
    }
    const auto& callee = call.children.front();
    if (call.kind == expression_kind::call && callee.kind == expression_kind::member) {
        arguments.push_back(&callee.children.front());
    }
    for (auto index = std::size_t{1}; call.kind == expression_kind::call &&
         index < call.children.size(); ++index) {
        const auto* node = &call.children[index];
        if (node->kind == expression_kind::argument && !node->children.empty()) {
            node = &node->children.front();
        }
        arguments.push_back(node);
    }
    auto result = std::vector<std::size_t>{};
    // Adds the namespaces of `written`, or returns false when they are not known.
    const auto add = [&](const auto& self, const type_id& written, scope_point at) -> bool {
        const auto& core = written.core();
        if (core.kind == type_kind::fundamental || core.kind == type_kind::expression) return true;
        // A standard type's namespace `std` holds no function of this
        // program, and its template arguments add theirs.
        if (core.kind == type_kind::name && core.components.size() >= 2 &&
            core.components.front().identifier == "std" && scopes_.lookup("std", at) == nullptr) {
            return std::ranges::all_of(core.components, [&](const type_name_component& part) {
                return std::ranges::all_of(part.arguments,
                    [&](const type_id& argument) { return self(self, argument, at); });
            });
        }
        // A type of Cpp1 code may alias any type, and a template's arguments
        // and a type's bases add their namespaces; a pointer, its pointee's.
        const auto* declared = declared_type({core, at});
        if (declared != nullptr) declared = scopes_.aliased(*declared);
        if (declared == nullptr || declared->is_template || !declared->bases.empty() ||
            std::ranges::any_of(core.components, &type_name_component::has_arguments)) {
            return false;
        }
        result.push_back(scopes_.enclosing_namespace(declared->scope));
        return true;
    };
    for (const auto* argument : arguments) {
        const auto type = type_of(text, *argument, point, depth + 1);
        if (!type || !add(add, type->type, type->point)) return std::nullopt;
    }
    return result;
}

auto known_types::unqualified_functions(const expression_text& text, const expression& call,
                                        const std::string& name, scope_point point,
                                        int depth) const -> call_candidates {
    const auto set = scopes_.lookup_overloads(name, point);
    auto candidates = call_candidates{functions_of(set)};
    // A using-declaration or using-directive of Cpp1 code's names, or a
    // member of a base of Cpp1 code, may add functions of Cpp1 code.
    candidates.unseen_function = unseen_overloads(set) ||
        (name.find("::") == std::string::npos &&
         (scopes_.nominates_unseen(name, point) || scopes_.in_unseen_base(name, point)));
    auto& result = candidates.functions;
    // Argument-dependent lookup adds the functions of the namespaces of the
    // argument types, unless ordinary lookup finds a member, a local or an object.
    const auto adl = name.find("::") == std::string::npos &&
        std::ranges::all_of(set, [&](const scope_model::entry* entry) {
            const auto* found = scopes_.resolve(*entry);
            return found != nullptr && found->kind == entry_kind::function;
        }) &&
        std::ranges::all_of(result, [](const ir_declaration* function) {
            return function->scope == declaration_scope::file ||
                function->scope == declaration_scope::namespace_scope;
        });
    const auto others = namespace_functions_.find(name);
    if (!adl || others == namespace_functions_.end() ||
        std::ranges::all_of(others->second, [&](const ir_declaration* function) {
            return std::ranges::find(result, function) != result.end();
        })) {
        return candidates;
    }
    const auto add = [&](const std::vector<const ir_declaration*>& functions) {
        for (const auto* function : functions) {
            if (std::ranges::find(result, function) == result.end()) result.push_back(function);
        }
    };
    // The functions declared in an associated namespace, also by a
    // using-declaration.
    if (const auto namespaces = associated_namespaces(text, call, point, depth)) {
        for (const auto scope : *namespaces) {
            auto declared = scopes_.declared(scope, name);
            std::erase_if(declared, [](const scope_model::entry* entry) {
                return entry->kind != entry_kind::function && entry->kind != entry_kind::using_name;
            });
            add(functions_of(declared));
        }
    }
    // Of an argument whose type may be of any namespace, a call that ordinary
    // lookup does not resolve here may call a function of Cpp1 code.
    else if (!set.empty()) {
        add(others->second);
    }
    return candidates;
}

auto known_types::callee_functions(const expression_text& text, const expression& call,
                                   scope_point point, int depth) const -> call_candidates {
    const auto& tokens = text.tokens;
    const auto& callee = call.children.front();
    if (callee.kind == expression_kind::name) {
        const auto name = name_spelling(text, callee);
        // A function expression called where it appears.
        if (const auto found = function_expressions_.find(name);
            found != function_expressions_.end()) {
            return {{found->second}};
        }
        return unqualified_functions(text, call, name, point, depth);
    }
    if (callee.kind != expression_kind::member || tokens[callee.op].text != "." ||
        callee.children.size() != 2) {
        return {};
    }
    const auto name = name_spelling(text, callee.children[1]);
    if (name.empty()) return {};
    // `x.N::f()` calls the `N::f` that lookup finds, with `x` as its `this` or
    // first argument.
    if (name.find("::") != std::string::npos) {
        const auto set = scopes_.lookup_overloads(name, point);
        return {functions_of(set), true, unseen_overloads(set)};
    }
    const auto object = type_of(text, callee.children[0], point, depth);
    const auto* type = object ? declared_type(*object) : nullptr;
    // A member of the type takes the call; a data member, such as a
    // `std::function`, may call any function.
    if (const auto* member = type != nullptr ? scopes_.member(*type, name) : nullptr) {
        auto members = overloads(member);
        const auto unseen = members.empty();
        return {std::move(members), true, unseen};
    }
    // Another type, as of Cpp1 code, or a type with such a base, may have a
    // member `f` that the call takes.
    auto unseen = type == nullptr &&
        (!object || (object->type.core().kind != type_kind::fundamental &&
                     pointer_depth(object->type) == 0));
    // An alias names the type it aliases, which may be one of Cpp1 code.
    if (type != nullptr) {
        type = scopes_.aliased(*type);
        unseen = type == nullptr;
    }
    auto types = std::vector<const scope_model::entry*>{type};
    for (auto index = std::size_t{0}; type != nullptr && !unseen && index < types.size() &&
         index < 16; ++index) {
        for (const auto& base : types[index]->bases) {
            const auto* found = declared_type({base, {types[index]->scope, types[index]->ordinal}});
            if (found == nullptr) unseen = true;
            else types.push_back(found);
        }
    }
    auto result = unqualified_functions(text, call, name, point, depth);
    result.receiver = true;
    result.unseen_function = result.unseen_function || unseen;
    return result;
}

auto known_types::operator_functions(const expression_text& text, const expression& node,
                                    scope_point point) const -> call_candidates {
    const auto& tokens = text.tokens;
    const auto& operand = node.children.front();
    auto name = std::string{"operator"};
    if (node.kind == expression_kind::call || node.kind == expression_kind::subscript) {
        name += tokens[node.op].text == "(" ? "()" : "[]";
    }
    else {
        const auto end = node.kind == expression_kind::prefix ? operand.first
                                                              : node.children[1].first;
        for (auto index = node.kind == expression_kind::prefix ? node.first : operand.last;
             index < end; ++index) {
            name += tokens[index].text;
        }
    }
    const auto arguments = node.kind == expression_kind::prefix ? std::size_t{0}
        : node.kind == expression_kind::binary ? std::size_t{1} : node.children.size() - 1;
    const auto object = type_of(text, operand, point, 0);
    const auto* type = object && pointer_depth(object->type) == 0 ? declared_type(*object) : nullptr;
    if (type != nullptr) type = scopes_.aliased(*type);
    // A type of Cpp1 code, or a base of one, may declare the operator, and a
    // Cpp1 line may declare one that takes the type.
    auto result = call_candidates{{}, true, type == nullptr || cpp1_words_.contains("operator")};
    auto types = std::vector<const scope_model::entry*>{type};
    for (auto index = std::size_t{0}; !result.unseen_function && index < types.size() &&
         index < 16; ++index) {
        if (const auto* member = scopes_.member(*types[index], name)) {
            for (const auto* function : overloads(member)) result.functions.push_back(function);
        }
        for (const auto& base : types[index]->bases) {
            const auto* found = declared_type({base, {types[index]->scope, types[index]->ordinal}});
            if (found == nullptr) result.unseen_function = true;
            else types.push_back(found);
        }
    }
    if (result.unseen_function) return result;
    // `()` and `[]` are members; another operator may also be a non-member.
    if (node.kind == expression_kind::binary || node.kind == expression_kind::prefix) {
        auto others = unqualified_functions(text, node, name, point, 0);
        std::erase_if(others.functions, [](const ir_declaration* function) {
            return function->scope == declaration_scope::type_scope;
        });
        result.functions.insert(result.functions.end(), others.functions.begin(),
                                others.functions.end());
        result.unseen_function = others.unseen_function;
    }
    return viable(result, arguments);
}

auto known_types::constructors(const known_type& type, std::size_t arguments,
                               bool assigns) const -> call_candidates {
    if (pointer_depth(type.type) > 0) return {};
    const auto* declared = declared_type(type);
    if (declared != nullptr) declared = scopes_.aliased(*declared);
    if (declared == nullptr) return {{}, false, true};
    auto result = call_candidates{overloads(scopes_.member(*declared, "operator="))};
    std::erase_if(result.functions, [&](const ir_declaration* function) {
        return !is_constructor(*function) && !is_value_set_constructor(*function) &&
            !(assigns && is_value_set_assignment(*function));
    });
    result.constructs = true;
    if (arguments == 1) {
        result.constructed = declared;
        result.implicitly_copied = uncopied_.contains(declared->symbol);
    }
    return viable(result, arguments);
}

auto known_types::callees(const expression_text& text, const expression& call,
                          scope_point point) const -> call_candidates {
    if (call.kind == expression_kind::typed_value) {
        const auto& type = call.children[0];
        const auto& value = call.children[1];
        const auto list = value.kind == expression_kind::group && value.children.size() != 1;
        return constructors({parse_type(text.tokens, type.first, type.last), point},
                            list ? value.children.size() : 1);
    }
    // `v = x` constructs or assigns `v` from `x`.
    if (call.kind == expression_kind::assignment) {
        const auto type = type_of(text, call.children[0], point);
        return type && text.tokens[call.op].text == "=" ? constructors(*type, 1, true)
                                                         : call_candidates{};
    }
    if (call.kind == expression_kind::binary || call.kind == expression_kind::prefix ||
        call.kind == expression_kind::subscript) {
        return operator_functions(text, call, point);
    }
    if (call.kind != expression_kind::call || call.children.empty() ||
        text.tokens[call.op].text != "(") {
        return {};
    }
    const auto& callee = call.children.front();
    // `new<T>(...)`, `unique.new<T>(...)` and `shared.new<T>(...)` construct a
    // `T`, also qualified by `cpp2::`.
    const auto unqualified = [&](const expression& name) {
        auto at = name.first + (text.tokens[name.first].text == "::" ? 1 : 0);
        return at + 2 < name.last && text.tokens[at].text == "cpp2" &&
                text.tokens[at + 1].text == "::"
            ? at + 2 : name.first;
    };
    // The first token of the type that `name` allocates, or 0.
    const auto allocation = [&](const expression& name) {
        if (name.kind != expression_kind::name) return std::size_t{0};
        const auto at = unqualified(name);
        return name.last >= at + 4 && text.tokens[at].text == "new" &&
                text.tokens[at + 1].text == "<" && text.tokens[name.last - 1].text == ">"
            ? at + 2 : std::size_t{0};
    };
    const auto allocator = [&](const expression& object) {
        if (object.kind != expression_kind::name) return false;
        const auto at = unqualified(object);
        const auto& name = text.tokens[at].text;
        return at + 1 == object.last && (name == "unique" || name == "shared") &&
            (at != object.first || scopes_.lookup(name, point) == nullptr);
    };
    const auto* allocated = allocation(callee) != 0 ? &callee
        : callee.kind == expression_kind::member && text.tokens[callee.op].text == "." &&
                allocator(callee.children[0]) && allocation(callee.children[1]) != 0
            ? &callee.children[1] : nullptr;
    if (allocated != nullptr) {
        return constructors({parse_type(text.tokens, allocation(*allocated), allocated->last - 1),
                             point}, call.children.size() - 1);
    }
    if (callee.kind == expression_kind::name) {
        const auto* found = scopes_.lookup(name_spelling(text, callee), point);
        if (found != nullptr) found = scopes_.resolve(*found);
        if (found != nullptr && found->kind == entry_kind::type) {
            return constructors({parse_type(text.tokens, callee.first, callee.last), point},
                                call.children.size() - 1);
        }
        // An object of a type declared here is called by its `operator()`.
        if (found != nullptr && is_object(*found) &&
            !function_objects_.contains({found->scope, found->name})) {
            const auto type = type_of(*found);
            if (type && declared_type(*type) != nullptr) return operator_functions(text, call, point);
        }
    }
    auto found = callee_functions(text, call, point, 0);
    found.cpp1_named = !found.functions.empty() &&
        found.functions.front()->scope != declaration_scope::type_scope &&
        cpp1_words_.contains(found.functions.front()->name);
    found.unseen_function = found.unseen_function || found.cpp1_named;
    const auto& last = call.children.back();
    const auto& expanded = last.kind == expression_kind::argument ? last.children.front() : last;
    const auto spread = call.children.size() > 1 && expanded.kind == expression_kind::postfix &&
        text.tokens[expanded.op].text == "..." && expanded.children.size() == 1;
    return viable(found, call.children.size() - 1, spread);
}

}
