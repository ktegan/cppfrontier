// `check_comparisons`: comparison chains and folds, and the operands of `is`
// and `as`, which read no types: check/operand_types.cpp checks operands by
// their types.

#include "safety_detail.hpp"

namespace cppfrontier::safety_detail {

namespace {

// A comparison chain must be all `<` and `<=`, all `>` and `>=`, or all `==`,
// and a fold over a comparison is rejected. A type is no operand of `is`,
// `as` or a comparison.
class comparison_checker final {
public:
    comparison_checker(const scope_model& scopes, std::vector<diagnostic>& diagnostics)
        : scopes_{scopes}, diagnostics_{diagnostics} {}

    auto check(const parsed_expression& text, source_span span, scope_point point) -> void {
        located_ = &text;
        check(text.tree(), text.tree().root, span, point);
        located_ = nullptr;
    }

private:
    // `member`: `node` is the name after `x.`.
    auto check(const expression_text& text, const expression& node, source_span span,
               scope_point point, bool member = false) -> void {
        if (node.kind == expression_kind::binary && node.children.size() > 1) {
            auto kinds = std::string{};
            for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
                const auto op = binary_operator(text.tokens, node, index);
                kinds += comparison_kind(op);
            }
            const auto has = [&](char kind) { return kinds.find(kind) != std::string::npos; };
            const auto* message = kinds.size() < 2 ? nullptr
                : has('n') ? "!= comparisons cannot appear in a comparison chain"
                : kinds.find_first_not_of(kinds.front()) != std::string::npos
                ? "a comparison chain must be all < and <=, all > and >=, or all ==" : nullptr;
            if (!has('\0') && message != nullptr) {
                diagnostics_.push_back({"comparison-chain", diagnostic_severity::error,
                    span_of(node.first, span),
                    message});
            }
        }
        // `(xs < ...)` and `(xs == ...)` compare the `bool` result of one
        // comparison with the next element, which is no comparison chain.
        if (node.kind == expression_kind::fold && !node.children.empty()) {
            const auto left = node.op < node.children.front().first;
            const auto at = left ? node.op + 1 : node.children.front().last;
            auto op = std::string{};
            for (auto index = at; index < (left ? node.children.front().first : node.op); ++index) {
                op += text.tokens[index].text;
            }
            if (comparison_kind(op) != '\0') {
                diagnostics_.push_back({"comparison-fold", diagnostic_severity::error,
                    span_of(at, span),
                    "a fold over '" + op + "' compares the bool result of one comparison with "
                    "the next element, which is unsafe - fold a test of each element, as "
                    "'(... && (xs " + op + " n))'"});
            }
        }
        if (node.kind == expression_kind::is_as && text.tokens[node.op].text == "as") {
            check_type_operand_of_as(text, node.children[0], span, point);
            check_bare_type_marker(text, node.children[1], "as", span, point);
        }
        if (node.kind == expression_kind::is_as && text.tokens[node.op].text == "is") {
            check_type_subject(text, node.children[0], node.children[1], span, point);
        }
        if (node.kind == expression_kind::inspect) {
            for (auto index = std::size_t{2}; index < node.children.size(); ++index) {
                check_type_subject_alternative(text, node.children[0], node.children[index],
                                               span, point);
            }
        }
        if (node.kind == expression_kind::pattern_test) {
            check_type_subject_alternative(text, node.children[0], node.children[1], span, point);
        }
        if (node.kind == expression_kind::name && !member) {
            check_object_template_arguments(text, node, span, point);
        }
        if (node.kind == expression_kind::literal) {
            for (auto index = node.first; index < node.last; ++index) {
                if (text.tokens[index].kind != expression_token_kind::string) continue;
                // A nested literal is located only where it is reported.
                const auto at = path_.empty() ? span_of(index, span) : span;
                const auto nested = interpolated_expressions(text.tokens[index].text);
                for (auto ordinal = std::size_t{0}; ordinal < nested.size(); ++ordinal) {
                    const auto interpolated = parse_expression_text(nested[ordinal]);
                    path_.insert(path_.end(), {index, ordinal});
                    check(interpolated, interpolated.root, at, point);
                    path_.resize(path_.size() - 2);
                }
            }
        }
        for (auto index = std::size_t{0}; index < node.children.size(); ++index) {
            check(text, node.children[index], span, point,
                  node.kind == expression_kind::member && index == 1);
        }
    }


    // The spelling of the name `node`, with a space after a `type` marker.
    static auto spelled_name(const expression_text& text, const expression& node) -> std::string {
        auto result = std::string{};
        for (auto index = node.first; index < node.last; ++index) {
            result += text.tokens[index].text;
            if (text.tokens[index].type_marker) result += ' ';
        }
        return result;
    }

    // `T is 0`: a value after `is` whose subject is visibly a type.
    auto check_type_subject(const expression_text& text, const expression& subject,
                            const expression& pattern, source_span span, scope_point point)
        -> void {
        if (!point.valid()) return;
        if (pattern.kind == expression_kind::sequence) {
            check_bare_type_marker(text, pattern, "is", span, point);
            check_value_after_is(text, pattern, span, point);
            return;
        }
        // `x is (T)`: a parenthesized type is no value.
        if (pattern.kind == expression_kind::group && pattern.children.size() == 1 &&
            is_type_subject(text.tokens, pattern.children.front(), scopes_, point)) {
            const auto name = spelled_name(text, pattern.children.front());
            diagnostics_.push_back({"type-as-operand", diagnostic_severity::error,
                span_of(pattern.children.front().first, span),
                "'" + name + "' is a type, not a value - to test the type, write 'is " + name +
                "' without parentheses"});
            return;
        }
        if (!is_type_subject(text.tokens, subject, scopes_, point)) return;
        diagnostics_.push_back({"type-subject-value", diagnostic_severity::error,
            span_of(pattern.first, span),
            "'" + spelled_name(text, subject) + "' is a type, so it cannot be tested "
            "against a value - after 'is', write a type, a template or a concept"});
    }

    // `T as U`: a subject that is visibly a type has no value to convert.
    auto check_type_operand_of_as(const expression_text& text, const expression& subject,
                                  source_span span, scope_point point) -> void {
        if (!point.valid() || !is_type_subject(text.tokens, subject, scopes_, point)) return;
        diagnostics_.push_back({"type-subject-value", diagnostic_severity::error,
            span_of(subject.first, span),
            "'" + spelled_name(text, subject) + "' is a type, so it has no value to "
            "convert - 'as' converts a value"});
    }

    // `x is type`, `x as type`: the `type` marker without the dependent
    // type-id it marks, unless a declaration names a type `type`.
    auto check_bare_type_marker(const expression_text& text, const expression& operand,
                                std::string_view keyword, source_span span,
                                scope_point point) -> void {
        if (!point.valid() || operand.last != operand.first + 1 ||
            text.tokens[operand.first].text != "type" || scopes_.lookup("type", point) != nullptr ||
            !scopes_.lookup_cpp1("type", point).empty() || scopes_.in_unseen_base("type", point)) {
            return;
        }
        diagnostics_.push_back({"bare-type-marker", diagnostic_severity::error,
            span_of(operand.first, span),
            "'type' marks the dependent type-id after it, as in '" + std::string{keyword} +
            " type T::x', so it is no type alone - after '" + std::string{keyword} +
            "', write a type"});
    }

    // `a<b>(c)`: template arguments after a name that names an object, which
    // is no template, where Cpp1 reads `(a < b) > (c)`, unless a base not
    // declared here is searched first or the object holds a generic function
    // expression, whose `operator()` the arguments are for.
    auto check_object_template_arguments(const expression_text& text, const expression& name,
                                         source_span span, scope_point point) -> void {
        if (!point.valid()) return;
        auto spelling = std::string{};
        auto index = name.first;
        for (; index < name.last && text.tokens[index].text != "<"; ++index) {
            const auto& value = text.tokens[index];
            if (value.kind != expression_token_kind::identifier && value.text != "::") return;
            spelling += value.text;
        }
        if (index == name.last || index == name.first) return;
        const auto* found = scopes_.lookup(spelling, point);
        if (found != nullptr) found = scopes_.resolve(*found);
        using kind = scope_model::entry_kind;
        // A base of Cpp1 code may declare a template of the name.
        if (found == nullptr || found->is_template || scopes_.has_operator_call_template(*found) ||
            (spelling.find("::") == std::string::npos && scopes_.in_unseen_base(spelling, point)) ||
            (found->kind != kind::object && found->kind != kind::parameter &&
             found->kind != kind::statement_parameter)) {
            return;
        }
        diagnostics_.push_back({"object-template-arguments", diagnostic_severity::error,
            span_of(index, span),
            "'" + spelling + "' is a value, not a template, so it takes no template arguments - "
            "'<' after a name begins a template argument list when a '>' closes it"});
    }

    // `x is y`: a name after `is` is a type-id, so one that names an object,
    // a parameter, a value template parameter or a function declared here,
    // also on a Cpp1 line, does not compile.
    auto check_value_after_is(const expression_text& text, const expression& pattern,
                              source_span span, scope_point point) -> void {
        auto name = std::string{};
        for (auto index = pattern.first; index < pattern.last; ++index) {
            const auto& value = text.tokens[index];
            if (value.kind != expression_token_kind::identifier && value.text != "::") return;
            name += value.text;
        }
        const auto* found = scopes_.lookup(name, point);
        if (found != nullptr) found = scopes_.resolve(*found);
        using kind = scope_model::entry_kind;
        if (found == nullptr) {
            const auto cpp1 = scopes_.lookup_cpp1(name, point);
            if (!cpp1.empty() && std::ranges::all_of(cpp1, [](const auto* value) {
                    return value->kind == kind::object || value->kind == kind::function;
                })) {
                found = cpp1.front();
            }
        }
        if (found == nullptr || (found->kind != kind::object && found->kind != kind::parameter &&
                                 found->kind != kind::statement_parameter &&
                                 found->kind != kind::function &&
                                 (found->kind != kind::template_parameter ||
                                  found->type.empty()))) {
            return;
        }
        // `T: C` with `C` declared elsewhere may be a type that a concept constrains.
        if (found->kind == kind::template_parameter && found->type.kind == type_kind::name &&
            scopes_.lookup(found->type.text, point) == nullptr) {
            return;
        }
        diagnostics_.push_back({"value-after-is", diagnostic_severity::error,
            span_of(pattern.first, span),
            "'" + name + "' is a " + (found->kind == kind::function ? "function" : "value") +
            ", but a name after 'is' is a type - write 'is (" + name + ")' to test against it"});
    }

    // An alternative's patterns, as `check_type_subject`, and its bindings:
    // a type subject has no value to bind or take apart.
    auto check_type_subject_alternative(const expression_text& text, const expression& subject,
                                        const expression& alternative, source_span span,
                                        scope_point point) -> void {
        const auto parts = inspect_alternative_of(text.tokens, alternative);
        for (const auto* pattern : parts.patterns) {
            if (!parts.wildcard) check_type_subject(text, subject, *pattern, span, point);
        }
        const auto* bound = parts.destructuring != nullptr ? parts.destructuring : parts.binding;
        if (bound == nullptr || !point.valid() ||
            !is_type_subject(text.tokens, subject, scopes_, point)) {
            return;
        }
        diagnostics_.push_back({"type-subject-value", diagnostic_severity::error,
            span_of(bound->first, span),
            "'" + spelled_name(text, subject) + "' is a type, so it has no value to " +
            (bound == parts.binding ? "bind" : "take apart") + " - remove the " +
            (bound == parts.binding ? "'as' binding" : "destructuring")});
    }


    static auto spelled(const expression_text& text, const expression& node) -> std::string {
        auto result = std::string{};
        const auto word = [](char value) {
            return std::isalnum(static_cast<unsigned char>(value)) != 0 || value == '_';
        };
        for (auto index = node.first; index < node.last; ++index) {
            // A capture or function expression as written, `x$` for `_0`.
            const auto* rewritten = text.rewritten_at(index);
            const auto& token = rewritten != nullptr ? rewritten->written : text.tokens[index].text;
            // Adjacent string literals, `"a" "b"`, are spelled apart, and so
            // is a word after an operand, `(x) as T` or `x$ as T`.
            if (!result.empty() && !token.empty() &&
                ((word(token.front()) &&
                  (word(result.back()) ||
                   std::string_view{")]$\"'"}.find(result.back()) != std::string_view::npos)) ||
                 (index > node.first &&
                  text.tokens[index - 1].kind == expression_token_kind::string &&
                  text.tokens[index].kind == expression_token_kind::string))) {
                result += ' ';
            }
            result += token;
        }
        return result;
    }

    const scope_model& scopes_;
    std::vector<diagnostic>& diagnostics_;
    // The text being checked, which locates its tokens, and the path from it
    // to the interpolation being checked, as a mention's path.
    const parsed_expression* located_ = nullptr;
    std::vector<std::size_t> path_;

    // Where token `token` of the text or interpolation being checked is.
    auto span_of(std::size_t token, source_span span) const -> source_span {
        if (located_ == nullptr) return span;
        if (path_.empty()) return token_span(*located_, token, span);
        auto path = path_;
        path.push_back(token);
        return interpolated_span(*located_, path).value_or(span);
    }

    // Where the tokens [first, last) of the text or interpolation being checked are.
    auto span_of(std::size_t first, std::size_t last, source_span span) const -> source_span {
        return {span_of(first, span).begin, span_of(last - 1, span).end};
    }
};

}  // namespace

auto check_comparisons(const ir_program& program, const scope_model& scopes,
                       std::vector<diagnostic>& diagnostics) -> void {
    auto checker = comparison_checker{scopes, diagnostics};
    visit_texts(program, scopes, [&](const parsed_expression& text, source_span span, scope_point point) {
        checker.check(text, span, point);
    });
}

}  // namespace cppfrontier::safety_detail
