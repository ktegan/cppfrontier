// The typed checks of the `typed-throws` experiment: an ignored
// `std::expected`, and one returned where a function declared `throws(E)`
// returns a value.

#include "check/check.hpp"
#include "check/typed_detail.hpp"
#include "source_nodes.hpp"

namespace cppfrontier {
namespace {

using typed_detail::written;

class checker final {
public:
    explicit checker(const check_input& input) : facts_{*input.types}, texts_{input} {}

    auto check(const ir_program& program) -> std::vector<diagnostic> {
        return texts_.each_declaration(program, [&](const ir_declaration& declaration, bool body,
                                                    std::vector<diagnostic>& found) {
            if (declaration.is_generated || declaration.kind != declaration_kind::function) return;
            const auto returns = !declaration.error_type.empty();
            if (!declaration.function_statements) {
                if (returns) check_returned(declaration, declaration.body, declaration.span, found);
                return;
            }
            if (!body) return;
            ir_detail::visit_statements(declaration.function_statements->statements, [&](const statement& value) {
                const auto* form = std::get_if<statement::expression_form>(&value.form);
                if (form == nullptr || value.is_failure) return;
                if (value.kind == statement_kind::expression) check_ignored(form->text, value.span, found);
                else if (returns && value.kind == statement_kind::return_statement) {
                    check_returned(declaration, form->text, value.span, found);
                }
            });
        });
    }

private:
    const facts& facts_;
    typed_detail::typed_texts texts_;

    auto check_ignored(const parsed_expression& text, source_span span, std::vector<diagnostic>& found) -> void {
        const auto* value = typed_detail::whole(text.tree());
        const auto* type = value == nullptr ? nullptr : texts_.type_at(text.tree(), *value);
        if (type == nullptr || typed_detail::template_name(facts_, *type) != "std::expected") return;
        const auto call = written(text.tree(), *value);
        found.push_back({"typed-throws-ignored", diagnostic_severity::error, span,
            "the error of '" + call + "' is ignored - return it with '" + call +
            "?', test the result, or ignore it with '_ = " + call + ";'"});
    }

    auto check_returned(const ir_declaration& function, const parsed_expression& text, source_span span,
                        std::vector<diagnostic>& found) -> void {
        const auto* value = typed_detail::whole(text.tree());
        const auto* type = value == nullptr ? nullptr : texts_.type_at(text.tree(), *value);
        if (type == nullptr) return;
        const auto name = typed_detail::template_name(facts_, *type);
        if (name != "std::expected" && name != "std::unexpected") return;
        // A function may return a `std::expected` as its value.
        const auto& result = function.type.components.back().arguments.front();
        const auto* declared = texts_.type_at(source_node(result.span, node_kind::type));
        if (declared == nullptr || typed_detail::template_name(facts_, *declared) == name) return;
        const auto returned = written(text.tree(), *value);
        found.push_back({"typed-throws-return", diagnostic_severity::error, span,
            "'" + returned + "' is a '" + type->cpp2 + "', not the '" + result.text +
            "' that this function returns - " +
            (name == "std::expected" ? "write '" + returned + "?' to return its value or its error"
                                     : "write 'throw(error);' to return an error")});
    }
};

}

auto check_typed_throws(const check_input& input, std::vector<diagnostic>& diagnostics) -> void {
    if (input.types == nullptr) return;
    const auto found = checker{input}.check(input.program);
    diagnostics.insert(diagnostics.end(), found.begin(), found.end());
}

}
