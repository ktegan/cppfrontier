// `check_pointer_safety`: cppfront's pointer-safety rules, on the types Clang
// gives the operands in each instantiation.

#include "typed_detail.hpp"

namespace cppfrontier {
namespace {

using typed_detail::token_at;

// A pointer cannot be initialized or assigned null or an integer, and takes
// no arithmetic `+`, `-`, `+=`, `-=`, `++`, `--` or `[]` and no `~`. An
// operator that calls an operator function, as `std::string + p` does, is
// not the pointer's, and a class's iterator is not a pointer, whatever the
// library makes it.
class pointer_checker final {
public:
    explicit pointer_checker(const check_input& input)
        : input_{input}, texts_{input},
          unsafe_blocks_{input.options.experiments.enabled("unsafe") ? ir_detail::unsafe_spans(input.program.declarations)
                                                                     : std::vector<source_span>{}} {}

    auto check() -> std::vector<diagnostic> {
        return texts_.each_declaration(input_.program, [&](const ir_declaration& declaration, bool body,
                                                           std::vector<diagnostic>& found) {
            diagnostics_ = &found;
            typed_detail::declaration_texts(input_, declaration, body,
                [&](const parsed_expression& text, source_span span, scope_point) {
                    unsafe_ = ir_detail::inside_any(unsafe_blocks_, span);
                    typed_detail::visit_nodes(text.tree(), text.tree().root,
                        [&](const expression_text& tree, const expression& node) { check(tree, node, span); });
                });
            unsafe_ = false;
            check_initializers(declaration, body);
        });
    }

private:
    const check_input& input_;
    typed_detail::typed_texts texts_;
    std::vector<diagnostic>* diagnostics_ = nullptr;
    // The spans of the `unsafe` blocks, inside which pointer arithmetic is
    // permitted (experiment `unsafe`), and whether the text checked is in one.
    std::vector<source_span> unsafe_blocks_;
    bool unsafe_ = false;
    std::string arithmetic_message_ = pointer_arithmetic_message(input_.options.experiments.enabled("unsafe"));

    auto report(std::string code, source_span span, std::string message,
                diagnostic_severity severity = diagnostic_severity::error) -> void {
        if (unsafe_ && code == "pointer-arithmetic") return;
        diagnostics_->push_back({std::move(code), severity, span, std::move(message)});
    }

    // `args.argv`, the `char**` member of the runtime's `cpp2::args`, which
    // programs written for upstream index.
    [[nodiscard]] auto is_args_argv(const expression_text& text, const expression& node) const -> bool {
        const auto& value = ungrouped(text.tokens, node);
        if (value.kind != expression_kind::member || value.children.size() != 2 ||
            text.tokens[value.op].text != "." || text.tokens[value.children[1].first].text != "argv") {
            return false;
        }
        const auto* type = texts_.type_at(text, value.children[0]);
        if (type == nullptr) return false;
        auto spelling = std::string_view{type->cpp2};
        if (spelling.starts_with("const ")) spelling.remove_prefix(6);
        return spelling == "cpp2::args";
    }

    [[nodiscard]] auto is_pointer(const expression_text& text, const expression& node) const -> bool {
        const auto* type = texts_.type_at(text, node);
        return type != nullptr && type->pointer && !type->iterator;
    }

    // A pointer, or an array, which decays to one.
    [[nodiscard]] static auto decays(const type_info* type) -> bool {
        return type != nullptr && ((type->pointer && !type->iterator) || type->array);
    }

    // Whether the operator token `op` of `text` calls an operator function.
    [[nodiscard]] auto overloaded(const expression_text& text, std::size_t op) const -> bool {
        return texts_.callee_at(expression_node(text, op, op + 1, node_kind::operator_)).has_value();
    }

    // Whether `node` is null or an integer: `nullptr`, an integer literal or
    // `()`, possibly parenthesized, or another value of type `std::nullptr_t`.
    [[nodiscard]] auto is_null(const expression_text& text, const expression& node) const -> bool {
        const auto& value = ungrouped(text.tokens, node);
        if (value.kind == expression_kind::group && value.children.empty()) return true;
        if (value.kind == expression_kind::literal && value.last == value.first + 1 &&
            text.tokens[value.first].kind == expression_token_kind::number) {
            return detail::integer_literal_value(text.tokens[value.first].text).has_value();
        }
        const auto* type = texts_.type_at(text, value);
        if (type == nullptr) type = texts_.type_at(text, node);
        return type != nullptr && type->cpp2 == "std::nullptr_t";
    }

    auto check(const expression_text& text, const expression& node, source_span span) -> void {
        switch (node.kind) {
        case expression_kind::binary: check_additions(text, node, span); break;
        case expression_kind::assignment: {
            if (node.children.size() != 2 || !is_pointer(text, node.children[0]) || overloaded(text, node.op)) break;
            const auto& op = text.tokens[node.op].text;
            if (op == "+=" || op == "-=") {
                report("pointer-arithmetic", token_at(text, node.op, span), op + arithmetic_message_);
            }
            else if (op == "=" && is_null(text, node.children[1])) {
                report("pointer-null-assignment", token_at(text, node.op, span),
                       op + " - pointer assignment from null or integer is illegal");
            }
            break;
        }
        case expression_kind::postfix: {
            const auto& op = text.tokens[node.op].text;
            if (node.children.size() != 1 || (op != "++" && op != "--" && op != "~") ||
                !is_pointer(text, node.children[0]) || overloaded(text, node.op)) {
                break;
            }
            if (op == "~") {
                report("pointer-bitwise", token_at(text, node.op, span),
                       "~ - pointer bitwise manipulation is illegal - use std::bit_cast to convert to raw bytes first");
            }
            else report("pointer-arithmetic", token_at(text, node.op, span), op + arithmetic_message_);
            break;
        }
        case expression_kind::subscript:
            if (!node.children.empty() && is_pointer(text, node.children[0])) {
                if (is_args_argv(text, node.children[0])) {
                    report("pointer-arithmetic", token_at(text, node.op, span),
                           "[ - 'args.argv' is a pointer, so this is pointer arithmetic, which is illegal - use "
                           "'args[i]', a std::string_view, instead");
                }
                else report("pointer-arithmetic", token_at(text, node.op, span), "[" + arithmetic_message_);
            }
            break;
        case expression_kind::typed_value:
            // `:*int = nullptr`.
            if (node.children.size() == 2 && is_pointer(text, node) && is_null(text, node.children[1])) {
                report_null_initialization(token_at(text, node.children[1].first, span));
            }
            break;
        default: break;
        }
    }

    // What an operand of `+` or `-` is: a pointer or array, which decays to
    // one, an integer, enumeration or other non-floating scalar that offsets
    // one, or anything else, which also stands for an unknown type.
    enum class operand { pointer, offset, other };

    // A string literal is an array also where Clang's text differs, in an interpolation.
    [[nodiscard]] auto operand_of(const expression_text& text, const expression& node) const -> operand {
        if (is_string_literal(text, node)) return operand::pointer;
        const auto* type = texts_.type_at(text, node);
        if (decays(type)) return operand::pointer;
        return type != nullptr && type->scalar && !type->floating ? operand::offset : operand::other;
    }

    // `p + 1`, `1 + p`, `p - q` and `"abc" + 1` in a chain `a + b - c`, of
    // which the left operand of each operator is the chain before it. Any
    // other operands, as a `std::string` and a string literal, call an
    // operator function.
    auto check_additions(const expression_text& text, const expression& node, source_span span) -> void {
        if (node.children.empty()) return;
        auto left = operand_of(text, node.children.front());
        auto literal = is_string_literal(text, node.children.front());
        for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
            const auto op = binary_operator(text.tokens, node, index);
            if (op != "+" && op != "-") return;
            const auto at = node.children[index - 1].last;
            const auto right = operand_of(text, node.children[index]);
            const auto right_literal = is_string_literal(text, node.children[index]);
            const auto pointers = (left == operand::pointer) + (right == operand::pointer);
            const auto arithmetic = !overloaded(text, at) &&
                ((pointers == 1 && (left == operand::offset || right == operand::offset)) ||
                 (pointers == 2 && op == "-"));
            if (arithmetic && pointers == 1 &&
                ((right == operand::pointer && external_call(text, node.children[index])) ||
                 (index == 1 && left == operand::pointer && external_call(text, node.children[0])))) {
                report("pointer-arithmetic", token_at(text, at, span),
                       op + " - offsetting the pointer that a function declared in Cpp1 returns is pointer "
                            "arithmetic, which is illegal - use std::span, as std::span(s).subspan(n) for "
                            "s.data() + n, or opt out with 'unchecked_offset(p, n)'");
            }
            else if (arithmetic) {
                report("pointer-arithmetic", token_at(text, at, span),
                       (literal || right_literal)
                           ? op + " - a string literal is an array, so this is pointer arithmetic, which is illegal - "
                                  "use std::string or std::string_view to concatenate or take a substring"
                           : op + arithmetic_message_);
            }
            left = !arithmetic ? (left == operand::offset && right == operand::offset ? operand::offset : operand::other)
                : pointers == 2 ? operand::offset : operand::pointer;
            literal = arithmetic && pointers == 1 && (literal || right_literal);
        }
    }

    // A call of a function declared outside the unit's files, the translated
    // file and its `.h2` headers, and the runtime, as `s.data()`, whose
    // pointer result, as for `std::from_chars(s.data(), s.data() + n, x)`,
    // programs written for upstream offset; its error suggests `std::span`.
    // A cast, as `unchecked_cast<*int>(p)`, writes the pointer type.
    [[nodiscard]] auto external_call(const expression_text& text, const expression& node) const -> bool {
        const auto& value = ungrouped(text.tokens, node);
        if (value.kind != expression_kind::call) return false;
        const auto callee = texts_.callee_at(expression_node(text, value));
        return callee && !unit_declaration_of(input_, callee->function) &&
            !texts_.known().decl(callee->function).qualified_name.starts_with("cpp2::");
    }

    [[nodiscard]] static auto is_string_literal(const expression_text& text, const expression& node) -> bool {
        const auto& value = ungrouped(text.tokens, node);
        return value.kind == expression_kind::literal && value.first < value.last &&
            text.tokens[value.first].kind == expression_token_kind::string;
    }

    // Whether a constant's value `text` is `nullptr`, an integer literal or
    // `()`, possibly parenthesized.
    [[nodiscard]] static auto null_text(std::string_view text) -> bool {
        const auto trim = [](std::string_view& value) {
            while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) value.remove_prefix(1);
            while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) value.remove_suffix(1);
        };
        trim(text);
        if (text.empty()) return false;
        while (text.size() >= 2 && text.front() == '(' && text.back() == ')') {
            text = text.substr(1, text.size() - 2);
            trim(text);
            if (text.empty()) return true;
        }
        return text == "nullptr" || detail::integer_literal_value(text).has_value();
    }

    auto report_null_initialization(source_span at) -> void {
        report("pointer-null-initialization", at,
               "pointer cannot be initialized to null or int - leave it uninitialized and then set it to a non-null "
               "value when you have one");
    }

    // `value`, the whole initializer of an object of type `type`.
    auto check_initializer(const type_info* type, const parsed_expression& value, source_span fallback) -> void {
        if (type == nullptr || !type->pointer) return;
        const auto* whole = typed_detail::whole(value.tree());
        if (whole != nullptr && is_null(value.tree(), *whole)) {
            report_null_initialization(token_at(value.tree(), whole->first, fallback));
        }
    }

    // The initializers of an object `p: *int = nullptr`, a parameter's or
    // value template parameter's default, and a local's.
    auto check_initializers(const ir_declaration& declaration, bool body) -> void {
        if (declaration.is_generated) return;
        if (declaration.kind == declaration_kind::object && !declaration.body.empty()) {
            const auto* type = texts_.type_at(declaration_node(declaration));
            if (type == nullptr) type = texts_.type_at(lowering_detail::name_node(declaration.span.begin, declaration.name));
            check_initializer(type, declaration.body, declaration.span);
        }
        // A constant `p: *int == nullptr`, whose value is text.
        if (declaration.kind == declaration_kind::object && declaration.alias_begin && null_text(declaration.alias)) {
            const auto* type = texts_.type_at(lowering_detail::name_node(declaration.span.begin, declaration.name));
            if (type != nullptr && type->pointer) {
                auto at = source_span{*declaration.alias_begin, *declaration.alias_begin};
                at.end.column += 1;
                report_null_initialization(at);
            }
        }
        for (const auto& parameter : declaration.parameters) {
            if (parameter.default_value.empty()) continue;
            auto span = parameter.name_span;
            if (parameter.type.written() && span.end < parameter.type.span.end) span.end = parameter.type.span.end;
            check_initializer(texts_.type_at(lowering_detail::source_node(span, node_kind::parameter)),
                              parameter.default_value, parameter.name_span);
        }
        for (const auto& parameter : declaration.template_parameters) {
            if (parameter.default_value.empty()) continue;
            check_initializer(texts_.type_at(lowering_detail::name_node(parameter.name_span.begin, parameter.name)),
                              parameter.default_value, parameter.name_span);
        }
        if (!body) return;
        ir_detail::visit_statements(declaration.function_statements->statements, [&](const statement& value) {
            if (value.kind == statement_kind::block) {
                for (const auto& parameter : value.as<statement::block_form>().parameters) {
                    if (parameter.initializer.empty()) continue;
                    check_initializer(texts_.type_at(lowering_detail::name_node(parameter.value.name_span.begin,
                                                                                 parameter.value.name)),
                                      parameter.initializer, parameter.value.name_span);
                }
                return;
            }
            if (value.kind != statement_kind::declaration_statement) return;
            const auto& declared = value.as<statement::declaration_form>().declaration;
            if (!declared || declared->kind != declaration_kind::object || declared->is_alias ||
                declared->initializer.empty()) {
                return;
            }
            check_initializer(texts_.type_at(lowering_detail::source_node(value.span, node_kind::local)),
                              declared->initializer, value.span);
        });
    }
};

}  // namespace

auto check_pointer_safety(const check_input& input, std::vector<diagnostic>& diagnostics) -> void {
    if (input.types == nullptr) return;
    auto found = pointer_checker{input}.check();
    diagnostics.insert(diagnostics.end(), std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
}

}  // namespace cppfrontier
