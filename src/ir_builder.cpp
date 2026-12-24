#include <cppfrontier/pipeline.hpp>

#include <algorithm>
#include <cctype>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <unordered_set>
#include <utility>

#include "ir_walk.hpp"
#include "regex_metafunction.hpp"

namespace cppfrontier {

namespace {

auto has_valid_main_parameters(const std::vector<parameter>& parameters) -> bool {
    if (parameters.empty()) return true;
    if (parameters.size() != 1) return false;
    return is_main_args_parameter(parameters.front());
}

// common.md "main": a `void` `main` has no `return` statement. Another return
// type, like a template `main`, is left to the Cpp1 compiler.
auto check_main(const ir_declaration& main, std::vector<diagnostic>& diagnostics) -> void {
    const auto form = return_form_of(main);
    const auto is_void = form == return_form::implicit_void ||
        form == return_form::implicit_deduced ||
        (form == return_form::declared && main.type.is_void());
    if (!is_void || !main.function_statements) return;
    ir_detail::visit_statements(main.function_statements->statements, [&](const statement& value) {
        if (value.kind == statement_kind::return_statement) {
            diagnostics.push_back({"void-main-return", diagnostic_severity::error, value.span,
                                   "a 'void' 'main' cannot have a 'return' statement - "
                                   "declare 'main: () -> int' to return a value"});
        }
    });
}

auto build_statement(const statement& input, ir_program& program, symbol_id parent)
    -> std::unique_ptr<statement>;

auto build_statements(const std::vector<std::unique_ptr<statement>>& input, ir_program& program,
                      symbol_id parent) -> std::vector<std::unique_ptr<statement>> {
    auto output = std::vector<std::unique_ptr<statement>>{};
    output.reserve(input.size());
    for (const auto& value : input) {
        output.push_back(build_statement(*value, program, parent));
    }
    return output;
}

auto build_statement(const statement& input, ir_program& program, symbol_id parent)
    -> std::unique_ptr<statement> {
    auto output = std::make_unique<statement>(input.kind);
    output->span = input.span;
    output->is_failure = input.is_failure;
    auto scope = parent;
    if (input.kind == statement_kind::block || input.kind == statement_kind::try_statement ||
        input.kind == statement_kind::defer_statement ||
        input.kind == statement_kind::unsafe_block) {
        output->symbol = add_symbol(program, {
            invalid_symbol, {}, declaration_kind::object, parent, 0, {}, input.span});
        scope = output->symbol;
    }
    const auto add_bindings = [&](std::vector<statement::binding>& bindings) {
        for (auto& binding : bindings) {
            if (binding.name == "_") continue;
            binding.symbol = add_symbol(program, {
                invalid_symbol, binding.name, declaration_kind::object, scope, 0,
                parse_type("auto"), binding.span});
        }
    };
    const auto add_parameter = [&](const parameter& value) {
        if (value.name.empty() || value.name == "_") return;
        static_cast<void>(add_symbol(program, {
            invalid_symbol, value.name, declaration_kind::object, scope, 0, value.type,
            value.name_span}));
    };
    std::visit([&](const auto& form) {
        using form_type = std::remove_cvref_t<decltype(form)>;
        auto& copy = output->as<form_type>();
        if constexpr (std::is_same_v<form_type, statement::block_form>) {
            copy.parameters = form.parameters;
            for (const auto& parameter : form.parameters) add_parameter(parameter.value);
            copy.body = build_statements(form.body, program, scope);
            copy.handlers.reserve(form.handlers.size());
            for (const auto& handler : form.handlers) {
                add_parameter(handler.caught);
                copy.handlers.push_back(statement::handler{
                    handler.caught, build_statements(handler.body, program, scope)});
            }
        }
        else if constexpr (std::is_same_v<form_type, statement::if_form>) {
            copy.condition = form.condition;
            copy.bindings = form.bindings;
            add_bindings(copy.bindings);
            copy.body = build_statements(form.body, program, scope);
            copy.else_body = build_statements(form.else_body, program, scope);
            copy.has_else = form.has_else;
            copy.is_else_if = form.is_else_if;
            copy.is_constexpr = form.is_constexpr;
        }
        else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
            copy.label = form.label;
            copy.label_instance = form.label_instance;
            copy.needs_labels = form.needs_labels;
            copy.condition = form.condition;
            copy.next = form.next;
            copy.range_parameter = form.range_parameter;
            if (form.range_parameter) add_parameter(*form.range_parameter);
            copy.bindings = form.bindings;
            add_bindings(copy.bindings);
            copy.body = build_statements(form.body, program, scope);
        }
        else if constexpr (std::is_same_v<form_type, statement::declaration_form>) {
            copy.text = form.text;
            copy.declaration = form.declaration;
            copy.else_body = build_statements(form.else_body, program, scope);
            copy.else_keyword = form.else_keyword;
            copy.is_let_else = form.is_let_else;
        }
        else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
            copy.bindings = form.bindings;
            copy.initializer = form.initializer;
            copy.else_body = build_statements(form.else_body, program, scope);
            copy.else_keyword = form.else_keyword;
            copy.is_let_else = form.is_let_else;
        }
        else {
            copy = form;
        }
    }, input.form);
    if (output->is<statement::declaration_form>()) {
        if (auto& declaration = output->as<statement::declaration_form>().declaration) {
            declaration->symbol = add_symbol(program, {
                invalid_symbol, declaration->name, declaration->kind, scope, 0,
                declaration->type, input.span});
            output->symbol = declaration->symbol;
        }
    }
    else if (auto* form = std::get_if<statement::destructuring_form>(&output->form)) {
        add_bindings(form->bindings);
    }
    return output;
}

// Whether the type alias `alias` names a type that depends on `names`.
auto is_dependent_alias(std::string_view alias, const std::vector<std::string>& names) -> bool {
    if (alias.empty()) return false;
    const auto type = parse_type(alias);
    return mentions_decltype(type) || std::any_of(names.begin(), names.end(),
        [&](const std::string& name) { return mentions_name(type, name); });
}

// Marks the dependent names in the types of local declarations and statement,
// range, and catch parameters; see `mark_dependent_names`. A local alias of a
// dependent type is itself a dependent scope.
// `function_names` are the template parameters of the function, which its
// locals' function types mark; see `mark_dependent_function_parameters`.
auto mark_statement_types(statement_list& statements, std::vector<std::string> names,
                          const std::vector<std::string>& function_names,
                          const std::vector<std::string>& types) -> void {
    for (auto& value : statements) {
        if (auto* form = std::get_if<statement::declaration_form>(&value->form);
            form != nullptr && form->declaration) {
            const auto& data = *form->declaration;
            mark_dependent_names(form->declaration->type, names, types);
            mark_dependent_function_parameters(form->declaration->type, function_names);
            if (data.kind == declaration_kind::type && is_dependent_alias(data.alias, names)) {
                names.push_back(data.name);
            }
        }
        else if (auto* block = std::get_if<statement::block_form>(&value->form)) {
            for (auto& parameter : block->parameters) {
                mark_dependent_names(parameter.value.type, names, types);
                mark_dependent_function_parameters(parameter.value.type, function_names);
            }
            for (auto& handler : block->handlers) {
                mark_dependent_names(handler.caught.type, names, types);
                mark_dependent_function_parameters(handler.caught.type, function_names);
            }
        }
        else if (auto* loop = std::get_if<statement::loop_form>(&value->form);
                 loop != nullptr && loop->range_parameter) {
            mark_dependent_names(loop->range_parameter->type, names, types);
            mark_dependent_function_parameters(loop->range_parameter->type, function_names);
        }
        for_each_nested_list(*value, [&](statement_list& nested) {
            mark_statement_types(nested, names, function_names, types);
        });
    }
}

// Replaces each `decltype(name)` in `type`, also as the scope of
// `decltype(name)::member`, with `declared`.
auto replace_decltype(type_id& type, std::string_view name, const type_id& declared) -> void {
    if (type.kind == type_kind::decltype_of || type.kind == type_kind::cpp1 ||
        type.kind == type_kind::expression) {
        const auto tokens = expression_tokens(type.text);
        if (tokens.size() < 4 || (tokens[0].text != "decltype" && tokens[0].text != "type_of") ||
            tokens[1].text != "(" || tokens[2].text != name || tokens[3].text != ")") {
            return;
        }
        if (tokens.size() == 4) type = declared;
        else if (tokens[4].text == "::" && declared.kind == type_kind::name) {
            auto member = parse_type(declared.text + type.text.substr(type.text.find(')') + 1));
            member.span = type.span;
            member.has_type_marker = type.has_type_marker;
            type = std::move(member);
        }
        return;
    }
    for (auto& child : type.children) replace_decltype(child, name, declared);
    for (auto& component : type.components) {
        for (auto& argument : component.arguments) replace_decltype(argument, name, declared);
    }
}

// The template parameters of `declaration`.
auto template_parameter_names(const declaration_signature& declaration)
    -> std::vector<std::string> {
    auto result = std::vector<std::string>{};
    for (const auto& parameter : declaration.template_parameters) {
        if (!parameter.name.empty()) result.push_back(parameter.name);
    }
    return result;
}

}

auto add_symbol(ir_program& program, symbol value) -> symbol_id {
    value.id = program.symbols.empty() ? 1 : program.symbols.back().id + 1;
    value.declaration_order = static_cast<std::uint32_t>(program.symbols.size());
    program.symbols.push_back(std::move(value));
    return program.symbols.back().id;
}

namespace {

// Whether `inner` is written in `outer`.
auto encloses(source_span outer, source_span inner) -> bool {
    const auto key = [](source_position position) { return std::pair{position.line, position.column}; };
    return key(outer.begin) <= key(inner.begin) && key(inner.end) <= key(outer.end) &&
        std::pair{key(outer.begin), key(outer.end)} != std::pair{key(inner.begin), key(inner.end)};
}

// Adds the qualified names of the types nested in `type`, itself named
// `prefix`, to `names`: `nest::deep`.
auto add_nested_types(const declaration& type, const std::string& prefix, std::vector<std::string>& names) -> void {
    for (const auto& member : type.members) {
        if (member->kind != declaration_kind::type) continue;
        const auto name = prefix + "::" + member->name;
        names.push_back(name);
        add_nested_types(*member, name, names);
    }
}

// Builds the declarations of a program from those written, with a symbol for
// each, marks the names that depend on template parameters, and reports the
// rules on declarations that their written form alone decides.
class ir_builder final {
public:
    ir_builder(ir_program program, std::vector<std::string> template_names)
        : program_{std::move(program)}, template_names_{std::move(template_names)} {}

    auto build(const ast& tree) && -> build_result {
        // A function expression follows the declarations it is written in, whose
        // names are names in it too.
        for (const auto& input : tree.declarations) {
            auto names = std::vector<std::string>{};
            if (is_function_expression_name(input->name)) {
                for (const auto& scope : enclosing_templates_) {
                    if (encloses(scope.span, input->span)) {
                        names.insert(names.end(), scope.names.begin(), scope.names.end());
                    }
                }
            }
            collect_templates(*input, std::move(names));
        }

        program_.declarations.reserve(tree.declarations.size());
        for (const auto& input : tree.declarations) {
            auto declaration = build_declaration(*input, invalid_symbol, declaration_scope::file);
            if (declaration.scope == declaration_scope::file) {
                declaration.scope = declaration_scope::namespace_scope;
            }
            program_.declarations.push_back(std::move(declaration));
        }
        return {std::move(program_), std::move(diagnostics_)};
    }

private:
    // The template parameters of a written declaration. A function
    // expression is built at file scope, but its types may name those of the
    // declarations it is written in.
    // In a type of a template, its nested types and dependent aliases are
    // names too, and the types nested in its nested types are `types`.
    struct enclosing_template final {
        source_span span;
        std::vector<std::string> names;
        std::vector<std::string> types;
        bool function = false;
    };

    // A local alias of a dependent type is a name from its declaration to
    // `end`, the end of its function.
    auto collect_locals(const statement_list& statements, std::vector<std::string> names,
                        source_position end) -> void {
        for (const auto& value : statements) {
            if (const auto* form = std::get_if<statement::declaration_form>(&value->form);
                form != nullptr && form->declaration &&
                form->declaration->kind == declaration_kind::type &&
                is_dependent_alias(form->declaration->alias, names)) {
                names.push_back(form->declaration->name);
                enclosing_templates_.push_back(
                    {{value->span.begin, end}, {form->declaration->name}, {}, false});
            }
            for_each_nested_list(*value, [&](const statement_list& nested) {
                collect_locals(nested, names, end);
            });
        }
    }

    // Adds the names of `input` and of what it declares, where `names` are
    // those of the declarations around it.
    auto collect_templates(const declaration& input, std::vector<std::string> names) -> void {
        auto scope = enclosing_template{input.span, template_parameter_names(input), {},
                                        input.kind == declaration_kind::function};
        names.insert(names.end(), scope.names.begin(), scope.names.end());
        if (input.kind == declaration_kind::type && !names.empty()) {
            const auto enclosing = names.size();
            for (const auto& member : input.members) {
                if (member->kind != declaration_kind::type) continue;
                if (member->alias.empty()) add_nested_types(*member, member->name, scope.types);
                if (member->alias.empty() || is_dependent_alias(member->alias.source(), names)) {
                    names.push_back(member->name);
                }
            }
            scope.names.insert(scope.names.end(), names.begin() + static_cast<std::ptrdiff_t>(enclosing),
                               names.end());
        }
        if (!scope.names.empty() || !scope.types.empty()) enclosing_templates_.push_back(scope);
        if (input.block_body) {
            collect_locals(input.block_body->statements, names, input.span.end);
        }
        for (const auto& member : input.members) collect_templates(*member, names);
    }

    auto build_declaration(const declaration& input, symbol_id parent, declaration_scope fallback_scope)
        -> ir_declaration {
        auto output = ir_declaration{};
        static_cast<declaration_signature&>(output) =
            static_cast<const declaration_signature&>(input);
        if (input.scope == declaration_scope::file && fallback_scope != declaration_scope::file) {
            output.scope = fallback_scope;
        }
        output.is_type_member = fallback_scope == declaration_scope::type_scope;
        output.span = input.span;
        output.alias = input.alias;
        output.using_name = input.using_name;
        output.using_pack = input.using_pack;
        output.special_member = ir_declaration::special_member_kind::none;
        const auto enclosing_names = template_names_.size();
        const auto enclosing_types = template_types_.size();
        const auto enclosing_packs = type_packs_.size();
        if (output.kind == declaration_kind::function) output.enclosing_packs = type_packs_;
        if (output.kind == declaration_kind::type) {
            for (const auto& parameter : output.template_parameters) {
                if (parameter.is_variadic) type_packs_.push_back(parameter.name);
            }
        }
        if (is_function_expression_name(input.name)) {
            for (const auto& [span, names, types, function] : enclosing_templates_) {
                if (encloses(span, input.span)) {
                    template_names_.insert(template_names_.end(), names.begin(), names.end());
                    template_types_.insert(template_types_.end(), types.begin(), types.end());
                    if (function) {
                        output.enclosing_function_template_names.insert(
                            output.enclosing_function_template_names.end(), names.begin(), names.end());
                    }
                }
            }
        }
        for (auto& name : template_parameter_names(output)) {
            template_names_.push_back(std::move(name));
        }
        if (output.kind == declaration_kind::type) output.template_names_in_scope = template_names_;
        const auto function_names = mark_signature(output);
        check_form(input, output);
        output.is_entry_point = input.name == "main" && parent == invalid_symbol;
        if (output.is_entry_point && !has_valid_main_parameters(input.parameters)) {
            diagnostics_.push_back({
                "invalid-main-parameters", diagnostic_severity::error, input.span,
                "'main' must be declared as 'main: ()' or 'main: (args)' with one deduced "
                "'in' parameter named 'args'"});
        }
        output.symbol = add_symbol(program_, {
            invalid_symbol, input.name, input.kind, parent, 0, input.type, input.span});
        // An object named `_` gets a name unique by its position, which generated
        // memberwise code can name.
        if (output.kind == declaration_kind::object && output.name == "_") {
            output.name = anonymous_object_name(output.span.begin);
        }
        for (const auto& input_parameter : input.template_parameters) {
            if (input_parameter.name.empty()) continue;
            static_cast<void>(add_symbol(program_, {
                invalid_symbol, input_parameter.name,
                input_parameter.is_type_parameter() ? declaration_kind::type
                                                    : declaration_kind::object,
                output.symbol, 0, input_parameter.type, input_parameter.name_span}));
        }
        for (const auto& input_parameter : input.parameters) {
            static_cast<void>(add_symbol(program_, {
                invalid_symbol, input_parameter.name, declaration_kind::object, output.symbol, 0,
                input_parameter.type, input_parameter.name_span}));
        }
        if (input.body) output.body = input.body->text;
        if (input.block_body) {
            auto body = std::make_unique<function_body>();
            body->span = input.block_body->span;
            body->statements = build_statements(input.block_body->statements, program_, output.symbol);
            mark_statement_types(body->statements, template_names_, function_names,
                                 template_types_);
            output.function_statements = std::move(body);
        }
        if (output.is_entry_point) check_main(output, diagnostics_);
        add_member_type_names(input, output);
        build_members(input, output);
        template_names_.resize(enclosing_names);
        template_types_.resize(enclosing_types);
        type_packs_.resize(enclosing_packs);
        return output;
    }

    // Marks the dependent names of the types in the signature of `output`;
    // returns the template parameters of the function and of those around it.
    auto mark_signature(ir_declaration& output) const -> std::vector<std::string> {
        // `decltype(x)` of an `out` parameter in the signature is its declared type.
        for (std::size_t index = 0; index < output.parameters.size(); ++index) {
            const auto out = output.parameters[index];
            if (out.passing != passing_style::out || out.name == "this" ||
                out.type.is_wildcard()) {
                continue;
            }
            for (auto& parameter : output.parameters) {
                replace_decltype(parameter.type, out.name, out.type);
            }
            for (auto& named : output.named_returns) {
                replace_decltype(named.value.type, out.name, out.type);
            }
            replace_decltype(output.type, out.name, out.type);
        }
        // A base is not a dependent name, since Cpp1 base lists do not take
        // `typename`, also for `this: type T::base`, but its member templates
        // take `template`.
        mark_dependent_names(output.type, template_names_, template_types_);
        if (output.name == "this") {
            auto& base = output.type.kind == type_kind::pack && !output.type.children.empty()
                ? output.type.children.front() : output.type;
            base.is_dependent = false;
            base.has_type_marker = false;
        }
        for (auto& parameter : output.template_parameters) {
            mark_dependent_names(parameter.type, template_names_, template_types_);
            mark_dependent_names(parameter.default_type, template_names_, template_types_);
        }
        for (auto& parameter : output.parameters) {
            mark_dependent_names(parameter.type, template_names_, template_types_);
        }
        for (auto& named : output.named_returns) {
            mark_dependent_names(named.value.type, template_names_, template_types_);
        }
        auto function_names = output.enclosing_function_template_names;
        if (output.kind == declaration_kind::function) {
            for (auto& name : template_parameter_names(output)) function_names.push_back(std::move(name));
        }
        mark_dependent_function_parameters(output.type, function_names);
        for (auto& parameter : output.parameters) {
            mark_dependent_function_parameters(parameter.type, function_names);
        }
        for (auto& named : output.named_returns) {
            mark_dependent_function_parameters(named.value.type, function_names);
        }
        return function_names;
    }

    // Reports what the declaration `output` cannot be as written in `input`.
    auto check_form(const declaration& input, const ir_declaration& output) -> void {
        const auto& parameters = output.template_parameters;
        auto parameter_names = std::unordered_set<std::string_view>{};
        for (std::size_t index = 0; index < parameters.size(); ++index) {
            const auto& parameter = parameters[index];
            if (!parameter.name.empty() && !parameter_names.insert(parameter.name).second) {
                diagnostics_.push_back({
                    "duplicate-template-parameter", diagnostic_severity::error,
                    parameter.name_span,
                    "template parameter '" + parameter.name + "' is declared twice"});
            }
            // Cpp1 allows a pack before other parameters only in a function template.
            if (parameter.is_variadic && index + 1 < parameters.size() &&
                output.kind != declaration_kind::function) {
                diagnostics_.push_back({
                    "pack-not-last", diagnostic_severity::error, parameter.name_span,
                    "template parameter pack '" + parameter.name + "' must be the last "
                    "template parameter"});
            }
        }
        if (output.kind == declaration_kind::namespace_node &&
            (!output.template_parameters.empty() || !output.requires_clause.empty())) {
            diagnostics_.push_back({
                "namespace-template-parameters", diagnostic_severity::error, output.span,
                "a namespace or namespace alias cannot have template parameters or a "
                "'requires' clause"});
        }
        if (output.kind == declaration_kind::object && output.alias.empty() &&
            output.scope == declaration_scope::type_scope &&
            !output.template_parameters.empty()) {
            diagnostics_.push_back({
                "data-member-template", diagnostic_severity::error, output.span,
                "a data member cannot have template parameters; a '==' member constant can"});
        }
        if (output.kind == declaration_kind::concept_declaration) {
            if (output.scope != declaration_scope::file &&
                output.scope != declaration_scope::namespace_scope) {
                diagnostics_.push_back({
                    "concept-declaration-scope", diagnostic_severity::error, output.span,
                    "a concept can only be declared at namespace scope"});
            }
            if (output.template_parameters.empty()) {
                diagnostics_.push_back({
                    "concept-requires-template-parameters", diagnostic_severity::error,
                    output.span, "a concept requires a non-empty template parameter list"});
            }
            if (input.body == nullptr) {
                diagnostics_.push_back({
                    "concept-requires-expression", diagnostic_severity::error, output.span,
                    "a concept definition requires an expression after '='"});
            }
        }
        // A deduced type cannot be declared before its definition, so it would
        // keep the object from being used before it, as upstream (`==` may deduce).
        if (output.kind == declaration_kind::object && output.alias.empty() &&
            output.type.core().is_wildcard() &&
            (output.scope == declaration_scope::file ||
             output.scope == declaration_scope::namespace_scope)) {
            diagnostics_.push_back({
                "namespace-scope-object-requires-type", diagnostic_severity::error,
                output.span, "a namespace-scope object must have a declared type, not a "
                "deduced type (or be a '==' constant)"});
        }
        // `x: requires C == value` names neither a type nor `type`/`namespace`.
        if (output.kind == declaration_kind::object && !output.alias.empty() &&
            output.type.empty() && !output.requires_clause.empty()) {
            diagnostics_.push_back({
                "invalid-alias", diagnostic_severity::error, output.span,
                "invalid alias declaration - expected 'type', 'namespace', or a type-id after ':'"});
        }
        // Only a template can be constrained, and an object or type only by its own parameters.
        else if ((output.kind == declaration_kind::object ||
                  output.kind == declaration_kind::type) &&
                 !output.requires_clause.empty() && output.template_parameters.empty()) {
            diagnostics_.push_back({
                "requires-without-template", diagnostic_severity::error, output.span,
                "a 'requires' clause on an object or type needs its own template parameters"});
        }
    }

    // Adds the names that the member types of `input` are in its members.
    auto add_member_type_names(const declaration& input, const ir_declaration& output) -> void {
        // A member alias of a dependent type is a dependent scope, as is a
        // nested type of a template.
        const auto in_template = output.kind == declaration_kind::type && !template_names_.empty();
        for (const auto& member : input.members) {
            if (member->kind == declaration_kind::type &&
                ((in_template && member->alias.empty()) ||
                 is_dependent_alias(member->alias.source(), template_names_))) {
                template_names_.push_back(member->name);
            }
        }
        // The types nested in those, `nest::deep`, are types as template arguments.
        if (in_template) {
            for (const auto& member : input.members) {
                if (member->kind == declaration_kind::type && member->alias.empty()) {
                    add_nested_types(*member, member->name, template_types_);
                }
            }
        }
    }

    auto build_members(const declaration& input, ir_declaration& output) -> void {
        output.members.reserve(input.members.size());
        const auto member_scope = output.kind == declaration_kind::namespace_node
            ? declaration_scope::namespace_scope
            : declaration_scope::type_scope;
        // Enumerators and `@regex` members are the only type-scope objects whose
        // type is deduced.
        const auto is_enum = has_metafunction(output, "enum") || has_metafunction(output, "flag_enum");
        const auto is_regex = has_metafunction(output, "regex");
        for (const auto& member : input.members) {
            auto& built = output.members.emplace_back(
                build_declaration(*member, output.symbol, member_scope));
            if (built.name == "this") {
                add_base(input, output, built);
                continue;
            }
            // Cpp1 gives a type's own name to its constructors.
            if (output.kind == declaration_kind::type && built.name == output.name) {
                diagnostics_.push_back({
                    "member-named-type", diagnostic_severity::error, built.span,
                    "a member cannot have the name of its type '" + output.name +
                        "', which names the type's constructors in Cpp1"});
            }
            if (member_scope == declaration_scope::type_scope && !is_enum &&
                !(is_regex && is_regex_member_name(built.name)) &&
                built.kind == declaration_kind::object && built.alias.empty() &&
                built.type.core().is_wildcard()) {
                diagnostics_.push_back({
                    "type-scope-object-requires-type", diagnostic_severity::error, built.span,
                    "a type-scope object must have a declared type"});
            }
        }
    }

    // Checks `built`, the last member of `output` so far, `this: Base`. The
    // data members before it are held in bases too, so that they are
    // initialized first.
    auto add_base(const declaration& input, ir_declaration& output, const ir_declaration& built) -> void {
        const auto error = [&](std::string code, std::string message) {
            diagnostics_.push_back({std::move(code), diagnostic_severity::error,
                                          built.span, std::move(message)});
        };
        if (output.kind != declaration_kind::type) {
            error("invalid-base", "'this: Base' declares a base subobject, which "
                  "only a type can have, not a namespace");
        }
        else if (built.kind != declaration_kind::object || !built.alias.empty()) {
            error("invalid-base", "a member named 'this' declares a base subobject, "
                  "and must be followed by a base type name");
        }
        else if (std::any_of(output.members.begin(), output.members.end() - 1,
                     [](const ir_declaration& previous) {
                         return previous.kind == declaration_kind::function;
                     })) {
            error("base-after-function",
                  "a type cannot declare a parent after defining a function");
        }
        else if (built.access == access_kind::private_access ||
                 built.access == access_kind::protected_access) {
            error("non-public-base", "a base type must be public (the default)");
        }
        else if (built.type.is_wildcard()) {
            error("deduced-base", "a base type must be a specific type, not a deduced "
                  "type (omitted or '_'-wildcarded)");
        }
        else if (built.type.kind == type_kind::pointer ||
                 built.type.kind == type_kind::constant ||
                 built.type.kind == type_kind::fundamental ||
                 built.type.kind == type_kind::function) {
            error("non-class-base", "a base type must be a class type, not a pointer, "
                  "'const', fundamental or function type");
        }
        const auto is_member_type = [&](std::string_view name) {
            return std::any_of(input.members.begin(), input.members.end(),
                [&](const auto& other) {
                    return other->kind == declaration_kind::type && other->name == name;
                });
        };
        // The names of the type and its enclosing scopes, innermost first.
        auto path = std::vector<std::string_view>{};
        const auto& symbols = program_.symbols;
        for (auto id = output.symbol; id != invalid_symbol && !symbols.empty();) {
            const auto& entry = symbols[id - symbols.front().id];
            path.push_back(entry.name);
            id = entry.parent;
        }
        // A member type, also as `X::Inner` or `::N::X::Inner`.
        const auto names_member_type = [&](const type_id& type) {
            if (std::any_of(input.members.begin(), input.members.end(),
                    [&](const auto& other) {
                        return other->kind == declaration_kind::type &&
                            mentions_name(type, other->name);
                    })) {
                return true;
            }
            if (type.kind != type_kind::name) return false;
            const auto& components = type.components;
            for (std::size_t last = 0; last + 1 < components.size() &&
                     last < path.size(); ++last) {
                auto matches = !type.is_global || last + 1 == path.size();
                for (std::size_t index = 0; matches && index <= last; ++index) {
                    matches = components[index].identifier == path[last - index];
                }
                if (matches && is_member_type(components[last + 1].identifier)) {
                    return true;
                }
            }
            return false;
        };
        // `this: Into<Item>;` in a trait requires a trait.
        if (names_member_type(built.type) && !has_metafunction(output, "trait")) {
            error("base-names-member-type", "a base type cannot name a member type of "
                  "the type it is declared in, because a Cpp1 base list cannot see it");
        }
        for (auto& previous : output.members) {
            if (&previous == &built || previous.kind != declaration_kind::object ||
                !previous.alias.empty() || previous.is_lazy || previous.name == "this" ||
                !previous.base_helper.empty()) {
                continue;
            }
            // The member is held in a helper base, which the base list names.
            if (names_member_type(previous.type)) {
                diagnostics_.push_back({"base-names-member-type",
                    diagnostic_severity::error, previous.span,
                    "a data member declared before a base cannot name a member type of "
                    "the type it is declared in, because it is held in a base, which a "
                    "Cpp1 base list cannot see"});
            }
            // A template's helper is a template of the same parameters,
            // with the Cpp1 names of unnamed ones.
            auto arguments = std::string{};
            for (std::size_t index = 0; index < output.template_parameters.size();
                 ++index) {
                const auto& parameter = output.template_parameters[index];
                arguments += (arguments.empty() ? "<" : ", ") +
                    (parameter.name.empty()
                         ? "UnnamedTemplateParam" + std::to_string(index + 1) +
                               (output.scope == declaration_scope::type_scope
                                    ? "_" + output.name : std::string{})
                         : parameter.name) +
                    (parameter.is_variadic ? "..." : "");
            }
            previous.base_helper = std::string{generated_name_prefix} + output.name + "_" +
                previous.name + "_as_base" +
                (arguments.empty() ? "" : arguments + ">");
        }
    }

    ir_program program_;
    std::vector<diagnostic> diagnostics_;
    // The template parameters of the declarations being built, and the packs
    // of the types among them.
    std::vector<std::string> template_names_;
    std::vector<std::string> type_packs_;
    // The qualified names of the types nested in the types of enclosing
    // templates, `nest::deep`; see `mark_dependent_names`.
    std::vector<std::string> template_types_;
    std::vector<enclosing_template> enclosing_templates_;
};

}

auto build_ir(const ast& tree, ir_program program, std::vector<std::string> template_names)
    -> build_result {
    return ir_builder{std::move(program), std::move(template_names)}.build(tree);
}

namespace {

// Calls `action` on each of `members` and of the namespaces and types they
// declare, with the namespace it is in, `::a::b`, or else the type.
template<class Members, class Action>
auto walk_scopes(Members& members, const std::string& space, const ir_declaration* type,
                 const Action& action) -> void {
    for (auto& member : members) {
        action(member, space, type);
        if (member.kind == declaration_kind::namespace_node && member.alias.empty()) {
            walk_scopes(member.members, member.name == "_" ? space : space + "::" + member.name,
                        nullptr, action);
        }
        else if (member.kind == declaration_kind::type && member.alias.empty()) {
            walk_scopes(member.members, {}, &member, action);
        }
    }
}

// Whether `name` is of the form of a named return type, `x_ret` or `x_ret_N`.
auto named_return_form(std::string_view name) -> bool {
    const auto digits = name.find_last_not_of("0123456789");
    if (digits != std::string_view::npos && digits + 1 < name.size() && name[digits] == '_') {
        name = name.substr(0, digits);
    }
    return name.ends_with("_ret");
}

}

auto read_named_return_names(const std::vector<ir_declaration>& declarations)
    -> named_return_names {
    auto result = named_return_names{};
    walk_scopes(declarations, {}, nullptr,
                [&](const ir_declaration& member, const std::string& space,
                    const ir_declaration* type) {
        if (type != nullptr) return;
        if (member.kind == declaration_kind::namespace_node && member.alias.empty()) {
            result.spaces.insert(member.name == "_" ? space : space + "::" + member.name);
        }
        if (member.kind == declaration_kind::using_declaration &&
            member.using_name.ends_with("::_")) {
            result.directives.emplace_back(space,
                member.using_name.substr(0, member.using_name.size() - 3));
        }
        if (named_return_form(member.name)) result.names.emplace_back(space, member.name);
        if (member.kind == declaration_kind::function && !member.named_returns.empty() &&
            !is_function_expression_name(member.name)) {
            result.names.emplace_back(space, success_type(member).text);
        }
    });
    return result;
}

auto name_named_return_types(ir_program& program,
                             const included_named_return_names& included) -> void {
    // The names taken in each Cpp1 scope: a namespace is one scope wherever
    // it is reopened, and shares it with an anonymous namespace in it and a
    // namespace that a using-directive in it nominates, whose names its lookup
    // also finds; each type is its own, so a header's types take no name a
    // type here declares.
    using scope_name = std::pair<std::string, const ir_declaration*>;
    auto taken = std::set<scope_name>{};
    auto shared = std::map<std::string, std::string>{};
    const auto find = [&](const std::string& space) {
        auto result = space;
        for (auto found = shared.find(result); found != shared.end(); found = shared.find(result)) {
            result = found->second;
        }
        // Each name on the way then maps to it directly.
        for (auto at = space; at != result;) at = std::exchange(shared.find(at)->second, result);
        return result;
    };
    // A nominated namespace `A` of `using A::_;` in `::N` is the innermost
    // of `::N::A` and `::A` that is declared.
    auto all = included.headers;
    const auto own = read_named_return_names(program.declarations);
    all.push_back(&own);
    const auto declared = [&](const std::string& space) {
        return std::ranges::any_of(all, [&](const auto* names) {
            return names->spaces.contains(space);
        });
    };
    for (const auto* names : all) {
        for (const auto& [space, target] : names->directives) {
            auto outer = target.starts_with("::") ? std::string{} : space;
            const auto name = target.starts_with("::") ? target : "::" + target;
            for (;; outer.resize(outer.rfind("::"))) {
                if (declared(outer + name)) {
                    if (const auto from = find(outer + name), to = find(space); from != to) {
                        shared[from] = to;
                    }
                    break;
                }
                if (outer.empty()) break;
            }
        }
    }
    walk_scopes(program.declarations, {}, nullptr,
                [&](const ir_declaration& member, const std::string& space,
                    const ir_declaration* type) {
        taken.insert({(type == nullptr ? find(space) : space) + "::" + member.name, type});
    });
    // Whether the headers take `name` in namespace scope `scope`.
    const auto taken_by_headers = [&](const std::string& scope, const std::string& name) {
        return included.spaces_of && std::ranges::any_of(included.spaces_of(name),
            [&](std::string_view space) { return find(std::string{space}) == scope; });
    };
    // Each result type is `f_ret`, else `f_ret_2`, `f_ret_3`, ..., the first
    // name its scope does not declare or give an overload's result type.
    walk_scopes(program.declarations, {}, nullptr,
                [&](ir_declaration& member, const std::string& space, const ir_declaration* type) {
        if (member.kind != declaration_kind::function || member.named_returns.empty() ||
            is_function_expression_name(member.name)) {
            return;
        }
        const auto base = success_type(member).text;
        const auto scope = type == nullptr ? find(space) : space;
        auto name = base;
        for (auto count = 2; taken.contains({scope + "::" + name, type}) ||
                             (type == nullptr && taken_by_headers(scope, name));
             ++count) {
            name = base + "_" + std::to_string(count);
        }
        taken.insert({scope + "::" + name, type});
        if (name == base) return;
        member.type = member.error_type.empty() ? parse_type(name)
                                                : expected_type(parse_type(name), member.error_type);
    });
}

auto check_type_function_names(const ir_program& program, const directive_regions& regions)
    -> std::vector<diagnostic> {
    auto diagnostics = std::vector<diagnostic>{};
    // The declarations of each name in each Cpp1 scope: a namespace wherever
    // it is reopened, or a type; with its kind, 1 a type, 2 a function, 4 an
    // object.
    using scope_name = std::tuple<std::string, const ir_declaration*, std::string>;
    auto declared = std::map<scope_name, std::vector<std::pair<int, const ir_declaration*>>>{};
    const auto walk = [&](const auto& self, const std::vector<ir_declaration>& members,
                          const std::string& space, const ir_declaration* type) -> void {
        for (const auto& member : members) {
            const auto kind = member.kind == declaration_kind::type ? 1
                : member.kind == declaration_kind::function ? 2
                : member.kind == declaration_kind::object ? 4 : 0;
            if (kind != 0 && member.name != "_" && !is_function_expression_name(member.name)) {
                declared[{space, type, member.name}].emplace_back(kind, &member);
            }
            if (member.kind == declaration_kind::namespace_node && member.alias.empty()) {
                self(self, member.members, space + "::" + member.name, nullptr);
            }
            else if (member.kind == declaration_kind::type && member.alias.empty()) {
                self(self, member.members, {}, &member);
            }
        }
    };
    walk(walk, program.declarations, {}, nullptr);
    // Whether `kinds` holds a type and a function or object, which hides it.
    const auto hidden = [](int kinds) { return (kinds & 1) != 0 && (kinds & 6) != 0; };
    for (const auto& [key, members] : declared) {
        // A name whose declarations in different branches of an `#if` group
        // differ in kind is of unknown kind.
        const auto unknown = [&] {
            for (auto left = members.begin(); left != members.end(); ++left) {
                for (auto right = std::next(left); right != members.end(); ++right) {
                    if (left->first != right->first &&
                        regions.excludes(left->second->span.begin.line,
                                         right->second->span.begin.line)) {
                        return true;
                    }
                }
            }
            return false;
        };
        auto seen = 0;
        for (const auto& [kind, member] : members) {
            if (!hidden(seen) && hidden(seen | kind) && !unknown()) {
                const auto* hiding = ((seen | kind) & 2) != 0 ? "a function" : "an object";
                diagnostics.push_back({"type-and-function", diagnostic_severity::error,
                    member->span, "'" + member->name + "' names both a type and " + hiding +
                    " in one scope, where Cpp1 would hide the type behind it"});
            }
            seen |= kind;
        }
    }
    return diagnostics;
}

}
