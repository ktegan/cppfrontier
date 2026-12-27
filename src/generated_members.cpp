#include "generated_members.hpp"

#include <cppfrontier/pipeline.hpp>

#include <algorithm>
#include <memory>
#include <optional>
#include <type_traits>
#include <variant>

#include "ir_walk.hpp"

namespace cppfrontier {

namespace {

// Maps a position in generated text to the line of the declaration it was
// generated from, keeping distinct positions distinct.
auto relocate(source_position& position, source_span origin) -> void {
    position.column += generated_column * position.line;
    position.line = origin.begin.line;
}

auto relocate(source_span& span, source_span origin) -> void {
    relocate(span.begin, origin);
    relocate(span.end, origin);
}

auto relocate(type_id& type, source_span origin) -> void {
    relocate(type.span, origin);
    for (auto& child : type.children) relocate(child, origin);
    for (auto& component : type.components) {
        for (auto& argument : component.arguments) relocate(argument, origin);
    }
}

// The positions in a generated text are in the generated source, so its tokens are
// located by the spans of their statements and declarations.
auto forget_positions(std::vector<parameter>& parameters) -> void {
    for (auto& parameter : parameters) parameter.default_value.forget_position();
}

auto forget_positions(std::vector<initialized_parameter>& parameters) -> void {
    for (auto& parameter : parameters) {
        parameter.value.default_value.forget_position();
        parameter.initializer.forget_position();
    }
}

auto forget_positions(contract_clause& clause) -> void {
    clause.group.forget_position();
    for (auto& flag : clause.flags) flag.forget_position();
    clause.condition.forget_position();
    clause.message.forget_position();
}

auto forget_positions(statement& value) -> void {
    std::visit([](auto& form) {
        using form_type = std::remove_cvref_t<decltype(form)>;
        if constexpr (std::is_same_v<form_type, statement::expression_form>) {
            form.text.forget_position();
        }
        else if constexpr (std::is_same_v<form_type, statement::declaration_form>) {
            form.text.forget_position();
            if (form.declaration) form.declaration->initializer.forget_position();
        }
        else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
            form.initializer.forget_position();
        }
        else if constexpr (std::is_same_v<form_type, statement::block_form>) {
            forget_positions(form.parameters);
        }
        else if constexpr (std::is_same_v<form_type, statement::if_form>) {
            form.condition.forget_position();
        }
        else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
            form.condition.forget_position();
            form.next.forget_position();
        }
        else if constexpr (std::is_same_v<form_type, statement::contract_form>) {
            forget_positions(form);
        }
    }, value.form);
}

auto relocate(statement_list& statements, source_span origin) -> void {
    ir_detail::visit_statements(statements, [&](statement& value) {
        forget_positions(value);
        relocate(value.span, origin);
        if (auto* contract = std::get_if<statement::contract_form>(&value.form)) {
            relocate(contract->begin, origin);
        }
        if (auto* form = std::get_if<statement::declaration_form>(&value.form);
            form != nullptr && form->declaration) {
            relocate(form->declaration->type, origin);
        }
        if (auto* block = std::get_if<statement::block_form>(&value.form)) {
            for (auto& parameter : block->parameters) {
                relocate(parameter.value.name_span, origin);
                relocate(parameter.value.type, origin);
            }
            for (auto& handler : block->handlers) {
                relocate(handler.caught.name_span, origin);
                relocate(handler.caught.type, origin);
            }
        }
        if (auto* loop = std::get_if<statement::loop_form>(&value.form);
            loop && loop->range_parameter) {
            relocate(loop->range_parameter->name_span, origin);
            relocate(loop->range_parameter->type, origin);
        }
    });
}

auto relocate(ir_declaration& declaration, source_span origin) -> void {
    relocate(declaration.span, origin);
    if (auto begin = declaration.alias.begin()) {
        relocate(*begin, origin);
        declaration.alias.move_to(begin);
    }
    declaration.body.forget_position();
    declaration.requires_clause.forget_position();
    forget_positions(declaration.parameters);
    forget_positions(declaration.named_returns);
    for (auto& contract : declaration.contracts) {
        forget_positions(contract);
        relocate(contract.begin, origin);
        for (auto& capture : contract.captures) capture.expression.forget_position();
    }
    relocate(declaration.type, origin);
    for (auto& parameter : declaration.template_parameters) {
        relocate(parameter.type, origin);
        relocate(parameter.default_type, origin);
        relocate(parameter.constraint, origin);
    }
    for (auto& parameter : declaration.parameters) {
        relocate(parameter.name_span, origin);
        relocate(parameter.type, origin);
    }
    for (auto& named : declaration.named_returns) {
        relocate(named.value.name_span, origin);
        relocate(named.value.type, origin);
    }
    if (declaration.function_statements) {
        auto body = std::make_shared<function_body>();
        body->span = declaration.function_statements->span;
        // The statements were just built and are not shared yet.
        body->statements = std::move(
            const_cast<function_body&>(*declaration.function_statements).statements);
        relocate(body->statements, origin);
        declaration.function_statements = std::move(body);
    }
    for (auto& member : declaration.members) relocate(member, origin);
}

// Whether `text` is one expression, optionally followed by `;`.
auto is_one_expression(const parsed_expression& text) -> bool {
    const auto& tree = text.tree();
    const auto tokens = tree.tokens.size() -
        (!tree.tokens.empty() && tree.tokens.back().text == ";" ? 1 : 0);
    if (tree.root.kind != expression_kind::sequence) return tree.root.last == tokens;
    return tree.root.children.size() == 1 && tree.root.children.front().first == 0 &&
        tree.root.children.front().last == tokens;
}

// The first expression in `statements` that does not parse as one expression,
// as the parser accepts some invalid expressions.
auto invalid_expression(const statement_list& statements) -> std::optional<std::string> {
    auto result = std::optional<std::string>{};
    ir_detail::visit_statements(statements, [&](const statement& value) {
        const auto check = [&](const parsed_expression& text) {
            if (!result && !text.empty() && !is_one_expression(text)) result = text.source();
        };
        if (const auto* form = std::get_if<statement::expression_form>(&value.form)) {
            check(form->text);
        }
        else if (const auto* form = std::get_if<statement::declaration_form>(&value.form)) {
            if (form->declaration) check(form->text);
        }
        else if (const auto* form = std::get_if<statement::destructuring_form>(&value.form)) {
            check(form->initializer);
        }
        else if (const auto* form = std::get_if<statement::if_form>(&value.form)) {
            check(form->condition);
        }
        else if (const auto* form = std::get_if<statement::loop_form>(&value.form)) {
            check(form->condition);
        }
        else if (const auto* form = std::get_if<statement::block_form>(&value.form)) {
            for (const auto& parameter : form->parameters) {
                check(parameter.initializer);
            }
        }
    });
    return result;
}

}

auto parse_generated_members(std::string_view text, const ir_declaration& target,
                             ir_program& program, source_span origin,
                             const experiment_set& experiments) -> generated_members {
    const auto wrapper = std::string{"cppfrontier_generated: "} +
        (target.kind == declaration_kind::type ? "type" : "namespace") + " = {\n" +
        std::string{text} + "\n}\n";
    const auto source = source_text::from_bytes(wrapper);
    // The members are built after the program's symbols, which are given
    // back without the members' on an error.
    auto scratch = ir_program{.grammar = program.grammar};
    scratch.symbols = std::move(program.symbols);
    const auto first_symbol = scratch.symbols.size();
    const auto fail = [&](std::vector<symbol>& symbols, std::string error) -> generated_members {
        symbols.erase(symbols.begin() + static_cast<std::ptrdiff_t>(first_symbol), symbols.end());
        program.symbols = std::move(symbols);
        return {{}, std::move(error)};
    };
    const auto first_error = [](const std::vector<diagnostic>& diagnostics) {
        const auto found = std::find_if(diagnostics.begin(), diagnostics.end(),
            [](const diagnostic& issue) { return issue.severity == diagnostic_severity::error; });
        return found == diagnostics.end() ? std::string{} : found->message;
    };
    for (const auto& section : source.cpp2_sections()) {
        const auto tokens = tokenize(source, section.begin_line, section.end_line_exclusive);
        auto parsed = parse_cpp2(source, tokens, parse_options{{}, {}, experiments});
        if (auto error = first_error(parsed.diagnostics); !error.empty()) {
            return fail(scratch.symbols, std::move(error));
        }
        auto built = build_ir(parsed.tree, std::move(scratch), target.template_names_in_scope);
        if (auto error = first_error(built.diagnostics); !error.empty()) {
            return fail(built.program.symbols, std::move(error));
        }
        scratch = std::move(built.program);
    }
    if (scratch.declarations.size() != 1) return fail(scratch.symbols, "expected one declaration");
    auto& wrapped = scratch.declarations.front();
    for (const auto& member : wrapped.members) {
        if (!member.function_statements) continue;
        if (const auto expression = invalid_expression(member.function_statements->statements)) {
            return fail(scratch.symbols, "'" + *expression + "' is not an expression");
        }
    }
    for (auto index = first_symbol; index < scratch.symbols.size(); ++index) {
        auto& symbol = scratch.symbols[index];
        if (symbol.id == wrapped.symbol) symbol.name.clear();
        if (symbol.parent == wrapped.symbol) symbol.parent = target.symbol;
        relocate(symbol.span, origin);
        symbol.generated = true;
    }
    auto members = std::move(wrapped.members);
    for (auto& member : members) {
        member.is_generated = true;
        relocate(member, origin);
        // The span begins at the origin, so it contains the relocated positions.
        member.span.begin = origin.begin;
    }
    program.symbols = std::move(scratch.symbols);
    return {std::move(members), {}};
}

auto drop_generated_diagnostics(const ir_program& program,
                                std::vector<diagnostic>& diagnostics) -> void {
    const auto key = [](source_position position) {
        return std::pair{position.line, position.column};
    };
    std::erase_if(diagnostics, [&](const diagnostic& value) {
        if (value.span.begin.column < generated_column) return false;
        auto inside = false;
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& member) {
            inside = inside ||
                (member.is_generated && member.span.begin.column < generated_column &&
                 member.span.end.column >= generated_column &&
                 key(member.span.begin) <= key(value.span.begin) &&
                 key(value.span.begin) <= key(member.span.end));
        });
        return inside;
    });
}

}
