#include "known_types.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <set>
#include <string_view>
#include <variant>

#include "cpp1_text.hpp"
#include "declaration_bindings.hpp"
#include "interpolation.hpp"
#include "ir_walk.hpp"
#include "member_calls.hpp"
#include "mentions.hpp"
#include "metafunction_names.hpp"
#include "operators.hpp"

namespace cppfrontier {
namespace {

using entry_kind = scope_model::entry_kind;

// Whether `type` is a fundamental arithmetic type, also through an alias,
// for which no operator function is called.
auto arithmetic(const known_type& type, const scope_model& scopes) -> bool {
    const auto named = unaliased(type.type, scopes, type.point);
    const auto& core = named.core();
    return pointer_depth(named) == 0 && !named.is_void() &&
        (core.kind == type_kind::fundamental ||
         (core.kind == type_kind::name && is_standard_integer_alias(core.text)));
}

// A fundamental type whose name is not known, as a floating literal's.
auto unnamed_fundamental(scope_point point) -> known_type {
    auto result = known_type{{}, point};
    result.type.kind = type_kind::fundamental;
    return result;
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

// Whether the last argument of `call` is a pack expansion `xs...`.
auto spreads(const expression_text& text, const expression& call) -> bool {
    const auto& last = call.children.back();
    const auto& expanded = last.kind == expression_kind::argument ? last.children.front() : last;
    return call.children.size() > 1 && expanded.kind == expression_kind::postfix &&
        text.tokens[expanded.op].text == "..." && expanded.children.size() == 1;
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
    if (applies || (invokes && argument <= 1)) return nullptr;
    if (invokes) --argument;
    const auto offset = binds_receiver(function, receiver) ? 0 : 1;
    if (argument < static_cast<std::size_t>(offset) || (constructs && argument == 0)) {
        return nullptr;
    }
    const auto& parameters = function.parameters;
    const auto index = argument - static_cast<std::size_t>(offset);
    if (index < parameters.size()) return &parameters[index];
    return !parameters.empty() && parameters.back().is_variadic ? &parameters.back() : nullptr;
}

known_types::known_types(const ir_program& program, const scope_model& scopes,
                         const name_table* names)
    : scopes_{scopes}, cpp1_{program.cpp1}, names_{names} {
    auto objects = std::vector<const ir_declaration*>{};
    const auto declaration_facts = [&](const ir_declaration& value) {
        if (value.kind == declaration_kind::object && value.symbol != invalid_symbol &&
            value.type.is_wildcard()) {
            objects.push_back(&value);
        }
        if (value.kind == declaration_kind::type && value.symbol != invalid_symbol &&
            (has_metafunction(value, metafunction_name::enum_type) || has_metafunction(value, metafunction_name::flag_enum))) {
            enumerations_.insert(value.symbol);
        }
        if (value.kind == declaration_kind::type && value.symbol != invalid_symbol) {
            types_.emplace(value.symbol, &value);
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
        if (value.is_entry_point && value.parameters.size() == 1 &&
            is_main_args_parameter(value.parameters.front())) {
            main_args_ = &value.parameters.front();
        }
        if (is_function_expression_name(value.name)) {
            function_expressions_.emplace(value.name, &value);
            if (const auto* expression = find_function_expression(program.function_expressions,
                                                                  value.name)) {
                for (const auto& capture : expression->captures) {
                    if (const auto* entry = scopes.declared_as(capture)) {
                        captures_[entry] = {&capture.expression, scopes.outside(value.symbol)};
                    }
                }
            }
        }
        if (value.symbol == invalid_symbol) return;
        const auto scope = scopes.outside(value.symbol).scope;
        // A constructor is named `operator=`, as in the scope model.
        const auto name = is_constructor(value) ? std::string{"operator="} : value.name;
        if (scope != scope_point::none) functions_[{scope, name}].push_back(&value);
        if (value.scope == declaration_scope::file ||
            value.scope == declaration_scope::namespace_scope) {
            namespace_functions_[value.name].push_back(&value);
        }
    };
    const auto statement_facts = [&](const statement& value) {
        if (const auto* block = std::get_if<statement::block_form>(&value.form)) {
            for (const auto& parameter : block->parameters) {
                initializers_[&parameter.value] = {&parameter.initializer, scopes.at(parameter)};
            }
        }
    };
    ir_detail::visit_declarations(program.declarations, declaration_facts, statement_facts);
    ir_detail::visit_declarations(program.included, declaration_facts, statement_facts);
    for (const auto* object : objects) {
        const auto found = function_expressions_.find(trimmed(
            (object->alias.empty() ? object->body : object->alias).source()));
        const auto scope = scopes.outside(object->symbol).scope;
        if (found != function_expressions_.end() && scope != scope_point::none) {
            function_objects_.emplace(std::pair{scope, object->name}, found->second);
        }
    }
}

// `member`, the type of a member of a program class template with
// `parameters`, with each parameter it names replaced by the argument that
// `written`, looked up at `point`, gives for it, `std::vector<std::string>`
// for `items: std::vector<T>` of `rec<std::string>`. Other names are looked
// up where the member is declared, so `member` is kept unless every name
// in the arguments there finds what it does at `point`, and unless each
// parameter it names has an argument.
auto known_types::specialized(const known_type& member,
                              std::span<const template_parameter> parameters,
                              const type_name_component& written, scope_point point) const
    -> known_type {
    const auto same_names = [&](const auto& self, const type_id& type) -> bool {
        if (type.kind == type_kind::name && !type.is_global && !type.components.empty() &&
            scopes_.lookup(type.components.front().identifier, point) !=
                scopes_.lookup(type.components.front().identifier, member.point)) {
            return false;
        }
        return std::ranges::all_of(type.children, [&](const type_id& child) {
                   return self(self, child);
               }) &&
            std::ranges::all_of(type.components, [&](const type_name_component& component) {
                return std::ranges::all_of(component.arguments, [&](const type_id& argument) {
                    return self(self, argument);
                });
            });
    };
    const auto& text = member.type.text;
    auto result = std::string{};
    auto substituted = false;
    for (std::size_t at = 0; at < text.size();) {
        if (!detail::is_identifier_continue(text[at]) ||
            (at > 0 && detail::is_identifier_continue(text[at - 1]))) {
            result += text[at++];
            continue;
        }
        auto end = at;
        while (end < text.size() && detail::is_identifier_continue(text[end])) ++end;
        const auto word = std::string_view{text}.substr(at, end - at);
        const auto qualified = result.ends_with("::") || result.ends_with(".");
        const auto found = std::ranges::find(parameters, word, &template_parameter::name);
        if (qualified || found == parameters.end()) {
            result += word;
        }
        else {
            const auto index = static_cast<std::size_t>(found - parameters.begin());
            if (found->is_variadic || index >= written.arguments.size() ||
                written.arguments[index].text.empty() ||
                !same_names(same_names, written.arguments[index])) {
                return member;
            }
            result += written.arguments[index].text;
            substituted = true;
        }
        at = end;
    }
    return substituted ? known_type{parse_type(result), member.point} : member;
}

auto known_types::type_of(const scope_model::entry& value) const -> std::optional<known_type> {
    // An object whose initializer needs its own type, `x: = y; y: = x;`, has none.
    const auto step = chain<const scope_model::entry*>::step{typing_, &value};
    if (!step.entered()) {
        ++cuts_;
        return std::nullopt;
    }
    return entry_type(value);
}

auto known_types::type_of(const expression_text& text, const expression& node,
                          scope_point point) const -> std::optional<known_type> {
    if (!point.valid()) return std::nullopt;
    // Only a nested call or member, whose object several steps of the call
    // that contains it type again, is remembered; not one whose type
    // depended on an object's type not found for being already sought.
    const auto remembered = open_calls_ > 0 &&
        (node.kind == expression_kind::call || node.kind == expression_kind::member);
    const auto key = memo_key{&text, &node, point.scope, point.ordinal};
    if (remembered) {
        if (const auto found = memo_.find(key); found != memo_.end()) return found->second;
    }
    struct open_call final {
        const known_types& types;
        explicit open_call(const known_types& owner) : types(owner) { ++types.open_calls_; }
        ~open_call() { if (--types.open_calls_ == 0) types.memo_.clear(); }
        open_call(const open_call&) = delete;
        auto operator=(const open_call&) -> open_call& = delete;
    } const open{*this};
    const auto cuts = cuts_;
    auto result = compute_type_of(text, node, point);
    if (remembered && cuts == cuts_) memo_.emplace(key, result);
    return result;
}

auto known_types::entry_type(const scope_model::entry& value) const
    -> std::optional<known_type> {
    if (!value.type.is_wildcard()) {
        return known_type{value.type, value.point()};
    }
    if (const auto from = initializer_of(value)) {
        // A chain of whole copies, `y := x`, takes its first link's type
        // whatever its length.
        const auto* source = copied_root(value);
        if (source == nullptr) return std::nullopt;
        if (source != &value) return type_of(*source);
        const auto* whole = from->text != nullptr ? whole_expression(from->text->tree()) : nullptr;
        return whole != nullptr ? type_of(from->text->tree(), *whole, from->point)
                                : std::nullopt;
    }
    if (value.declared_parameter != nullptr) {
        // `that` is of the type whose member function declares it, as `this` is.
        if (value.name == "that") {
            const auto* type = scopes_.enclosing_type(value.point());
            if (type == nullptr) return std::nullopt;
            return known_type{parse_type(type->name), type->point()};
        }
        // `main`'s `args` is the runtime's `cpp2::args`.
        if (value.declared_parameter == main_args_) {
            return known_type{parse_type("cpp2::args"), value.point()};
        }
        return std::nullopt;
    }
    const auto* declaring = value.declaring_statement;
    if (declaring == nullptr) {
        // An enumerator is of its enumeration's type.
        const auto* type = value.kind == entry_kind::object
            ? scopes_.enclosing_type(value.point()) : nullptr;
        if (type == nullptr || !enumerations_.contains(type->symbol)) return std::nullopt;
        return known_type{parse_type(type->name), type->point()};
    }
    return std::nullopt;
}

auto known_types::named_value(const expression_text& text, const expression& node,
                              scope_point point) const -> const scope_model::entry* {
    const auto& name = text.tokens[node.first].text;
    if (!is_single_name(node) || name == "this" || name == "true" || name == "false") {
        return nullptr;
    }
    // A capture has the type of what it copies, where its function expression appears.
    if (const auto* bound = names_ != nullptr ? names_->at(text, node.first) : nullptr;
        bound != nullptr && bound->capture != nullptr) {
        return scopes_.declared_as(*bound->capture);
    }
    // A value template parameter has its declared type.
    const auto* found = this->found(text, node.first, name, point);
    const auto value = found != nullptr &&
        (is_object(*found) ||
         (found->kind == entry_kind::template_parameter && !found->type.empty()));
    return value && !scopes_.in_unseen_base(name, point) ? found : nullptr;
}

auto known_types::initializer_of(const scope_model::entry& value) const
    -> std::optional<initializer> {
    if (const auto found = captures_.find(&value); found != captures_.end()) return found->second;
    if (value.declared_parameter != nullptr) {
        const auto found = initializers_.find(value.declared_parameter);
        return found != initializers_.end() ? std::optional{found->second} : std::nullopt;
    }
    const auto* declaring = value.declaring_statement;
    const auto* form = declaring != nullptr
        ? std::get_if<statement::declaration_form>(&declaring->form) : nullptr;
    if (form == nullptr || !form->declaration) return std::nullopt;
    return initializer{&form->declaration->initializer, scopes_.at(*declaring)};
}

auto known_types::copied_root(const scope_model::entry& value) const
    -> const scope_model::entry* {
    // The object whose whole value `at`'s initializer is, or null.
    const auto copied = [&](const scope_model::entry& at) -> const scope_model::entry* {
        if (!at.type.is_wildcard()) return nullptr;
        const auto from = initializer_of(at);
        const auto* whole = from && from->text != nullptr && from->point.valid()
            ? whole_expression(from->text->tree()) : nullptr;
        return whole != nullptr
            ? named_value(from->text->tree(), ungrouped(from->text->tree().tokens, *whole),
                          from->point)
            : nullptr;
    };
    auto chain = std::vector<const scope_model::entry*>{};
    const auto* at = &value;
    const scope_model::entry* root = nullptr;
    for (;;) {
        // A link being followed, of a cycle, is null.
        if (const auto found = copied_roots_.find(at); found != copied_roots_.end()) {
            root = found->second;
            break;
        }
        const auto* next = copied(*at);
        if (next == nullptr) {
            root = at;
            break;
        }
        copied_roots_.emplace(at, nullptr);
        chain.push_back(at);
        at = next;
    }
    for (const auto* link : chain) copied_roots_[link] = root;
    return root;
}

auto known_types::compute_type_of(const expression_text& text, const expression& node,
                                  scope_point point) const
    -> std::optional<known_type> {
    const auto& tokens = text.tokens;
    switch (node.kind) {
    case expression_kind::group:
    case expression_kind::argument:
        return node.children.size() == 1
            ? type_of(text, node.children.front(), point) : std::nullopt;
    case expression_kind::literal: {
        // A user-defined literal, `"abc"s` or `10_km`, may be of any type.
        for (auto at = node.first; at < node.last; ++at) {
            if (tokens[at].kind == expression_token_kind::identifier ||
                (tokens[at].kind == expression_token_kind::number &&
                 detail::has_user_defined_suffix(tokens[at].text))) {
                return std::nullopt;
            }
        }
        // Adjacent string literals without an interpolation are an array,
        // which decays to a pointer to its first character: `*const char`
        // for `"abc"`, `*const char8_t` for `u8"abc"`.
        if (node.first < node.last &&
            std::all_of(tokens.begin() + static_cast<std::ptrdiff_t>(node.first),
                        tokens.begin() + static_cast<std::ptrdiff_t>(node.last),
                        [](const expression_token& token) {
                            return token.kind == expression_token_kind::string &&
                                interpolated_expressions(token.text).empty();
                        })) {
            return known_type{string_literal_type(tokens[node.first].text), point};
        }
        // An integer literal of type `int` or `unsigned int` is of that type,
        // and a character literal of its character type.
        auto scalar = known_type{};
        scalar.type.kind = type_kind::fundamental;
        if (node.last == node.first + 1 && tokens[node.first].kind == expression_token_kind::number) {
            scalar.type.text = detail::integer_literal_type(tokens[node.first].text);
        }
        if (node.last == node.first + 1 &&
            tokens[node.first].kind == expression_token_kind::character) {
            scalar.type.text = character_type(tokens[node.first].text);
        }
        return scalar;
    }
    case expression_kind::prefix: {
        // A built-in operator of a fundamental operand, as `-x` or `!b`, is
        // of a fundamental type: `!` a `bool`, `-1` and `+1` their literal's,
        // another the promoted operand's, which is not named.
        const auto& op = tokens[node.op].text;
        if (node.children.size() != 1 || (op != "-" && op != "+" && op != "~" && op != "!")) {
            return std::nullopt;
        }
        auto operand = type_of(text, node.children.front(), point);
        if (!operand || !arithmetic(*operand, scopes_)) return std::nullopt;
        if (op == "!") return known_type{parse_type("bool"), point};
        const auto literal =
            ungrouped(tokens, node.children.front()).kind == expression_kind::literal;
        return op != "~" && literal && !operand->type.text.empty() ? *operand
                                                                   : unnamed_fundamental(point);
    }
    case expression_kind::binary: {
        // A built-in operator of fundamental operands: a comparison or a
        // logical operator is a `bool`, another of a fundamental type that
        // the usual arithmetic conversions choose, which is not named.
        if (node.children.size() < 2) return std::nullopt;
        for (const auto& operand : node.children) {
            const auto type = type_of(text, operand, point);
            if (!type || !arithmetic(*type, scopes_)) return std::nullopt;
        }
        const auto& op = tokens[node.children.front().last].text;
        if (op == "<=>") return std::nullopt;
        return is_comparison_operator(op) || is_logical_operator(op) ? known_type{parse_type("bool"), point}
                                    : unnamed_fundamental(point);
    }
    case expression_kind::inspect: {
        // Of its written result type.
        if (node.children.size() < 2) return std::nullopt;
        const auto& written = node.children[1];
        auto result = parse_type(tokens, written.first, written.last);
        if (result.is_wildcard()) return std::nullopt;
        return known_type{std::move(result), point};
    }
    case expression_kind::typed_value:
        return known_type{parse_type(tokens, node.children[0].first, node.children[0].last), point};
    case expression_kind::is_as:
        if (tokens[node.op].text != "as" || node.children.size() != 2) return std::nullopt;
        return known_type{parse_type(tokens, node.children[1].first, node.children[1].last), point};
    case expression_kind::name: {
        // A qualified name without template arguments, `E::a`, of an object
        // has its type.
        if (!is_single_name(node)) {
            const auto name = name_spelling(text, node);
            auto written = std::string{};
            for (auto at = node.first; at < node.last; ++at) written += tokens[at].text;
            const auto* found = name == written ? this->found(text, node.first, name, point)
                                                : nullptr;
            return found != nullptr && found->kind == entry_kind::object
                ? type_of(*found) : std::nullopt;
        }
        if (tokens[node.first].text == "this") {
            const auto* type = scopes_.enclosing_type(point);
            if (type == nullptr) return std::nullopt;
            return known_type{parse_type(type->name), type->point()};
        }
        const auto& name = tokens[node.first].text;
        if (name == "true" || name == "false") return known_type{parse_type("bool"), point};
        const auto* value = named_value(text, node, point);
        return value != nullptr ? type_of(*value) : std::nullopt;
    }
    case expression_kind::member: {
        if (tokens[node.op].text != "." || node.children.size() != 2 ||
            !is_single_name(node.children[1])) {
            return std::nullopt;
        }
        const auto object = type_of(text, node.children[0], point);
        // A named return value of a function's result struct `f_ret`.
        if (object && object->returned_by != nullptr) {
            const auto& name = tokens[node.children[1].first].text;
            for (const auto& named : object->returned_by->named_returns) {
                if (named.value.name == name && !named.value.type.is_wildcard()) {
                    return known_type{named.value.type, object->point};
                }
            }
            return std::nullopt;
        }
        const auto* type = object ? declared_type(*object) : nullptr;
        const auto* member = type != nullptr
            ? scopes_.member(*type, tokens[node.children[1].first].text) : nullptr;
        if (member == nullptr || !is_object(*member)) return std::nullopt;
        // A member typed by a type parameter `T` of a program class template
        // has the type that the object's specialization gives for `T`:
        // `o.text` is a `std::string` for `o: trec<std::string>` and
        // `trec: <T> type = { text: T; }`.
        const auto& written = object->type.core().components.back();
        const auto& parameters = type->template_parameters;
        const auto& declared = member->type;
        for (std::size_t index = 0; declared.kind == type_kind::name && !declared.is_global &&
                 declared.components.size() == 1 && !declared.components.front().has_arguments &&
                 index < parameters.size() && index < written.arguments.size() &&
                 !parameters[index].is_variadic && parameters[index].is_type_parameter();
             ++index) {
            if (parameters[index].name == declared.components.front().identifier) {
                return known_type{written.arguments[index], object->point};
            }
        }
        auto result = type_of(*member);
        return result ? specialized(*result, parameters, written, object->point) : result;
    }
    case expression_kind::postfix: {
        // The address `x&` of an object of type `T` is a `*T`, and the
        // pointee `p*` of a raw pointer is what it points to.
        if (node.children.size() != 1) return std::nullopt;
        // `n++` and `n--` of a number are the number's type.
        if (tokens[node.op].text == "++" || tokens[node.op].text == "--") {
            auto object = type_of(text, node.children.front(), point);
            return object && object->type.kind == type_kind::fundamental ? object : std::nullopt;
        }
        if (tokens[node.op].text == "&") {
            auto object = type_of(text, node.children.front(), point);
            if (!object || object->type.text.empty()) return std::nullopt;
            auto address = type_id{};
            address.kind = type_kind::pointer;
            address.text = "*" + object->type.text;
            address.children.push_back(std::move(object->type));
            return known_type{std::move(address), object->point};
        }
        if (tokens[node.op].text != "*") return std::nullopt;
        auto pointer = type_of(text, node.children.front(), point);
        if (!pointer) return std::nullopt;
        const auto* type = &pointer->type;
        if (type->kind == type_kind::constant && !type->children.empty()) {
            type = &type->children.front();
        }
        if (type->kind != type_kind::pointer || type->children.empty()) return std::nullopt;
        return known_type{type->children.front(), pointer->point};
    }
    case expression_kind::subscript: {
        const auto object = type_of(text, node.children.front(), point);
        if (!object) return std::nullopt;
        // A type of this program's `operator[]`, whose overloads all return one type.
        const auto* type = declared_type(*object);
        const auto functions = type != nullptr
            ? overloads(scopes_.member(*type, "operator[]")) : std::vector<const ir_declaration*>{};
        if (functions.empty() ||
            !std::ranges::all_of(functions, [&](const ir_declaration* function) {
                return !function->type.is_wildcard() && function->named_returns.empty() &&
                    function->type.text == functions.front()->type.text;
            })) {
            return std::nullopt;
        }
        return known_type{functions.front()->type, scopes_.inside(functions.front()->symbol)};
    }
    case expression_kind::call: {
        if (tokens[node.op].text != "(") return std::nullopt;
        if (auto pointer = allocation(text, node, point)) return pointer;
        const auto& callee = node.children.front();
        if (callee.kind == expression_kind::name) {
            const auto* found = this->found(text, callee.first, name_spelling(text, callee), point);
            if (found != nullptr && found->kind == entry_kind::type) {
                return known_type{parse_type(tokens, callee.first, callee.last), point};
            }
        }
        // A call of a pointer to a function returns that function type's result.
        if (auto result = wrapped_result(type_of(text, callee, point))) return result;
        const auto found =
            viable(callee_functions(text, node, point), node.children.size() - 1);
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
            (cpp1_.holds(functions.front()->name) ||
             (callee.kind == expression_kind::name &&
              name_spelling(text, callee).find("::") == std::string::npos &&
              !associated_namespaces(text, node, point)))) {
            return std::nullopt;
        }
        // Overloads that return different types leave the call's type unknown.
        const auto same_type = [&](const ir_declaration* function) {
            return function->type.text == functions.front()->type.text &&
                scopes_.outside(function->symbol).scope ==
                    scopes_.outside(functions.front()->symbol).scope;
        };
        if (!std::ranges::all_of(functions, same_type)) return std::nullopt;
        // The return type is named where the function's template parameters
        // are seen. A function with one named return value returns its type,
        // one with several their result struct `f_ret`.
        const auto* function = functions.front();
        const auto inside = scopes_.inside(function->symbol);
        if (!function->error_type.empty()) return known_type{function->type, inside};
        if (function->named_returns.size() == 1) {
            const auto& only = function->named_returns.front().value.type;
            return only.is_wildcard() ? std::nullopt : std::optional{known_type{only, inside}};
        }
        return known_type{function->type, inside,
                          function->named_returns.empty() ? nullptr : function};
    }
    default:
        return std::nullopt;
    }
}

auto known_types::wrapped_result(const std::optional<known_type>& callee, bool by_value) const
    -> std::optional<known_type> {
    if (!callee) return std::nullopt;
    const auto named = unaliased(callee->type, scopes_, callee->point);
    const auto* function = &named;
    if (function->kind == type_kind::constant && !function->children.empty()) {
        function = &function->children.front();
    }
    if (function->kind == type_kind::pointer && !function->children.empty()) {
        function = &function->children.front();
    }
    if (function->kind != type_kind::function || function->children.empty() ||
        function->children.back().is_wildcard() ||
        function->children.back().kind == type_kind::none ||
        (by_value && (function->returns_forward ||
                      function->children.back().kind == type_kind::reference))) {
        return std::nullopt;
    }
    return known_type{function->children.back(), callee->point};
}

auto known_types::bound(const expression_text& text, std::size_t index, const std::string& name)
    const -> const name_resolution* {
    const auto* binding = names_ != nullptr ? names_->at(text, index) : nullptr;
    return binding != nullptr && binding->name == name &&
            (binding->found != nullptr || binding->use == name_use::capture)
        ? binding : nullptr;
}

auto known_types::found(const expression_text& text, std::size_t index, const std::string& name,
                        scope_point point) const -> const scope_model::entry* {
    if (const auto* binding = bound(text, index, name)) {
        return binding->use == name_use::capture ? nullptr : binding->target;
    }
    const auto* found = scopes_.lookup(name, point);
    return found != nullptr ? scopes_.resolve(*found) : nullptr;
}

auto known_types::name_at(const expression_text& text, std::size_t index,
                          scope_point point) const -> const scope_model::entry* {
    const auto& name = text.tokens[index].text;
    if (const auto* binding = bound(text, index, name)) {
        return binding->use == name_use::capture ? scopes_.declared_as(*binding->capture)
                                                 : binding->found;
    }
    return scopes_.lookup(name, point);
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
            !scopes_.cpp1_specialized(*found, core, cpp1_)
        ? found : nullptr;
}

auto known_types::character_type(std::string_view literal) -> std::string {
    const auto prefix = literal.substr(0, detail::encoding_prefix_size(literal, 0));
    return prefix == "u8" ? "char8_t" : prefix == "u" ? "char16_t"
        : prefix == "U" ? "char32_t" : prefix == "L" ? "wchar_t" : "char";
}

auto known_types::string_literal_type(std::string_view literal) -> type_id {
    return parse_type("* const " + character_type(literal));
}

auto known_types::is_owning_standard(const type_id& type) -> bool {
    const auto& core = type.core();
    if (core.kind != type_kind::name || core.components.empty() ||
        core.components.front().identifier != "std") {
        return false;
    }
    if (core.components.size() == 3) {
        return core.components[1].identifier == "filesystem" &&
            core.components[2].identifier == "path" && !core.components[2].has_arguments;
    }
    return core.components.size() == 2 &&
        std::set<std::string_view>{"string", "wstring", "u8string", "u16string", "u32string",
            "basic_string", "vector", "deque", "list", "forward_list", "map", "multimap",
            "set", "multiset", "unordered_map", "unordered_multimap", "unordered_set",
            "unordered_multiset", "flat_map", "flat_multimap", "flat_set", "flat_multiset",
            "valarray", "queue", "stack", "priority_queue", "stringstream", "istringstream",
            "ostringstream", "wstringstream", "wistringstream", "wostringstream",
            "basic_stringstream", "basic_istringstream", "basic_ostringstream", "stringbuf",
            "wstringbuf", "basic_stringbuf", "function", "any", "unique_ptr", "shared_ptr",
            "weak_ptr"}.contains(core.components.back().identifier);
}

auto known_types::is_unassignable_standard(const type_id& type) -> bool {
    if (type.kind != type_kind::name || type.components.size() != 2 ||
        type.components.front().identifier != "std") {
        return false;
    }
    const auto& last = type.components.back();
    // A `std::array` is assigned element by element.
    if (last.identifier == "array") {
        return !last.arguments.empty() && (is_unassignable_standard(last.arguments.front()) ||
                                           is_immovable_standard(last.arguments.front()));
    }
    // A `std::atomic` is assigned its value.
    return last.identifier == "thread" || last.identifier == "jthread" ||
        (is_immovable_standard(type) && !is_standard_atomic(type));
}

auto known_types::is_standard_atomic(const type_id& type) -> bool {
    if (type.kind != type_kind::name || type.components.size() != 2 ||
        type.components.front().identifier != "std") {
        return false;
    }
    const auto& last = type.components.back();
    return last.identifier == "atomic" ||
        (last.identifier.starts_with("atomic_") && last.identifier != "atomic_ref" &&
         last.identifier != "atomic_flag" && !last.has_arguments);
}

auto known_types::is_standard_lock(const type_id& type) -> bool {
    return type.kind == type_kind::name && type.components.size() == 2 &&
        type.components.front().identifier == "std" &&
        std::set<std::string_view>{"unique_lock", "shared_lock", "lock_guard",
            "scoped_lock"}.contains(type.components.back().identifier);
}

auto known_types::is_immovable_standard(const type_id& type) -> bool {
    if (type.kind != type_kind::name || type.components.size() != 2 ||
        type.components.front().identifier != "std") {
        return false;
    }
    // A `std::array` or `std::optional` of one moves its value.
    const auto& last = type.components.back();
    if (last.identifier == "array" || last.identifier == "optional") {
        return !last.arguments.empty() && is_immovable_standard(last.arguments.front());
    }
    return is_standard_atomic(type) ||
        std::set<std::string_view>{"mutex", "recursive_mutex", "timed_mutex",
            "recursive_timed_mutex", "shared_mutex", "shared_timed_mutex", "condition_variable",
            "condition_variable_any", "atomic_flag", "once_flag", "latch", "barrier",
            "counting_semaphore", "binary_semaphore", "seed_seq", "random_device",
            "stop_callback"}.contains(type.components.back().identifier);
}

auto known_types::is_standard_view(const type_id& type) -> bool {
    const auto& core = type.core();
    return core.kind == type_kind::name && pointer_depth(type) == 0 &&
        core.components.size() == 2 && core.components.front().identifier == "std" &&
        std::set<std::string_view>{"string_view", "wstring_view", "u8string_view",
            "u16string_view", "u32string_view", "basic_string_view", "span",
            "reference_wrapper"}.contains(
            core.components.back().identifier);
}

auto known_types::is_standard_match(const type_id& type) -> bool {
    const auto& core = type.core();
    if (core.kind != type_kind::name || pointer_depth(type) != 0 ||
        core.components.size() != 2 || core.components.front().identifier != "std") {
        return false;
    }
    const auto& name = core.components.back().identifier;
    return name == "match_results" || name == "smatch" || name == "cmatch" ||
        name == "wsmatch" || name == "wcmatch" || name.ends_with("sub_match") ||
        name.ends_with("regex_iterator") ||
        name.ends_with("regex_token_iterator");
}

auto known_types::is_standard_range_view(const type_id& type) -> bool {
    const auto& core = type.core();
    if (core.kind != type_kind::name || pointer_depth(type) != 0 ||
        core.components.front().identifier != "std") {
        return false;
    }
    const auto& name = core.components.back().identifier;
    if (core.components.size() == 2) return name == "generator";
    return core.components.size() == 3 && core.components[1].identifier == "ranges" &&
        (name == "subrange" || name.ends_with("_view"));
}

auto known_types::contains_standard_view(const type_id& type) -> bool {
    if (is_standard_view(type) || is_standard_match(type) || is_standard_range_view(type)) return true;
    const auto& core = type.core();
    if (core.kind != type_kind::name || pointer_depth(type) != 0 || core.components.size() != 2 ||
        core.components.front().identifier != "std") {
        return false;
    }
    return std::ranges::any_of(core.components.back().arguments, [](const type_id& argument) {
        return contains_standard_view(argument);
    });
}

auto known_types::is_scalar(const known_type& type) -> bool {
    const auto kind = type.type.core().kind;
    return kind == type_kind::fundamental || kind == type_kind::reference ||
        pointer_depth(type.type) > 0;
}

auto known_types::enumeration(const known_type& type) const -> bool {
    const auto* declared = declared_type(type);
    return declared != nullptr && enumerations_.contains(declared->symbol);
}

auto known_types::view_class(const known_type& type) const -> bool {
    const auto named = unaliased(type.type, scopes_, type.point);
    const auto* declared = declared_type({named, type.point});
    const auto found = declared != nullptr ? types_.find(declared->symbol) : types_.end();
    if (found == types_.end() || !found->second->alias.empty()) return false;
    if (const auto known = view_classes_.find(declared->symbol); known != view_classes_.end()) {
        return known->second;
    }
    // A type that holds itself is not a view.
    view_classes_[declared->symbol] = false;
    const auto& value = *found->second;
    const auto view = [&](const type_id& held, scope_point point) {
        const auto whole = unaliased(held, scopes_, point);
        return pointer_depth(whole) > 0 || is_reference_type(held, scopes_, point) ||
            is_standard_view(whole) || view_class({whole, point});
    };
    const auto data = [](const ir_declaration& member) {
        return member.kind == declaration_kind::object && member.alias.empty();
    };
    const auto result =
        (std::ranges::any_of(value.members, data) || !value.held_types.empty() ||
         !declared->bases.empty()) &&
        std::ranges::all_of(value.members, [&](const ir_declaration& member) {
            return !data(member) || view(member.type, scopes_.inside(member.symbol));
        }) &&
        std::ranges::all_of(value.held_types, [&](const type_id& held) {
            return view(held, scopes_.inside(value.symbol));
        }) &&
        std::ranges::all_of(declared->bases, [&](const type_id& base) {
            return view(base, declared->point());
        });
    view_classes_[declared->symbol] = result;
    return result;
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
                                        scope_point point) const
    -> std::optional<std::vector<std::size_t>> {
    auto arguments = std::vector<const expression*>{};
    // The operands of an operator, `a + b`, `-a` or `a*`.
    if (call.kind == expression_kind::binary || call.kind == expression_kind::prefix ||
        call.kind == expression_kind::postfix) {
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
        // A standard type `std::T<args>`: its namespace `std` holds no
        // function of this program, and its template arguments add theirs.
        // A longer name of `std` may name a type of any namespace, as
        // `std::pointer_traits<P>::element_type` names `P`'s `element_type`.
        if (core.kind == type_kind::name && core.components.size() >= 2 &&
            core.components.front().identifier == "std" && scopes_.lookup("std", at) == nullptr) {
            if (core.components.size() > 2) return false;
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
        const auto type = type_of(text, *argument, point);
        if (!type || !add(add, type->type, type->point)) return std::nullopt;
    }
    return result;
}

auto known_types::unqualified_functions(const expression_text& text, const expression& call,
                                        const std::string& name, scope_point point, bool ufcs) const
    -> call_candidates {
    auto from = point;
    if (const auto* found = ufcs ? scopes_.lookup(name, point) : nullptr; found != nullptr) {
        found = scopes_.resolve(*found);
        if (found != nullptr && finds_only_this_members(*found, ufcs_operands(text.tokens, call), scopes_, point)) {
            from = scopes_.outside_types(point);
        }
    }
    const auto set = scopes_.lookup_overloads(name, from);
    auto candidates = call_candidates{functions_of(set)};
    // A using-declaration or using-directive of Cpp1 code's names, or a
    // member of a base of Cpp1 code, may add functions of Cpp1 code.
    candidates.unseen_function = unseen_overloads(set) ||
        (name.find("::") == std::string::npos &&
         (scopes_.nominates_unseen(name, from) || scopes_.in_unseen_base(name, from)));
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
    if (const auto namespaces = associated_namespaces(text, call, point)) {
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

auto known_types::allocation(const expression_text& text, const expression& call,
                             scope_point point) const -> std::optional<known_type> {
    if (call.kind != expression_kind::call || call.children.empty() ||
        text.tokens[call.op].text != "(") {
        return std::nullopt;
    }
    const auto& callee = call.children.front();
    const auto unqualified = [&](const expression& name) {
        auto at = name.first + (text.tokens[name.first].text == "::" ? 1 : 0);
        return at + 2 < name.last && text.tokens[at].text == "cpp2" &&
                text.tokens[at + 1].text == "::"
            ? at + 2 : name.first;
    };
    // The first token of the type that `name` allocates, or 0.
    const auto allocated = [&](const expression& name) {
        if (name.kind != expression_kind::name) return std::size_t{0};
        const auto at = unqualified(name);
        return name.last >= at + 4 && text.tokens[at].text == "new" &&
                text.tokens[at + 1].text == "<" && text.tokens[name.last - 1].text == ">"
            ? at + 2 : std::size_t{0};
    };
    // The allocator `unique` or `shared` that `object` names, or empty.
    const auto allocator = [&](const expression& object) -> std::string_view {
        if (object.kind != expression_kind::name) return {};
        const auto at = unqualified(object);
        const auto& name = text.tokens[at].text;
        return at + 1 == object.last && (name == "unique" || name == "shared") &&
                (at != object.first || scopes_.lookup(name, point) == nullptr)
            ? std::string_view{name} : std::string_view{};
    };
    auto kind = std::string_view{"unique"};
    const auto* name = &callee;
    if (allocated(callee) == 0) {
        if (callee.kind != expression_kind::member || text.tokens[callee.op].text != "." ||
            allocated(callee.children[1]) == 0) {
            return std::nullopt;
        }
        kind = allocator(callee.children[0]);
        if (kind.empty()) return std::nullopt;
        name = &callee.children[1];
    }
    const auto type = parse_type(text.tokens, allocated(*name), name->last - 1);
    return known_type{parse_type("std::" + std::string{kind} + "_ptr<" + type.text + ">"), point};
}

auto known_types::callee_functions(const expression_text& text, const expression& call,
                                   scope_point point) const -> call_candidates {
    const auto& tokens = text.tokens;
    const auto& callee = call.children.front();
    if (callee.kind == expression_kind::name) {
        const auto name = name_spelling(text, callee);
        // A function expression called where it appears.
        if (const auto found = function_expressions_.find(name);
            found != function_expressions_.end()) {
            return {{found->second}};
        }
        return unqualified_functions(text, call, name, point);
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
    const auto object = type_of(text, callee.children[0], point);
    const auto* type = object ? declared_type(*object) : nullptr;
    // A member of the type takes the call; a data member, such as a
    // `std::function`, may call any function.
    // A call that no member takes, for its number of arguments or a `const`
    // receiver that an `inout this` or `move this` member does not bind, takes
    // a non-member function, as the UFCS call does.
    if (const auto* member = type != nullptr ? scopes_.member(*type, name) : nullptr) {
        auto members = call_candidates{overloads(member), true, false};
        if (members.functions.empty()) return {{}, true, true};
        if (object->type.kind == type_kind::constant) {
            std::erase_if(members.functions, [](const ir_declaration* function) {
                const auto* self = cppfrontier::receiver(*function);
                return self != nullptr && (self->passing == passing_style::inout ||
                                           self->passing == passing_style::move);
            });
        }
        if (!viable(members, call.children.size() - 1, spreads(text, call)).functions.empty()) {
            return members;
        }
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
    for (auto index = std::size_t{0}; type != nullptr && !unseen && index < types.size(); ++index) {
        for (const auto& base : types[index]->bases) {
            const auto* found = declared_type({base, {types[index]->scope, types[index]->ordinal}});
            if (found == nullptr) unseen = true;
            else if (std::ranges::find(types, found) == types.end()) types.push_back(found);
        }
    }
    auto result = unqualified_functions(text, call, name, point, true);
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
    else if (node.kind == expression_kind::postfix) {
        name += tokens[node.op].text;
    }
    else {
        const auto end = node.kind == expression_kind::prefix ? operand.first
                                                              : node.children[1].first;
        for (auto index = node.kind == expression_kind::prefix ? node.first : operand.last;
             index < end; ++index) {
            name += tokens[index].text;
        }
    }
    const auto arguments = node.kind == expression_kind::prefix ||
            node.kind == expression_kind::postfix ? std::size_t{0}
        : node.kind == expression_kind::binary ? std::size_t{1} : node.children.size() - 1;
    const auto object = type_of(text, operand, point);
    const auto* type = object && pointer_depth(object->type) == 0 ? declared_type(*object) : nullptr;
    if (type != nullptr) type = scopes_.aliased(*type);
    // A type of Cpp1 code, or a base of one, may declare the operator, and a
    // Cpp1 line that spells it may declare one that takes the type, but for
    // `()` and `[]`, which are members; `!=` may call `operator==`, and a
    // relation `operator<=>`.
    const auto cpp1_declares = [&](std::string_view op) {
        return cpp1_.operators.contains(op);
    };
    const auto relation = name == "operator<" || name == "operator>" || name == "operator<=" ||
        name == "operator>=";
    const auto cpp1_operator = cpp1_declares(name) ||
        (name == "operator!=" && cpp1_declares("operator==")) ||
        (relation && cpp1_declares("operator<=>"));
    auto result = call_candidates{{}, true, type == nullptr || cpp1_operator};
    auto types = std::vector<const scope_model::entry*>{type};
    for (auto index = std::size_t{0}; !result.unseen_function && index < types.size(); ++index) {
        if (const auto* member = scopes_.member(*types[index], name)) {
            for (const auto* function : overloads(member)) result.functions.push_back(function);
        }
        for (const auto& base : types[index]->bases) {
            const auto* found = declared_type({base, {types[index]->scope, types[index]->ordinal}});
            if (found == nullptr) result.unseen_function = true;
            else if (std::ranges::find(types, found) == types.end()) types.push_back(found);
        }
    }
    if (result.unseen_function) return result;
    // `()` and `[]` are members; another operator may also be a non-member.
    if (node.kind == expression_kind::binary || node.kind == expression_kind::prefix ||
        node.kind == expression_kind::postfix || node.kind == expression_kind::assignment) {
        auto others = unqualified_functions(text, node, name, point);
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

auto invoked_call(const expression_text& text, const expression& call,
                  const scope_model& scopes, scope_point point, bool* applies)
    -> std::optional<expression> {
    if (call.kind != expression_kind::call || call.children.size() < 2 ||
        text.tokens[call.op].text != "(" || call.children.front().kind != expression_kind::name) {
        return std::nullopt;
    }
    const auto& callee = call.children.front();
    const auto type = in_std(parse_type(text.tokens, callee.first, callee.last), scopes, point);
    const auto& names = type.core().components;
    if (type.core().kind != type_kind::name || names.size() != 2 ||
        names[0].identifier != "std" || !names[0].arguments.empty()) {
        return std::nullopt;
    }
    const auto& name = names[1].identifier;
    const auto apply = name == "apply" && call.children.size() == 3;
    if (!apply && name != "invoke" && name != "invoke_r") return std::nullopt;
    if (applies != nullptr) *applies = apply;
    auto result = call;
    result.children.erase(result.children.begin());
    auto function = ungrouped(text.tokens, result.children.front());
    result.children.front() = std::move(function);
    result.first = result.children.front().first;
    return result;
}

auto known_types::callees(const expression_text& text, const expression& call,
                          scope_point point, bool spread) const -> call_candidates {
    // `std::invoke(f, x)` calls `f(x)`, and `std::apply(f, t)` calls `f`.
    auto applies = false;
    if (const auto invoked = invoked_call(text, call, scopes_, point, &applies)) {
        auto found = callees(text, *invoked, point, applies);
        if (!found.functions.empty()) {
            found.invokes = !applies;
            found.applies = applies;
            return found;
        }
    }
    if (call.kind == expression_kind::typed_value) {
        const auto& type = call.children[0];
        const auto& value = call.children[1];
        const auto list = value.kind == expression_kind::group && value.children.size() != 1;
        return constructors({parse_type(text.tokens, type.first, type.last), point},
                            list ? value.children.size() : 1);
    }
    // `v = x` constructs or assigns `v` from `x`; `v += x` calls `operator+=`.
    if (call.kind == expression_kind::assignment && text.tokens[call.op].text == "=") {
        const auto type = type_of(text, call.children[0], point);
        return type ? constructors(*type, 1, true) : call_candidates{};
    }
    if (call.kind == expression_kind::binary || call.kind == expression_kind::prefix ||
        call.kind == expression_kind::subscript || call.kind == expression_kind::assignment ||
        call.kind == expression_kind::postfix) {
        return operator_functions(text, call, point);
    }
    if (call.kind != expression_kind::call || call.children.empty() ||
        text.tokens[call.op].text != "(") {
        return {};
    }
    const auto& callee = call.children.front();
    if (const auto pointer = allocation(text, call, point)) {
        return constructors({pointer->type.core().components.back().arguments.front(), point},
                            call.children.size() - 1);
    }
    if (callee.kind == expression_kind::name) {
        const auto* found = this->found(text, callee.first, name_spelling(text, callee), point);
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
    auto found = callee_functions(text, call, point);
    found.cpp1_named = !found.functions.empty() &&
        found.functions.front()->scope != declaration_scope::type_scope &&
        cpp1_.holds(found.functions.front()->name);
    found.unseen_function = found.unseen_function || found.cpp1_named;
    return viable(found, call.children.size() - 1, spread || spreads(text, call));
}

}
