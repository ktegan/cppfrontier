#include "member_initialization.hpp"

#include "../diagnostic_codes.hpp"
#include "../generated_members.hpp"
#include "../interpolation.hpp"
#include "../ir_walk.hpp"
#include "../mentions.hpp"
#include "../metafunction_names.hpp"
#include "../name_spelling.hpp"
#include "special_members.hpp"
#include "type_lookup.hpp"
#include "value_set.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>

namespace cppfrontier::reflection_detail {

namespace {

// The codes that this file reports in several places.
constexpr auto member_not_initialized_code = "member-not-initialized";
constexpr auto recursive_assignment_code = "recursive-assignment";

// A constructor that initializes the bases and data members.
auto initializes_members(const ir_declaration& function) -> bool {
    return is_constructor(function) &&
        function.special_member != ir_declaration::special_member_kind::deleted_copy_constructor;
}

// The base set by a leading `Base = value;` or `this.Base = value;` statement, or nullopt.
// The base initialized by a leading `Base = value;` statement, or nullopt.
auto base_initializer(const statement& statement, const std::string& base_type)
    -> std::optional<std::string> {
    if (statement.kind != statement_kind::expression) return std::nullopt;
    const auto& source = statement.as<statement::expression_form>().text.source();
    auto equals = source.find('=');
    while (equals != std::string::npos &&
           ((equals > 0 && std::string_view{"<>!="}.find(source[equals - 1]) !=
                std::string_view::npos) ||
            (equals + 1 < source.size() && source[equals + 1] == '='))) {
        equals = source.find('=', equals + 2);
    }
    if (equals == std::string::npos) return std::nullopt;
    const auto without_spaces = [](std::string_view text) {
        auto result = std::string{};
        for (const auto character : text) {
            if (!std::isspace(static_cast<unsigned char>(character))) result += character;
        }
        return result;
    };
    // The target is read from the tokens, which spell an escaped name as the name.
    auto target = std::string{};
    for (const auto& value : statement.as<statement::expression_form>().text.tree().tokens) {
        if (value.text == "=") break;
        target += value.text;
    }
    drop_prefix(target, "this.");
    if (target != without_spaces(base_type)) return std::nullopt;
    auto value = source.substr(std::min(source.find_first_not_of(" \t\n", equals + 1), source.size()));
    while (!value.empty() && (std::isspace(static_cast<unsigned char>(value.back())) ||
                              value.back() == ';')) {
        value.pop_back();
    }
    return value;
}

// The value of a leading `name = value;` or `this.name = value;` statement, or nullopt.
auto member_initializer(const statement& statement, std::string_view name)
    -> std::optional<std::string> {
    if (statement.kind != statement_kind::expression) return std::nullopt;
    const auto& text = statement.as<statement::expression_form>().text;
    const auto& tokens = text.tree().tokens;
    const auto offset = tokens.size() > 2 && tokens[0].text == "this" && tokens[1].text == "."
        ? std::size_t{2} : std::size_t{0};
    if (tokens.size() < offset + 3 || tokens[offset].text != name ||
        tokens[offset + 1].text != "=") {
        return std::nullopt;
    }
    auto value = std::string_view{text.source()}.substr(text.source().find('=') + 1);
    while (!value.empty() && (std::isspace(static_cast<unsigned char>(value.front())))) {
        value.remove_prefix(1);
    }
    while (!value.empty() && (std::isspace(static_cast<unsigned char>(value.back())) ||
                              value.back() == ';')) {
        value.remove_suffix(1);
    }
    return std::string{value};
}

// Whether `statement` is `name = v;`, `name += v;`, `name++;` or `name--;`.
auto changes_name(const statement& statement, std::string_view name) -> bool {
    if (statement.kind != statement_kind::expression) return false;
    const auto& tree = statement.as<statement::expression_form>().text.tree();
    if (tree.root.children.empty()) return false;
    const auto& node = tree.root.children.front();
    const auto step = node.kind == expression_kind::postfix &&
        (tree.tokens[node.op].text == "++" || tree.tokens[node.op].text == "--");
    if (node.kind != expression_kind::assignment && !step) return false;
    const auto& target = node.children.front();
    return target.kind == expression_kind::name && target.last == target.first + 1 && tree.tokens[target.first].text == name;
}

// Whether an initializer is `()` or `{}`, which evaluates no value.
auto is_empty_list(const parsed_expression& value) -> bool {
    const auto& tokens = value.tree().tokens;
    return tokens.size() == 2 && ((tokens[0].text == "(" && tokens[1].text == ")") ||
                                  (tokens[0].text == "{" && tokens[1].text == "}"));
}

// Reports `this = p;` in a constructor from which the assignment `function`
// is generated, `p` being its parameter, which in that assignment calls itself.
auto check_recursive_assignment(const ir_declaration& type, const ir_declaration& function,
                                std::vector<diagnostic>& diagnostics) -> void {
    if (!function.is_generated || !function.function_statements ||
        function.parameters.size() != 2) {
        return;
    }
    const auto from = generated_from(type, function);
    if (from == type.members.end() || !is_constructor(*from)) return;
    ir_detail::visit_statements(function.function_statements->statements,
        [&](const statement& value) {
            if (value.kind != statement_kind::expression) return;
            const auto& tree = value.as<statement::expression_form>().text.tree();
            const auto is_name = [&](const expression& operand, std::string_view name) {
                const auto& found = ungrouped(tree.tokens, operand);
                return found.kind == expression_kind::name && found.last == found.first + 1 &&
                    tree.tokens[found.first].text == name;
            };
            if (tree.root.children.size() != 1) return;
            const auto& node = tree.root.children.front();
            if (node.kind != expression_kind::assignment || tree.tokens[node.op].text != "=" ||
                node.children.size() != 2 || !is_name(node.children[0], "this") ||
                !is_name(node.children[1], function.parameters[1].name)) {
                return;
            }
            // The copy and move assignments share the statement.
            if (std::ranges::any_of(diagnostics, [&](const diagnostic& earlier) {
                    return earlier.code == recursive_assignment_code &&
                        earlier.span.begin.line == value.span.begin.line &&
                        earlier.span.begin.column == value.span.begin.column;
                })) {
                return;
            }
            diagnostics.push_back({recursive_assignment_code, diagnostic_severity::error, value.span,
                "the assignment generated from this constructor would call itself here - "
                "assign the members, or write the assignment"});
        });
}

// A generated assignment `function` of `type` that sets a `const` or
// reference data member, or that copies one of a Cpp2 type without a copy
// assignment, which Cpp1 cannot assign, is reported at the member,
// once for each member, with how to do without the assignment where Cpp2 has a way.
// A written assignment is reported for a member it sets by default, from
// `that` or the member's default initializer.
auto check_generated_assignment(const ir_program& program, const alias_names& aliases,
                                const ir_declaration& type, const ir_declaration& function,
                                std::set<const ir_declaration*>& reported,
                                std::vector<diagnostic>& diagnostics) -> void {
    const auto from = generated_from(type, function);
    for (const auto& initializer : function.that_assignments) {
        if (initializer.is_base || (!function.is_generated && initializer.source)) continue;
        const auto object = std::find_if(type.members.begin(), type.members.end(),
            [&](const ir_declaration& member) {
                return is_data_member(member) && member.name == initializer.member;
            });
        if (object == type.members.end()) continue;
        auto kind = std::string{unassignable_kind(program, aliases, type, *object)};
        // Whether the member's type has a copy constructor, which
        // `@copy_constructible` would call.
        auto copy_constructible = true;
        // A copy from `that` copy-assigns the member.
        const auto* that = that_parameter(function);
        if (kind.empty() && that != nullptr && that->passing == passing_style::in &&
            initializer.value.starts_with("that.")) {
            const auto path = declaration_path(program.declarations, type);
            const auto* parent = path.size() < 2 ? nullptr : path[path.size() - 2];
            const auto* found = find_type_declaration(program, type, parent, object->type);
            if (found != nullptr && found != &type &&
                has_no_assignment(program, aliases, *found)) {
                kind = "of type '" + object->type.text + "', which has no copy assignment";
                using special = ir_declaration::special_member_kind;
                copy_constructible = !has_metafunction(*found, metafunction_name::polymorphic_base) &&
                    (has_metafunction(*found, metafunction_name::copy_constructible) ||
                     declares_from_that(*found, special::copy_constructor, passing_style::out,
                                        passing_style::in) ||
                     !(declares_from_that(*found, special::move_constructor, passing_style::out,
                                          passing_style::move) ||
                       declares_from_that(*found, special::move_assignment,
                                          passing_style::inout, passing_style::move)));
            }
        }
        // A member a metafunction already reported, as a `const` union
        // alternative, is reported once.
        const auto reported_at_member = std::ranges::any_of(diagnostics,
            [&](const diagnostic& earlier) {
                return earlier.span.begin.line == object->span.begin.line &&
                    earlier.span.begin.column == object->span.begin.column;
            });
        if (kind.empty() || reported_at_member || !reported.insert(&*object).second) continue;
        const auto name = "'" + object->name + "'";
        auto origin = std::string{};
        auto hint = std::string{" - write the functions explicitly"};
        if (!function.generated_by.empty() ||
            (from != type.members.end() && !from->generated_by.empty())) {
            const auto& metafunction = !function.generated_by.empty() ? function.generated_by
                                                                      : from->generated_by;
            origin = " that @" + metafunction + " generates";
            hint = metafunction == metafunction_name::linear
                ? " - write that assignment, which may leave " + name + " as it is with '" +
                    object->name + " = _;'"
                : copy_constructible
                ? " - @copy_constructible generates the copy and move constructors without "
                  "the assignments"
                : " - '" + object->type.text + "' has no copy constructor either, so a "
                  "type holding it cannot be copied";
        }
        else if (!function.is_generated) {
            origin = " at " + std::to_string(function.span.begin.line) + ":" +
                std::to_string(function.span.begin.column) + ", which sets it from " +
                (initializer.value.starts_with("that.") ? "'that'," : "its default initializer,");
            hint = " - leave it as it is with '" + object->name + " = _;' in that operator=";
        }
        else if (from != type.members.end()) {
            const auto position = std::to_string(from->span.begin.line) + ":" +
                std::to_string(from->span.begin.column);
            origin = " generated from the operator= at " + position;
            if (is_assignment(*from)) {
                hint = " - leave it as it is with '" + object->name + " = _;' in that operator=";
            }
            else {
                hint = " - write 'operator=: (out this, move that) = { }' too, so that no "
                       "assignment is generated";
            }
        }
        diagnostics.push_back({generated_assignment_member_code, diagnostic_severity::error,
            object->span,
            name + " is " + std::string{kind} + ", so the '" + assignment_signature(function) +
                "'" + origin + (kind == "a reference" ? " cannot rebind it" : " cannot assign it") +
                hint});
    }
}

// The mentions of `that` in a function: the data members read as `that.name`,
// and whether `that` is also used otherwise. The captures of the function
// expressions in `expressions` are mentions where they appear.
struct that_mentions final {
    const std::vector<function_expression>& expressions;
    // How often each `that.member` is mentioned.
    std::map<std::string, int, std::less<>> members;
    bool whole = false;
    // The `Base = that;` statements, which read only the base.
    std::set<statement_id> skipped;
};

auto add_that_mentions(const expression_text& parsed, that_mentions& output) -> void {
    const auto& tokens = parsed.tokens;
    const auto text = [&](std::size_t index) {
        return index < tokens.size() ? std::string_view{tokens[index].text} : std::string_view{};
    };
    for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
        if (tokens[index].kind == expression_token_kind::string) {
            for (const auto& expression : interpolated_expressions(tokens[index].text)) {
                add_that_mentions(parse_expression_text(expression, parsed.grammar), output);
            }
            continue;
        }
        if (is_function_expression_name(text(index))) {
            const auto* found = find_function_expression(output.expressions, text(index));
            if (found == nullptr) continue;
            for (const auto& capture : found->captures) {
                add_that_mentions(capture.expression.tree(), output);
            }
            continue;
        }
        const auto previous = index > 0 ? text(index - 1) : std::string_view{};
        if (text(index) != "that" || previous == "." || previous == "::" || previous == "->") {
            continue;
        }
        if (text(index + 1) == "." && index + 2 < tokens.size() &&
            tokens[index + 2].kind == expression_token_kind::identifier && text(index + 3) != "(") {
            ++output.members[std::string{text(index + 2)}];
        }
        else {
            output.whole = true;
        }
    }
}

auto add_that_mentions(const statement_list& statements, that_mentions& output) -> void {
    ir_detail::visit_statements(statements, [&](const statement& value) {
        if (output.skipped.contains(value.id)) return;
        std::visit([&](const auto& form) {
            using form_type = std::remove_cvref_t<decltype(form)>;
            if constexpr (std::is_same_v<form_type, statement::expression_form> ||
                          std::is_same_v<form_type, statement::declaration_form>) {
                add_that_mentions(form.text.tree(), output);
            }
            else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
                add_that_mentions(form.initializer.tree(), output);
            }
            else if constexpr (std::is_same_v<form_type, statement::block_form>) {
                for (const auto& parameter : form.parameters) {
                    add_that_mentions(parameter.initializer.tree(), output);
                }
            }
            else if constexpr (std::is_same_v<form_type, statement::if_form>) {
                add_that_mentions(form.condition.tree(), output);
            }
            else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
                add_that_mentions(form.condition.tree(), output);
                add_that_mentions(form.next.tree(), output);
            }
            else if constexpr (std::is_same_v<form_type, statement::contract_form>) {
                add_that_mentions(form.group.tree(), output);
                add_that_mentions(form.condition.tree(), output);
                add_that_mentions(form.message.tree(), output);
                for (const auto& flag : form.flags) add_that_mentions(flag.tree(), output);
            }
        }, value.form);
    });
}

// The member `m` of a statement `x = that.m;`, or empty.
auto member_of_that_assigned(const statement& value) -> std::string_view {
    if (value.kind != statement_kind::expression) return {};
    const auto& tree = value.as<statement::expression_form>().text.tree();
    const auto* whole = whole_expression(tree);
    if (whole == nullptr || whole->kind != expression_kind::assignment || tree.tokens[whole->op].text != "=" ||
        whole->children.size() != 2) {
        return {};
    }
    const auto& read = whole->children.back();
    return read.kind == expression_kind::member && tree.tokens[read.op].text == "." && is_single_name(read.children[0]) &&
            is_single_name(read.children[1]) && tree.tokens[read.first].text == "that"
        ? std::string_view(tree.tokens[read.children[1].first].text) : std::string_view{};
}

}

auto assignment_signature(const ir_declaration& function) -> std::string {
    auto result = std::string{"operator=: ("};
    for (const auto& parameter : function.parameters) {
        if (result.back() != '(') result += ", ";
        switch (parameter.passing) {
        case passing_style::in: break;
        case passing_style::in_ref: result += "in_ref "; break;
        case passing_style::copy: result += "copy "; break;
        case passing_style::inout: result += "inout "; break;
        case passing_style::out: result += "out "; break;
        case passing_style::move: result += "move "; break;
        case passing_style::forward: result += "forward "; break;
        }
        result += parameter.name;
        if (parameter.name != "this" && parameter.name != "that") result += ": " + parameter.type.text;
    }
    return result + ")";
}

auto generated_from(const ir_declaration& type, const ir_declaration& function)
    -> std::vector<ir_declaration>::const_iterator {
    return std::find_if(type.members.begin(), type.members.end(),
        [&](const ir_declaration& member) {
            return &member != &function && member.kind == declaration_kind::function &&
                (!member.is_generated || !member.generated_by.empty()) &&
                member.span.begin.line == function.span.begin.line &&
                member.span.begin.column == function.span.begin.column &&
                (is_constructor(member) || is_assignment(member));
        });
}

auto apply_member_initialization(const ir_program& program, const alias_names& aliases,
                                 ir_declaration& type, std::vector<diagnostic>& diagnostics)
    -> void {
    // The default initializers diagnosed for each function position, which a
    // constructor and the assignment generated from it share.
    auto hidden =
        std::set<std::pair<const ir_declaration*, std::pair<std::uint32_t, std::uint32_t>>>{};
    auto objects = std::vector<const ir_declaration*>{};
    for (const auto& member : type.members) {
        if (is_instance_object(member)) objects.push_back(&member);
    }
    // A constructor inherited by `using B::operator=;` or `using B::B;` sets
    // only the bases, so each data member needs a default initializer.
    const auto inherits = std::ranges::find_if(type.members, inherits_constructors);
    if (inherits != type.members.end()) {
        for (const auto* object : objects) {
            if (is_base_member(*object) || !object->body.empty() || object->is_generated ||
                !object->generated_by.empty()) {
                continue;
            }
            diagnostics.push_back({member_not_initialized_code, diagnostic_severity::error,
                object->span,
                "'" + (object->name == anonymous_object_name(object->span.begin)
                           ? std::string{"_"} : object->name) +
                    "' needs a default initializer, since 'using " + inherits->using_name +
                    ";' inherits constructors that do not initialize it"});
        }
    }
    auto unassignable_reported = std::set<const ir_declaration*>{};
    for (auto& function : type.members) {
        if (function.kind != declaration_kind::function || !function.cpp1_body.empty()) {
            continue;
        }
        const auto has_that = that_parameter(function) != nullptr;
        const auto is_assignment = cppfrontier::is_assignment(function);
        // A constructor, and the assignment generated from one, set a member
        // that `member = _;` skips from its default initializer.
        const auto skip_takes_default = !is_assignment || (function.is_generated && [&] {
            const auto from = generated_from(type, function);
            return from != type.members.end() && is_constructor(*from);
        }());
        if (!is_assignment && !initializes_members(function)) continue;
        // An expression body is a single statement.
        if (!function.function_statements && !function.body.empty()) {
            auto body = std::make_shared<function_body>();
            auto& statement = body->statements.emplace_back(
                std::make_unique<cppfrontier::statement>(statement_kind::expression));
            statement->span = function.span;
            statement->as<statement::expression_form>().text = std::move(function.body);
            function.function_statements = std::move(body);
            function.body = {};
        }
        const auto* statements = function.function_statements
            ? &function.function_statements->statements : nullptr;
        auto& target = is_assignment ? function.that_assignments : function.member_initializers;
        auto initializers = std::vector<ir_declaration::member_initializer>{};
        auto next = std::size_t{0};
        // A constructor's preconditions precede the first value it initializes
        // a member with, its declared initializer included.
        const auto checks_preconditions = std::any_of(function.contracts.begin(),
            function.contracts.end(), [](const function_contract& contract) {
                return !contract.is_post && !contract.is_unevaluated();
            });
        // Leading `out` parameter initializations are kept with the next member's.
        const auto out_initialization = [&]() -> const statement* {
            if (statements == nullptr || next >= statements->size()) return nullptr;
            const auto& candidate = *(*statements)[next];
            for (const auto& parameter : function.parameters) {
                if (parameter.passing == passing_style::out && parameter.name != "this" &&
                    member_initializer(candidate, parameter.name)) {
                    return &candidate;
                }
            }
            return nullptr;
        };
        // A default initializer that the function evaluates is diagnosed when a
        // parameter or template parameter of it hides a name that the
        // initializer uses, other than after `.`, `..` or `::` or one it declares.
        const auto check_hidden = [&](const ir_declaration& object) {
            const auto& tokens = object.body.tree().tokens;
            auto declared = std::unordered_set<std::string_view>{};
            for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
                if (tokens[index + 1].text == ":") declared.insert(tokens[index].text);
            }
            for (std::size_t index = 0; index < tokens.size(); ++index) {
                const auto& name = tokens[index].text;
                if (declared.contains(name) ||
                    (index > 0 && (tokens[index - 1].text == "." ||
                                   tokens[index - 1].text == ".." ||
                                   tokens[index - 1].text == "::"))) {
                    continue;
                }
                const auto hides = [&](const auto& parameter) {
                    return parameter.name == name && name != "this" && name != "that";
                };
                if (std::ranges::any_of(function.parameters, hides) ||
                    std::ranges::any_of(function.template_parameters, hides)) {
                    if (!hidden.insert({&object, {function.span.begin.line,
                                                  function.span.begin.column}}).second) {
                        return;
                    }
                    const auto& member = is_base_member(object) ? object.type.text : object.name;
                    diagnostics.push_back({"parameter-hides-default", diagnostic_severity::error,
                        object.span,
                        "the default initializer of '" + member + "' names '" + name +
                        "', which a parameter of the operator= at " +
                        std::to_string(function.span.begin.line) + ":" +
                        std::to_string(function.span.begin.column) +
                        " that sets it from this initializer hides - rename the parameter"});
                    return;
                }
            }
        };
        auto set_members = std::unordered_set<std::string_view>{};
        for (const auto& set : target) set_members.insert(set.member);
        for (const auto* object : objects) {
            if (set_members.contains(object->name)) continue;
            while (const auto* statement = out_initialization()) {
                initializers.push_back({{}, {}, false, statement->id});
                ++next;
            }
            // An assignment sets a helper-held member directly through its using-declaration.
            const auto is_helper = !object->base_helper.empty();
            const auto as_base = is_base_member(*object) || (is_helper && !is_assignment);
            const auto* statement = statements != nullptr && next < statements->size()
                ? (*statements)[next].get() : nullptr;
            const auto value = statement == nullptr ? std::nullopt
                : is_base_member(*object) ? base_initializer(*statement, object->type.text)
                : member_initializer(*statement, object->name);
            const auto takes_default = value && *value == "_" && skip_takes_default;
            if (takes_default) ++next;
            if (takes_default && object->body.empty()) {
                if (!function.is_generated && !object->is_generated) {
                    const auto& base_or_name =
                        is_base_member(*object) ? object->type.text : object->name;
                    diagnostics.push_back({
                        member_not_initialized_code, diagnostic_severity::error, statement->span,
                        "in operator=, '" + base_or_name + " = _;' leaves '" + base_or_name +
                        "' uninitialized, since it does not have a default initializer - only "
                        "an assignment ('inout this') may skip setting a member"});
                }
            }
            else if (value && !takes_default) {
                ++next;
                if (*value != "_") {
                    initializers.push_back({as_base ? base_type(*object) : object->name,
                                            *value, as_base, statement->id, false,
                                            is_base_member(*object) ? type_id{} : object->type});
                }
            }
            else if (has_that && !takes_default) {
                initializers.push_back(as_base
                    ? ir_declaration::member_initializer{base_type(*object), "that", true}
                    : ir_declaration::member_initializer{
                          object->name, "that." + cpp1_identifier(object->name), false, {},
                          false, object->type});
            }
            else if (!object->body.empty()) {
                const auto begin = object->body.position_of(0);
                const auto line = begin && begin->column < generated_column ? begin->line : 0;
                if (is_assignment) {
                    // A data member a metafunction generated, such as a
                    // union's storage, is left to the functions it generated.
                    // A member keeps its type, which a list or a grouped value
                    // initializes.
                    const auto& value = object->body.source();
                    if (object->generated_by.empty()) {
                        check_hidden(*object);
                        initializers.push_back(is_base_member(*object)
                            ? ir_declaration::member_initializer{object->type.text, value, true,
                                                                 {}, false, {}, line}
                            : ir_declaration::member_initializer{object->name, value, false, {},
                                                                 false, object->type, line});
                    }
                }
                else if (is_base_member(*object)) {
                    check_hidden(*object);
                    initializers.push_back({object->type.text, object->body.source(), true, {},
                                            false, {}, line});
                }
                else if (is_helper) {
                    check_hidden(*object);
                    initializers.push_back({object->base_helper, object->body.source(), true, {},
                                            false, object->type, line});
                }
                else if (checks_preconditions && !is_empty_list(object->body)) {
                    check_hidden(*object);
                    initializers.push_back({object->name, object->body.source(), false, {},
                                            false, object->type, line});
                }
            }
            else if (statements != nullptr && !function.is_generated && !object->is_generated) {
                // A base is initialized by its type name; a metafunction
                // initializes the members it generates.
                const auto& base_or_name =
                    is_base_member(*object) ? object->type.text : object->name;
                const auto position = std::to_string(object->span.begin.line) + ":" +
                    std::to_string(object->span.begin.column);
                // The statement here may set a member declared earlier, too late.
                auto late = std::string{};
                for (const auto* earlier : objects) {
                    if (earlier == object) break;
                    const auto& earlier_name =
                        is_base_member(*earlier) ? earlier->type.text : earlier->name;
                    if (statement != nullptr &&
                        (is_base_member(*earlier) ? base_initializer(*statement, earlier_name)
                                                  : member_initializer(*statement, earlier_name))) {
                        late = " - '" + earlier_name + " = ...' comes too late, since the "
                            "statements that begin the body set the members in declaration order";
                    }
                }
                // A generated default constructor is reported at the member.
                const auto defaulted = function.special_member ==
                    ir_declaration::special_member_kind::defaulted_default_constructor;
                diagnostics.push_back({
                    member_not_initialized_code, diagnostic_severity::error,
                    statement != nullptr ? statement->span : defaulted ? object->span
                                                                      : function.span,
                    defaulted
                        ? "a value type's generated default constructor cannot initialize '" +
                            (object->name == anonymous_object_name(object->span.begin)
                                 ? "_' at " + position : base_or_name + "'") +
                            " - give it a default initializer, or write a default "
                            "constructor 'operator=: (out this)'"
                    : object->name == anonymous_object_name(object->span.begin)
                        ? "in operator=, the type scope object '_' at " + position +
                            " needs a default initializer, since no statement can name it"
                        : "in operator=, expected '" + base_or_name + " = ...' initialization "
                          "statement (because " +
                          (is_base_member(*object) ? "base '" : "type scope object '") +
                          base_or_name + "' does not have a default initializer)" + late});
            }
        }
        const auto initialized = next;
        // A base is set, and a member skipped, only by a leading statement, in
        // declaration order, not by a later one or one in a nested block.
        const auto check_late = [&](const statement& statement) {
            for (const auto* object : objects) {
                const auto late = is_base_member(*object)
                    ? base_initializer(statement, object->type.text).has_value()
                    : member_initializer(statement, object->name) == "_";
                if (late) {
                    diagnostics.push_back({"base-initialization-order",
                        diagnostic_severity::error, statement.span,
                        "in operator=, '" + (is_base_member(*object)
                            ? object->type.text + " = ..." : object->name + " = _;") +
                        "' must be among the statements that begin the body, which set the "
                        "bases and data members in declaration order"});
                }
            }
        };
        // `x = v;` there sets the parameter `x`, where at the beginning it sets the member.
        const auto check_later = [&](const statement& statement) {
            check_late(statement);
            for (const auto* object : objects) {
                if (is_base_member(*object)) continue;
                const auto hides = std::ranges::any_of(function.parameters, [&](const auto& parameter) {
                    return parameter.name == object->name &&
                        (parameter.passing == passing_style::copy || parameter.passing == passing_style::move);
                });
                if (!hides || !changes_name(statement, object->name)) continue;
                const auto name = "'" + object->name + "'";
                diagnostics.push_back({"parameter-hides-member", diagnostic_severity::error, statement.span,
                    name + " is the parameter here, not the member, which only the statements that begin the "
                    "body set by that name - write 'this." + object->name + "' for the member, or rename the parameter"});
            }
        };
        for (auto index = std::size_t{0}; statements != nullptr && !function.is_generated &&
                 index < statements->size(); ++index) {
            const auto& statement = *(*statements)[index];
            if (index >= initialized) check_later(statement);
            for_each_nested_list(statement, [&](const auto& nested) {
                ir_detail::visit_statements(nested, check_later);
            });
        }
        function.initializer_statements = initialized;
        target.insert(target.begin(), initializers.begin(), initializers.end());
        if (is_assignment) {
            check_generated_assignment(program, aliases, type, function, unassignable_reported,
                                       diagnostics);
            check_recursive_assignment(type, function, diagnostics);
        }
    }
}

auto apply_moves_from_that(const ir_program& program, ir_declaration& type) -> void {
    auto own_members = std::set<std::string, std::less<>>{};
    for (const auto& member : type.members) {
        if (is_data_member(member)) own_members.insert(member.name);
    }
    for (auto& function : type.members) {
        const auto* that = function.kind == declaration_kind::function
            ? that_parameter(function) : nullptr;
        if (that == nullptr || that->passing != passing_style::move) continue;
        auto mentions = that_mentions{program.function_expressions};
        const auto base_from_that = [&](const ir_declaration::member_initializer& initializer) {
            return initializer.is_base && initializer.value == "that" &&
                (function.is_generated || !initializer.source);
        };
        for (const auto* list : {&function.member_initializers, &function.that_assignments}) {
            for (const auto& initializer : *list) {
                if (initializer.source && base_from_that(initializer)) {
                    mentions.skipped.insert(*initializer.source);
                }
            }
        }
        if (function.function_statements) {
            add_that_mentions(function.function_statements->statements, mentions);
        }
        for (const auto& contract : function.contracts) {
            add_that_mentions(contract.group.tree(), mentions);
            add_that_mentions(contract.condition.tree(), mentions);
            add_that_mentions(contract.message.tree(), mentions);
            for (const auto& flag : contract.flags) add_that_mentions(flag.tree(), mentions);
            // A constructor takes its postcondition captures after its member initializers.
            if (is_constructor(function)) {
                for (const auto& capture : contract.captures) {
                    add_that_mentions(capture.expression.tree(), mentions);
                }
            }
        }
        if (mentions.whole) continue;
        const auto reads_only_own_members = std::all_of(mentions.members.begin(),
            mentions.members.end(), [&](const auto& read) { return own_members.contains(read.first); });
        if (function.is_generated && function.function_statements) {
            const auto initializer_reads = [&](std::string_view name) {
                const auto value = "that." + cpp1_identifier(name);
                return std::ranges::any_of(std::array{&function.member_initializers, &function.that_assignments},
                    [&](const auto* list) {
                        return std::ranges::any_of(*list, [&](const auto& initializer) {
                            return !initializer.source && initializer.value == value;
                        });
                    });
            };
            for (const auto& statement : function.function_statements->statements) {
                const auto name = member_of_that_assigned(*statement);
                const auto found = mentions.members.find(name);
                if (found != mentions.members.end() && found->second == 1 && own_members.contains(name) &&
                    !initializer_reads(name)) {
                    function.that_moves.insert(statement->id);
                }
            }
        }
        for (auto* list : {&function.member_initializers, &function.that_assignments}) {
            for (auto& initializer : *list) {
                if (initializer.source && !base_from_that(initializer)) continue;
                if (base_from_that(initializer)) {
                    // A data member held in a helper base is read by its own name.
                    const auto helper = std::find_if(type.members.begin(), type.members.end(),
                        [&](const auto& member) {
                            return !member.base_helper.empty() &&
                                member.base_helper == initializer.member;
                        });
                    initializer.move_that = helper != type.members.end()
                        ? !mentions.members.contains(helper->name) : reads_only_own_members;
                }
                else if (!initializer.is_base && !mentions.members.contains(initializer.member) &&
                         initializer.value == "that." + cpp1_identifier(initializer.member)) {
                    initializer.value = "cpp2::move(that)." + cpp1_identifier(initializer.member);
                }
            }
        }
    }
}

}
