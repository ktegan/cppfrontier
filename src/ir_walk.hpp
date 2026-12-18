#pragma once

#include <cppfrontier/ir.hpp>

#include <algorithm>
#include <cstddef>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace cppfrontier::ir_detail {

struct ignore_statements final {
    template <typename Statement>
    auto operator()(const Statement&) const noexcept -> void {}
};

template <typename Statements, typename Visitor>
auto visit_statements(Statements& statements, Visitor&& visitor) -> void {
    for (auto& statement : statements) {
        auto& value = *statement;
        visitor(value);
        for_each_nested_list(value, [&](auto& nested) { visit_statements(nested, visitor); });
    }
}

// Experiment `defer`: whether `statements` hold a defer statement.
inline auto has_defer(const statement_list& statements) -> bool {
    auto found = false;
    visit_statements(statements, [&](const statement& value) {
        found = found || value.kind == statement_kind::defer_statement;
    });
    return found;
}

template <typename Declarations, typename DeclarationVisitor, typename StatementVisitor>
auto visit_declarations(Declarations&& declarations, DeclarationVisitor&& on_declaration,
                        StatementVisitor&& on_statement) -> void {
    for (auto& declaration : declarations) {
        if (declaration.function_statements) {
            visit_statements(declaration.function_statements->statements, on_statement);
        }
        visit_declarations(declaration.members, on_declaration, on_statement);
        on_declaration(declaration);
    }
}

template <typename Declarations, typename DeclarationVisitor>
auto visit_declarations(Declarations&& declarations, DeclarationVisitor&& on_declaration) -> void {
    visit_declarations(declarations, on_declaration, ignore_statements{});
}

// The declarations of a program but those that stand for its function
// expressions, which lowering renders where they are used.
class emitted_declarations final {
public:
    class iterator final {
    public:
        using base = std::vector<ir_declaration>::const_iterator;
        using value_type = ir_declaration;
        using difference_type = std::ptrdiff_t;

        iterator() = default;
        iterator(base at, base end) : at_{at}, end_{end} { skip(); }
        auto operator*() const -> const ir_declaration& { return *at_; }
        auto operator->() const -> const ir_declaration* { return &*at_; }
        auto operator++() -> iterator& {
            ++at_;
            skip();
            return *this;
        }
        auto operator++(int) -> iterator {
            auto copy = *this;
            ++*this;
            return copy;
        }
        friend auto operator==(const iterator& left, const iterator& right) -> bool {
            return left.at_ == right.at_;
        }

    private:
        auto skip() -> void {
            while (at_ != end_ && is_function_expression_name(at_->name)) ++at_;
        }
        base at_{};
        base end_{};
    };

    explicit emitted_declarations(const ir_program& program) : all_{&program.declarations} {}
    [[nodiscard]] auto begin() const -> iterator { return {all_->begin(), all_->end()}; }
    [[nodiscard]] auto end() const -> iterator { return {all_->end(), all_->end()}; }

private:
    const std::vector<ir_declaration>* all_;
};

// Calls `visit` on each expression text of `program` written in the source.
template<class Visit>
auto visit_source_texts(const ir_program& program, const Visit& visit) -> void {
    const auto text = [&](const parsed_expression& value) {
        if (!value.empty() && value.tree().begin) visit(value.tree());
    };
    const auto contract = [&](const contract_clause& value) {
        for (const auto& flag : value.flags) text(flag);
        text(value.condition);
        text(value.message);
    };
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
        text(value.body);
        text(value.requires_clause);
        for (const auto& parameter : value.template_parameters) text(parameter.default_value);
        for (const auto& parameter : value.parameters) text(parameter.default_value);
        for (const auto& named : value.named_returns) text(named.initializer);
        for (const auto& clause : value.contracts) {
            contract(clause);
            for (const auto& capture : clause.captures) text(capture.expression);
        }
    }, [&](const statement& value) {
        std::visit([&](const auto& form) {
            using form_type = std::remove_cvref_t<decltype(form)>;
            if constexpr (std::is_same_v<form_type, statement::expression_form>) {
                text(form.text);
            }
            else if constexpr (std::is_same_v<form_type, statement::declaration_form>) {
                if (!form.declaration) text(form.text);
                else {
                    text(form.declaration->initializer);
                    for (const auto& parameter : form.declaration->template_parameters) {
                        text(parameter.default_value);
                    }
                }
            }
            else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
                text(form.initializer);
            }
            else if constexpr (std::is_same_v<form_type, statement::block_form>) {
                for (const auto& parameter : form.parameters) text(parameter.initializer);
            }
            else if constexpr (std::is_same_v<form_type, statement::if_form>) {
                text(form.condition);
            }
            else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
                text(form.condition);
                text(form.next);
            }
            else if constexpr (std::is_same_v<form_type, statement::contract_form>) {
                contract(form);
            }
        }, value.form);
    });
    for (const auto& expression : program.function_expressions) {
        for (const auto& capture : expression.captures) text(capture.expression);
    }
}

// The spans of the `unsafe` blocks in `declarations` (experiment `unsafe`).
template <typename Declarations>
auto unsafe_spans(const Declarations& declarations) -> std::vector<source_span> {
    auto result = std::vector<source_span>{};
    visit_declarations(declarations, [](const auto&) {}, [&](const statement& value) {
        if (value.kind == statement_kind::unsafe_block) result.push_back(value.span);
    });
    return result;
}

// Whether `span` is lexically inside one of `spans`.
inline auto inside_any(const std::vector<source_span>& spans, source_span span) -> bool {
    const auto key = [](source_position position) {
        return std::pair{position.line, position.column};
    };
    return std::any_of(spans.begin(), spans.end(), [&](const source_span& outer) {
        return key(outer.begin) <= key(span.begin) && key(span.end) <= key(outer.end);
    });
}

}
