#include <cppfrontier/pipeline.hpp>

#include "cpp1_text.hpp"
#include "parser_context.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace cppfrontier {

namespace {

// The struct a function with named return values returns, named as upstream
// does. Empty for an operator that has no such name.
auto named_return_struct_name(std::string_view function) -> std::string {
    if (!function.starts_with("operator")) return std::string{function} + "_ret";
    if (function == "operator()") return "operator_call_ret";
    if (function == "operator[]") return "operator_subscript_ret";
    if (function == "operator*") return "operator_dereference_ret";
    return {};
}

auto is_keyword(const token& value, std::string_view text) -> bool {
    return value.kind == token_kind::keyword && value.text == text;
}

class declaration_parser final {
public:
    declaration_parser(const source_text& source, token_list& tokens,
                       std::vector<diagnostic>& diagnostics, const parse_options& options)
        : context_{source, tokens, diagnostics, options.trace, &options.replacements,
                   &options.experiments},
          tokens_{tokens} {}

    auto parse() -> ast {
        auto tree = ast{};
        while (!at_eof()) {
            const auto before = index_;
            if (context_.diagnose_misplaced_access(index_) ||
                context_.diagnose_cpp1_specifier(index_)) {
                ++index_;
            }
            if (is_keyword(token_at(index_), "this") &&
                (token_at(index_ + 1).text == ":" || token_at(index_ + 1).text == ":=")) {
                add_diagnostic("invalid-base", token_at(index_).span,
                               "'this: Base' declares a base subobject, which only a type can "
                               "have, not a namespace");
                skip_member(index_);
                continue;
            }
            if (!consume_declaration(tree)) {
                if (token_at(index_).text == ";") diagnose_empty_declaration();
                else if (token_at(index_).text == "}") {
                    add_diagnostic("unmatched-close-brace", token_at(index_).span,
                                   "closing } does not match a prior {");
                }
                else {
                    add_diagnostic("unexpected-token", token_at(index_).span,
                                   "token does not begin a declaration" +
                                       cpp1_hint(index_));
                    // A bracketed group is skipped whole, so its closer is not stray.
                    if (const auto close = detail::is_open_bracket(token_at(index_).text)
                            ? matching_token(index_) : std::nullopt) {
                        index_ = *close;
                    }
                }
                ++index_;
            }
            if (index_ == before) ++index_;
        }
        return tree;
    }

    [[nodiscard]] auto binding_operators() const -> const std::vector<source_span>& {
        return context_.binding_operators();
    }

private:
    // A hint for `int g()` or `struct X`, which look like Cpp1, after Cpp2
    // code on their line.
    auto cpp1_hint(std::size_t position) const -> std::string {
        const auto& at = token_at(position);
        const auto cpp1 = position > 0 &&
            tokens_[position - 1].span.end.line == at.span.begin.line &&
            (at.kind == token_kind::identifier || at.kind == token_kind::keyword) &&
            position + 1 < tokens_.size() && tokens_[position + 1].kind == token_kind::identifier;
        return cpp1 ? " - a Cpp1 declaration begins a line of its own" : "";
    }

    auto token_at(std::size_t position) const -> const token& {
        return context_.token_at(position);
    }

    // A function expression's name stands for a member that begins with ':',
    // where a function expression does not begin; the declaration generated
    // for one has its ':' after the name.
    auto is_unnamed_member(std::size_t position) const -> bool {
        return is_function_expression_name(token_at(position).text) &&
            (position + 1 >= context_.token_count() || token_at(position + 1).text != ":");
    }

    auto at_eof() const -> bool {
        return index_ >= context_.token_count() - 1;
    }

    auto add_diagnostic(std::string_view code, source_span span, std::string_view message) -> void {
        context_.add_diagnostic(code, diagnostic_severity::error, span, message);
    }

    auto diagnose_cpp1_auto(const token& value, std::string_view name,
                            std::string_view replacement) -> void {
        add_diagnostic("cpp1-auto-type", value.span,
            "Cpp2 writes deduced types as '" + std::string{replacement} +
            "'; remove the explicit 'auto' on '" + std::string{name} + "'");
    }

    auto syntax_text(std::size_t begin, std::size_t end) const -> std::string {
        return context_.syntax_text(begin, end);
    }

    auto matching_token(std::size_t open) const -> std::optional<std::size_t> {
        return parser_detail::bracket_close(tokens_, open, context_.token_count());
    }

    // Reports and skips a destructuring declaration, a `defer` statement or an
    // `unsafe` block where a declaration or function body is expected
    // (experiments `destructuring`, `defer`).
    auto skip_misplaced_statement() -> bool {
        if (at_eof()) return false;
        const auto& current = token_at(index_);
        if (context_.experiment_enabled("destructuring") &&
            parser_detail::destructuring_names_end(tokens_, index_)) {
            add_diagnostic("destructuring-scope", current.span,
                           "a destructuring declaration must be in a function body");
            skip_declaration();
            return true;
        }
        if (current.kind != token_kind::identifier) return false;
        const auto& next = token_at(index_ + 1);
        if (current.text == "defer" && context_.experiment_enabled("defer") &&
            next.text != ":" && next.text != ":=") {
            add_diagnostic("defer-scope", current.span,
                           "a defer statement must be inside a function body");
        }
        else if (current.text == "unsafe" && !current.escaped_identifier && next.text == "{") {
            add_diagnostic("unsafe-scope", current.span,
                           "an unsafe block must be inside a function body");
        }
        else {
            return false;
        }
        if (next.text == "{") {
            const auto close = matching_token(index_ + 1);
            index_ = close ? *close + 1 : context_.token_count() - 1;
        }
        else {
            skip_declaration();
        }
        return true;
    }

    auto skip_declaration() -> void { skip_member(index_); }

    // Whether a member begins a statement rather than a declaration: at a
    // statement keyword, `static_assert`, `++`, `--`, `::` or a dereference
    // `p*`, or at a name that a call, subscript, member, scope or an operator
    // other than `=` follows. `name = value` reads as a declaration missing its
    // ':', except after a statement.
    auto begins_member_statement(bool after_statement) const -> bool {
        if (at_eof()) return false;
        const auto& current = token_at(index_);
        constexpr auto keywords = std::array<std::string_view, 8>{
            "return", "break", "continue", "throw", "if", "while", "do", "for"};
        if (current.kind == token_kind::keyword && !current.escaped_identifier) {
            return std::ranges::find(keywords, current.text) != keywords.end();
        }
        if (current.text == "static_assert" || current.text == "++" || current.text == "--" || current.text == "::" ||
            current.kind == token_kind::pointer_dereference) {
            return true;
        }
        if (!is_declaration_name(current)) return false;
        constexpr auto continuations = std::array<std::string_view, 18>{
            "(", "[", ".", "::", "->", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=",
            ">>=", "<<", "++", "--"};
        return std::ranges::find(continuations, token_at(index_ + 1).text) != continuations.end() ||
            (after_statement && token_at(index_ + 1).text == "=");
    }

    // A member that does not begin with a name. An escaped name, as the
    // enumerator `__identifier__delete;`, or a word Cpp1 reserves that has no
    // `cpp2_` spelling, as the enumerator `template;`, is a Cpp1 keyword, and
    // a fundamental type alias, as the enumerator `u8;`, is a keyword.
    auto diagnose_member_name() -> void {
        const auto& word = token_at(index_);
        if (word.kind == token_kind::identifier && !word.escaped_identifier &&
            is_fundamental_type_keyword(word.text)) {
            add_diagnostic("cpp1-keyword-name", word.span,
                           "'" + word.text + "' is a fundamental type, so it cannot be declared "
                           "as a name");
        }
        else if (!word.escaped_identifier &&
                 (word.kind != token_kind::identifier || !is_cpp1_reserved_name(word.text) ||
                  is_escapable_cpp1_name(word.text))) {
            // `: B;` names a base without `this`.
            const auto& after = token_at(index_ + 1);
            add_diagnostic("invalid-member-start", word.span,
                           word.text == ":" && is_declaration_name(after)
                               ? "a base is declared as 'this: " + after.text + " = ();'"
                               : std::string{"member declaration must begin with a name"});
        }
        else {
            add_diagnostic("cpp1-keyword-name", word.span, word.text == "that"
                ? "'that' names the source object of a copy or move, so it cannot be "
                  "declared as a name"
                : "'" + word.text + "' is a Cpp1 keyword, so it cannot be declared as a name");
        }
    }

    // An operator Cpp2 cannot declare is diagnosed and skipped, through its
    // body: a Cpp1 conversion function `operator T`, `operator new`,
    // `operator delete`, `operator co_await`, and a literal operator `operator "" _x`.
    auto skip_unsupported_operator() -> bool {
        const auto& name = token_at(index_);
        if (at_eof() || name.escaped_identifier) return false;
        const auto& next = token_at(index_ + 1);
        if (name.text.starts_with("operator\"\"") || (name.text == "operator" && next.text == "\"\"")) {
            auto suffix = name.text == "operator" ? next.text.substr(2) : name.text.substr(10);
            if (suffix.empty()) suffix = token_at(index_ + 2).text;
            add_diagnostic("unsupported-operator", name.span,
                           "a literal operator 'operator\"\" " + suffix +
                               "' cannot be declared in Cpp2 code; declare it in Cpp1 code");
        }
        else if (name.text == "operator" &&
                 (next.text == "new" || next.text == "delete" || next.text == "co_await")) {
            add_diagnostic("unsupported-operator", name.span,
                           "'operator " + next.text + "' cannot be declared in Cpp2 code; "
                           "declare it in Cpp1 code");
        }
        else if (name.text.starts_with("operator") &&
                 (name.text.size() == 8 || !detail::is_identifier_continue(name.text[8])) &&
                 (next.kind == token_kind::identifier || next.kind == token_kind::keyword)) {
            // `operator T`, also `operator *T` to a pointer type.
            add_diagnostic("conversion-function", name.span,
                           "conversion functions such as 'operator " + name.text.substr(8) +
                           next.text + "' are not supported; use a named function, or a "
                           "converting constructor 'operator=: (implicit out this, value: "
                           "From)' in the target type");
        }
        else {
            return false;
        }
        const auto end = context_.token_count() - 1;
        index_ = context_.find_top_level(index_, end,
            parser_detail::angle_rule::expression, [&](std::size_t position) {
                return token_at(position).text == ";" || token_at(position).text == "{";
            });
        if (index_ < end && token_at(index_).text == "{") {
            index_ = matching_token(index_).value_or(end - 1) + 1;
        }
        else if (index_ < end && token_at(index_).text == ";") {
            ++index_;
        }
        return true;
    }

    auto consume_name(declaration& output) -> bool {
        if (at_eof() || !is_declaration_name(token_at(index_))) return false;
        output.name = token_at(index_).text;
        ++index_;
        return true;
    }

    auto consume_type(declaration& output) -> void {
        if (at_eof() || !parser_detail::is_type_start(tokens_, index_)) return;
        const auto begin = index_;
        // A type that does not parse ends with its declaration's `;` or `=`.
        const auto limit = value_end(begin, [&](std::size_t position) {
            const auto& text = token_at(position).text;
            return text == "=" || text == "==" || text == "{" || text == "}";
        });
        index_ = parser_detail::type_end(tokens_, begin, limit,
                                         context_.experiment_enabled("type-operators"));
        // `this: Ts...` declares a pack of bases.
        output.type = context_.syntax_type(begin, index_, output.name == "this");
    }

    // `name: final type` declares a type that cannot be derived from. A
    // `final` before a metafunction, a template parameter list or another
    // type word is reported and read past.
    auto consume_final(declaration& output) -> void {
        if (at_eof() || token_at(index_).kind != token_kind::identifier ||
            token_at(index_).text != "final" || index_ + 1 >= context_.token_count()) {
            return;
        }
        const auto& next = token_at(index_ + 1);
        if (is_keyword(next, "type")) {
            output.is_final = true;
            ++index_;
            return;
        }
        if (next.text != "@" && next.text != "<" && next.kind != token_kind::identifier &&
            next.kind != token_kind::keyword) {
            return;
        }
        // `final<int>` not followed by `type` names a template.
        if (next.text == "<") {
            const auto close =
                parser_detail::angle_close(tokens_, index_ + 1, context_.token_count());
            if (close && *close + 1 < context_.token_count() &&
                !is_keyword(token_at(*close + 1), "type")) {
                return;
            }
        }
        add_diagnostic("misplaced-final", token_at(index_).span,
                       "'final' marks a type, and is written right before 'type', as "
                       "'S: @value <T> final type'");
        ++index_;
        if (next.text == "<" && output.template_parameters.empty()) {
            consume_template_parameters(output);
        }
        consume_final(output);
    }

    // `name: lazy type = init` declares an object initialized on first use
    // (experiment `lazy`); `lazy` followed by anything but a type is a type name.
    auto consume_lazy(declaration& output) -> void {
        if (!at_eof() && context_.experiment_enabled("lazy") &&
            token_at(index_).kind == token_kind::identifier && token_at(index_).text == "lazy" &&
            parser_detail::is_type_start(tokens_, index_ + 1)) {
            output.is_lazy = true;
            ++index_;
        }
    }

    auto diagnose_lazy(const declaration& output) -> void {
        if (!output.is_lazy) return;
        if (output.type.is_wildcard()) {
            add_diagnostic("lazy-type", output.span, "a lazy object must have a declared type");
        }
        else if (!output.body || !output.alias.empty()) {
            add_diagnostic("lazy-initializer", output.span,
                           "a lazy object must have an '=' initializer");
        }
    }

    auto consume_template_parameters(declaration& output) -> bool {
        return context_.template_parameters(index_, output.template_parameters);
    }

    auto is_contract_start(std::size_t position) const -> bool {
        const auto& current = token_at(position);
        return current.kind == token_kind::identifier &&
            (current.text == "pre" || current.text == "post") &&
            position + 1 < context_.token_count() &&
            (token_at(position + 1).text == "(" || token_at(position + 1).text == "<");
    }

    // `pre<group, flags...>(condition, message)` or `post(...)` after a signature.
    auto consume_contract(declaration& output) -> bool {
        auto contract = function_contract{};
        contract.is_post = token_at(index_).text == "post";
        if (!context_.contract(index_, contract, contract.is_post ? &contract.captures : nullptr)) {
            return false;
        }
        output.contracts.push_back(std::move(contract));
        return true;
    }

    // After its parameters, a function declares `throws` or `noexcept`, then `->` and its
    // return type, then its contracts, each part but a contract at most once.
    // `part` is the part at the current token, numbered in that order.
    auto in_signature_order(const declaration& output, int& last, int part) -> bool {
        constexpr auto contract_part = 3;
        if (part != 2 && output.kind != declaration_kind::function) {
            context_.diagnose_function_only(index_);
            return false;
        }
        if (part > last || (part == last && part == contract_part)) {
            last = part;
            return true;
        }
        add_diagnostic("signature-order", token_at(index_).span,
                       "'" + token_at(index_).text + "' is out of order - a function's "
                       "parameters are followed by 'throws' or 'noexcept', then '->' and the return type, "
                       "then the contracts");
        return false;
    }
    auto signature_part() const -> int { return signature_part_at(index_); }
    auto signature_part_at(std::size_t position) const -> int {
        const auto& text = token_at(position).text;
        return detail::is_exception_specifier(text) ? 1 : text == "->" ? 2 : is_contract_start(position) ? 3 : 0;
    }

    // As upstream, a destructor, move or swap function is noexcept, so it
    // cannot be declared `throws`.
    auto consume_throws(declaration& output) -> void {
        output.throws = true;
        const auto& parameters = output.parameters;
        const auto that_second = parameters.size() == 2 && parameters[1].name == "that";
        if ((output.name == "operator=" && parameters.size() == 1 &&
             parameters[0].name == "this" && parameters[0].passing == passing_style::move) ||
            (output.name == "operator=" && that_second &&
             parameters[1].passing == passing_style::move) ||
            (output.name == "swap" && that_second)) {
            add_diagnostic("throws-noexcept-function", token_at(index_).span,
                "a destructor, move or swap function is noexcept, so it cannot be declared "
                "'throws'");
        }
        ++index_;
        if (!at_eof() && token_at(index_).text == "(") consume_error_type(output);
    }

    // Experiment `checked-noexcept`: `noexcept`, which takes no condition.
    auto consume_noexcept(declaration& output) -> void {
        output.is_noexcept = context_.experiment_enabled("checked-noexcept");
        if (!output.is_noexcept) {
            add_diagnostic("experiment-form", token_at(index_).span,
                           parser_detail::experiment_message("noexcept", "a signature", "checked-noexcept"));
        }
        ++index_;
        if (at_eof() || token_at(index_).text != "(") return;
        if (output.is_noexcept) {
            add_diagnostic("noexcept-condition", token_at(index_).span,
                           "'noexcept' takes no condition: it declares that nothing leaves the function by an exception");
        }
        const auto close = matching_token(index_);
        index_ = close ? *close + 1 : index_ + 1;
    }

    // Experiment `typed-throws`: the `(E)` of `throws(E)`.
    auto consume_error_type(declaration& output) -> void {
        const auto open = index_;
        const auto enabled = context_.experiment_enabled("typed-throws");
        if (!enabled) {
            add_diagnostic("experiment-form", token_at(open - 1).span,
                           parser_detail::experiment_message("throws(E)", "a signature", "typed-throws"));
        }
        ++index_;
        auto error = declaration{};
        consume_type(error);
        const auto close = matching_token(open);
        if (enabled && (error.type.is_wildcard() || error.type.is_void() || !close || index_ != *close)) {
            add_diagnostic("typed-throws-signature", token_at(open).span,
                           "'throws(E)' names the one error type of the function");
            error.type = {};
        }
        if (close) index_ = *close + 1;
        output.throws = false;
        if (enabled) output.error_type = std::move(error.type);
    }

    // The function returns `std::expected<T, E>` for `throws(E) -> T`, and
    // `std::expected<void, E>` without `->`.
    auto apply_error_type(declaration& output) -> void {
        if (output.error_type.empty()) return;
        const auto problem = std::string_view{
            output.name == "main" ? "'main', which has no caller to deal with it"
            : output.name == "operator=" ? "a constructor, an assignment or a destructor, which returns no value"
            : !output.named_returns.empty() ? "a function with named return values"
            : output.deduction == return_deduction::by_forwarding_typed ||
                    output.deduction == return_deduction::by_forwarding ||
                    output.deduction == return_deduction::by_forwarding_ref
                ? "a function that returns by 'forward', since a std::expected holds no reference"
            : output.deduction != return_deduction::none || (!output.type.empty() && output.type.is_wildcard())
                ? "a function with a deduced return type"
            : std::ranges::any_of(output.contracts, [](const auto& value) { return value.is_post; })
                ? "a function with a postcondition"
                : ""};
        if (!problem.empty()) {
            add_diagnostic("typed-throws-signature", output.error_type.span,
                           "'throws(E)' cannot declare " + std::string{problem});
            output.error_type = {};
            return;
        }
        auto value = output.type.empty() ? parse_type("void") : std::move(output.type);
        const auto end = value.written() ? value.span.end : output.error_type.span.end;
        output.type = parse_type("std::expected<int, int>");
        output.type.span = {output.error_type.span.begin, end};
        output.type.text = "std::expected<" + value.text + ", " + output.error_type.text + ">";
        output.type.components.back().arguments = {std::move(value), output.error_type};
    }

    // Whether the function returns nothing on success.
    static auto succeeds_with_nothing(const declaration& output) -> bool {
        return !output.error_type.empty() &&
            output.type.components.back().arguments.front().is_void();
    }

    // `return;` and the end of the body of a function that returns nothing on
    // success return the `std::expected`.
    auto return_success(declaration& output) -> void {
        const auto success = [&](source_span span) {
            auto result = std::make_unique<statement>(statement_kind::return_statement);
            result->span = span;
            result->as<statement::expression_form>().text = context_.expression("()");
            return result;
        };
        auto& statements = output.block_body->statements;
        for_each_return(statements, [&](statement& current, bool valued) {
            if (!valued) current.as<statement::expression_form>().text = context_.expression("()");
        });
        if (statements.empty() || statements.back()->kind != statement_kind::return_statement) {
            const auto end = output.block_body->span.end;
            statements.push_back(success({end, end}));
        }
    }

    auto consume_requires(declaration& output) -> bool {
        if (at_eof() || !is_keyword(token_at(index_), "requires")) return false;
        ++index_;
        const auto begin = index_;
        const auto stop = [&](std::size_t position) {
            const auto& text = token_at(position).text;
            return text == "=" || text == "==" || text == ";" || text == "}" ||
                is_keyword(token_at(position), "else") ||
                (text == "{" && !parser_detail::is_requires_body(tokens_, position)) ||
                signature_part_at(position) != 0;
        };
        auto unclosed = std::optional<std::size_t>{};
        index_ = context_.find_top_level(begin, context_.token_count() - 1,
            parser_detail::angle_rule::expression, stop,
            [&](std::size_t open) { if (!unclosed) unclosed = open; });
        // A constraint with a `(` left open ends where the declaration goes on.
        if (unclosed && token_at(*unclosed).text == "(") {
            add_diagnostic("unmatched-open-parenthesis", token_at(*unclosed).span, "expected ')'");
            index_ = context_.find_top_level(*unclosed + 1,
                context_.token_count() - 1, parser_detail::angle_rule::expression, stop);
            output.requires_clause =
                context_.expression(syntax_text(begin, index_), token_at(begin).span.begin);
            return true;
        }
        if (index_ == begin) {
            add_diagnostic("missing-requires-clause", token_at(index_).span,
                           "expected a constraint after 'requires'");
            return false;
        }
        output.requires_clause =
            context_.expression(syntax_text(begin, index_), token_at(begin).span.begin);
        // Each declaration of the template would have its own lambda, so they
        // would declare different templates. An inspect and a for-comprehension
        // lower to lambdas.
        auto has_lambda = false;
        for (auto position = begin; position < index_; ++position) {
            const auto keyword = [&](std::string_view word) {
                return token_at(position).text == word && !token_at(position).escaped_identifier;
            };
            const auto* lambda = keyword("inspect") ? "an inspect expression"
                : keyword("for") ? "a for-comprehension"
                : is_function_expression_name(token_at(position).text) ? "a function expression"
                : nullptr;
            if (lambda == nullptr) continue;
            has_lambda = true;
            add_diagnostic("requires-function-expression", token_at(position).span,
                           std::string{"a 'requires' clause cannot contain "} + lambda +
                           " - name a concept or a constexpr function instead");
            break;
        }
        if (!has_lambda) context_.diagnose_juxtaposition(output.requires_clause, begin, index_);
        output.requires_span = {token_at(begin).span.begin, token_at(index_ - 1).span.end};
        if (is_keyword(token_at(index_), "else")) {
            ++index_;
            auto message = detail::message_text(token_at(index_).text);
            if (!message) {
                add_diagnostic("requires-message", token_at(index_).span,
                               "expected the message of the constraint, a string literal without "
                               "interpolations, as in 'requires C else \"message\"'");
                return false;
            }
            output.requires_message = std::move(*message);
            ++index_;
        }
        // `requires a == b = body` ends the constraint at `==`, leaving the
        // body `b = body`, and `requires a == b == { ... }` the body
        // `b == { ... }`; a typed value or function expression begins at `:`.
        if (token_at(index_).text == "==") {
            const auto end = context_.token_count() - 1;
            const auto after = context_.find_top_level(index_ + 1, end,
                parser_detail::angle_rule::expression, [&](std::size_t position) {
                    const auto& text = token_at(position).text;
                    return text == "=" || text == ":" || text == ";" || text == "{" ||
                        text == "}";
                });
            const auto braced_body = after > index_ + 1 && token_at(after).text == "{" &&
                token_at(after - 1).text == "==";
            if (after < end && (token_at(after).text == "=" || braced_body)) {
                add_diagnostic("requires-comparison", token_at(index_).span,
                               "this '==' ends the 'requires' constraint and begins the "
                               "body - parenthesize a comparison in a constraint, as "
                               "'requires (a == b)'");
                return false;
            }
        }
        // The constraint ends the declaration's kind.
        if (signature_part() != 0) {
            add_diagnostic("contract-after-requires", token_at(index_).span,
                           "'" + token_at(index_).text + "' must come before the 'requires' "
                           "constraint, which ends the declaration's kind");
            return false;
        }
        return true;
    }

    auto diagnose_empty_declaration() -> void {
        add_diagnostic("empty-declaration", token_at(index_).span,
                       "empty declaration is not allowed - remove extra semicolon");
    }

    // A declaration that runs into the `}` closing its scope, the next
    // declaration or the file's end is missing its `;`.
    auto diagnose_missing_equal() -> void {
        if (context_.diagnose_unparenthesized_contract(index_)) return;
        const auto text = context_.quoted(token_at(index_));
        const auto& next = token_at(index_ + 1).text;
        if (text == "}" || token_at(index_).kind == token_kind::end_of_file ||
            (is_declaration_name(token_at(index_)) && (next == ":" || next == ":="))) {
            add_diagnostic("missing-semicolon", token_at(index_ - 1).span,
                           "expected ';' at the end of the declaration");
            return;
        }
        // A Cpp1 qualifier after the parameter list.
        if (token_at(index_ - 1).text == ")" && !token_at(index_).escaped_identifier) {
            if (text == "const" || text == "volatile") {
                add_diagnostic("cpp1-specifier", token_at(index_).span,
                               "'" + text + "' after the parameters is Cpp1 - a 'this' parameter "
                               "is passed 'in', as '(this)', unless it is '(inout this)'");
                return;
            }
            if (text == "override" || text == "final" || text == "virtual") {
                add_diagnostic("cpp1-specifier", token_at(index_).span,
                               "'" + text + "' after the parameters is Cpp1 - it is written on "
                               "a member function's 'this' parameter, as '(" + text + " this)'");
                return;
            }
        }
        add_diagnostic("missing-equal-before-body", token_at(index_).span,
                       text == "{" ? std::string{"expected '=' before '{' - did you mean '= {' ?"}
                                   : "expected '=' before the function body '" + text + "'");
    }

    auto consume_using(declaration& output, std::size_t& index) -> parser_detail::using_parse_result {
        const auto start = index;
        const auto result = context_.using_declaration(index, output.using_name, output.using_pack);
        if (result == parser_detail::using_parse_result::valid) {
            output.kind = declaration_kind::using_declaration;
            output.name = output.using_name;
            if (output.using_pack && output.scope != declaration_scope::type_scope) {
                context_.diagnose_pack_using(start);
            }
        }
        else if (result == parser_detail::using_parse_result::invalid) {
            context_.diagnose_invalid_using(start);
        }
        return result;
    }

    auto consume_parameter_range(std::size_t begin, std::size_t end, parameter& output,
                                 std::string_view style = "in") -> bool {
        return context_.parse_parameter_range(begin, end, output, style);
    }

    auto push_parameter(declaration& output, parameter value) -> void {
        context_.check_parameter_qualifiers(value);
        output.parameters.push_back(std::move(value));
    }

    auto consume_parameters(declaration& output) -> bool {
        if (at_eof() || token_at(index_).text != "(") return false;
        const auto close = matching_token(index_);
        if (!close) {
            add_diagnostic("unterminated-parameters", token_at(index_).span, "expected ')'");
            return false;
        }
        // Nothing comes between the ':' and the parameters but template parameters.
        if (const auto& text = output.type.text; !text.empty()) {
            // `pre<audit>` is a contract with its group.
            const auto word = text.substr(0, text.find('<'));
            add_diagnostic("signature-order", output.type.span,
                text == "virtual" || text == "override" || text == "final"
                    ? "'" + text + "' is written on a member function's 'this' parameter, as "
                      "'" + output.name + ": (" + text + " this)'"
                : word == "pre" || word == "post"
                    ? "'" + word + "' is out of order - a function's parameters are followed by "
                      "'throws', then '->' and the return type, then the contracts"
                : text == "inline" || text == "static" || text == "constexpr" ||
                  text == "consteval" || text == "explicit" || text == "friend" ||
                  text == "extern"
                    ? "'" + text + "' is a Cpp1 specifier, which a Cpp2 function does not take"
                    : "'" + text + "' before the parameters is out of order - a function's "
                      "return type follows them, as '" + output.name + ": (/* parameters */) -> " +
                      text + "'");
        }
        output.kind = declaration_kind::function;
        ++index_;
        auto valid = true;
        for (auto begin = index_; begin < *close;) {
            const auto comma = context_.find_top_level(begin, *close,
                parser_detail::angle_rule::declaration,
                [&](std::size_t position) { return token_at(position).text == ","; });
            auto parsed_parameter = parameter{};
            const auto reported = context_.diagnostic_count();
            if (!consume_parameter_range(begin, comma, parsed_parameter)) {
                if (context_.diagnostic_count() == reported &&
                    !context_.diagnose_cpp1_declaration(begin, comma, true) &&
                    !context_.diagnose_type_as_parameter(begin, comma)) {
                    add_diagnostic("invalid-parameter-declaration",
                                   token_at(begin < comma ? begin : comma).span,
                                   "expected a parameter name with an optional type");
                }
                valid = false;
            }
            else {
                push_parameter(output, std::move(parsed_parameter));
            }
            begin = comma + 1;
        }
        // `this` is the first parameter of a type-scope function, and `that`, `in` or
        // `move`, the second and last. A pack is the last parameter, which a call
        // can give elements.
        for (auto position = std::size_t{0}; position < output.parameters.size(); ++position) {
            const auto& value = output.parameters[position];
            if (value.is_variadic && position + 1 != output.parameters.size()) {
                add_diagnostic("parameter-pack-position", value.name_span,
                               "a parameter pack must be the last parameter");
            }
            if (value.name != "this" && value.name != "that") continue;
            const auto ordinal = value.name == "this" ? "first" : "second";
            if (output.scope != declaration_scope::type_scope) {
                // A namespace written for a type reports its first such function.
                const auto in_namespace = output.scope == declaration_scope::namespace_scope &&
                    namespace_ != nullptr;
                if (in_namespace && std::exchange(this_reported_, true)) continue;
                add_diagnostic(value.name + "-parameter-scope", value.name_span,
                               "a '" + value.name + "' parameter is allowed only in a function "
                               "declared in a type" +
                                   (in_namespace ? " - '" + namespace_->name +
                                                       "' is a namespace; a type is declared '" +
                                                       namespace_->name + ": type = { ... }'"
                                                 : std::string{}));
            }
            else if (position != (value.name == "this" ? 0u : 1u)) {
                add_diagnostic(value.name + "-parameter-position", value.name_span,
                               "'" + value.name + "' must be the " + ordinal + " parameter");
            }
            else if (value.name == "that" && position + 1 != output.parameters.size()) {
                add_diagnostic("that-parameter-position", value.name_span,
                               "'that' must be the last parameter");
            }
            else if (value.name == "that" && value.passing != passing_style::in &&
                     value.passing != passing_style::move) {
                add_diagnostic("invalid-that-passing-style", value.name_span,
                               "a 'that' parameter must be in or move");
            }
        }
        index_ = *close + 1;
        return valid;
    }

    // `name := value` declares `name: = value`; split the token so both forms parse alike.
    auto split_colon_equals() -> void {
        if (at_eof() || token_at(index_).text != ":=") return;
        auto equals = tokens_[index_];
        equals.text = "=";
        equals.span.begin = {equals.span.end.line, equals.span.end.column - 1};
        tokens_[index_].text = ":";
        auto& colon = tokens_[index_].span;
        colon.end = {colon.begin.line, colon.begin.column + 1};
        // `name :== value` lexes as `:=` `=`.
        if (index_ + 1 < context_.token_count() && tokens_[index_ + 1].text == "=") {
            tokens_[index_ + 1].text = "==";
            tokens_[index_ + 1].span.begin = equals.span.begin;
            return;
        }
        tokens_.insert(tokens_.begin() + static_cast<std::ptrdiff_t>(index_) + 1, equals);
        context_.token_inserted(index_ + 1);
    }

    // The comma-separated arguments between the `<` at `open` and the `>` or
    // `>>` at `close`; the `>`s of a `>>` other than the last close lists in
    // the last argument, and where each is written. An empty argument is an error.
    auto consume_metaclass_arguments(std::size_t open, std::size_t close,
                                     std::vector<std::string>& output,
                                     std::vector<source_span>& spans) -> void {
        auto next = open + 1;
        auto empty = std::optional<std::size_t>{};
        for (auto [begin, end] : context_.top_level_items(
                 open + 1, close + 1, parser_detail::angle_rule::type)) {
            if (begin >= close) break;
            end = std::min(end, close);
            if (begin != next && !empty) empty = next;
            output.push_back(syntax_text(begin, end) +
                             std::string(end == close ? token_at(close).text.size() - 1 : 0, '>'));
            spans.push_back({token_at(begin).span.begin, token_at(end - 1).span.end});
            next = end + 1;
        }
        if (next <= close && close > open + 1 && !empty) empty = next;
        if (empty) {
            add_diagnostic("empty-metaclass-argument", token_at(*empty).span,
                           "empty argument in the argument list of '@" +
                               token_at(open - 1).text + "'");
        }
    }

    auto consume_metaclass(declaration& output) -> bool {
        if (at_eof() || token_at(index_).text != "@") return false;
        if (!output.template_parameters.empty()) {
            add_diagnostic("metaclass-after-template-parameters", token_at(index_).span,
                           "metafunctions come before the template parameters, as in "
                           "'name: @meta <T> type'");
            return false;
        }
        ++index_;
        // `x: @ type` names no metafunction.
        if (at_eof() || !is_declaration_name(token_at(index_)) ||
            ((is_keyword(token_at(index_), "type") || is_keyword(token_at(index_), "namespace")) &&
             !token_at(index_).escaped_identifier)) {
            add_diagnostic("missing-metaclass", token_at(index_).span, "expected metaclass name after '@'");
            return false;
        }
        const auto& metaclass = token_at(index_).text;
        output.metaclasses.push_back(metaclass);
        output.metaclass_spans.push_back({token_at(index_ - 1).span.begin, token_at(index_).span.end});
        output.metaclass_arguments.emplace_back();
        output.metaclass_argument_spans.emplace_back();
        ++index_;
        // Metaclass arguments, such as `@enum<u8>`, `@struct<noforward>` and
        // `@autodiff<"order=2">`, follow the name directly. As upstream, a list
        // after a space, or containing ':', is the type's template parameters.
        const auto& name_end = token_at(index_ - 1).span.end;
        if (!at_eof() && token_at(index_).text == "<" &&
            token_at(index_).span.begin.line == name_end.line &&
            token_at(index_).span.begin.column == name_end.column) {
            const auto open = index_;
            const auto close = parser_detail::angle_close(tokens_, open, context_.token_count());
            if (close && std::none_of(tokens_.begin() + static_cast<std::ptrdiff_t>(open),
                                      tokens_.begin() + static_cast<std::ptrdiff_t>(*close),
                                      [](const token& value) { return value.text == ":"; })) {
                consume_metaclass_arguments(open, *close, output.metaclass_arguments.back(),
                                            output.metaclass_argument_spans.back());
                index_ = *close + 1;
            }
        }
        // `@value()` or `@enum(u8)` is not a call.
        if (!at_eof() && token_at(index_).text == "(" &&
            token_at(index_).span.begin.line == token_at(index_ - 1).span.end.line &&
            token_at(index_).span.begin.column == token_at(index_ - 1).span.end.column) {
            add_diagnostic("metaclass-parentheses", token_at(index_).span,
                           "a metafunction takes no '()': write '@" + metaclass +
                               "', or '@" + metaclass + "<arguments>' to pass arguments");
            for (auto depth = 0; !at_eof(); ++index_) {
                depth += token_at(index_).text == "(" ? 1 : token_at(index_).text == ")" ? -1 : 0;
                if (depth == 0) {
                    ++index_;
                    break;
                }
            }
        }
        // `name: @struct <T: type> type`: template parameters may follow the metaclasses.
        if (!at_eof() && token_at(index_).text == "<" && output.template_parameters.empty() &&
            !consume_template_parameters(output)) {
            return false;
        }
        consume_final(output);
        if (!at_eof() && parser_detail::is_type_kind(tokens_, index_)) {
            output.kind = declaration_kind::type;
            output.type = {};
            ++index_;
        }
        else if (!at_eof() && is_keyword(token_at(index_), "namespace")) {
            add_diagnostic("namespace-metafunction", token_at(index_).span,
                           "(temporary alpha limitation) metafunctions are currently not "
                           "supported on namespaces, only on types");
            output.kind = declaration_kind::namespace_node;
            output.metaclasses.clear();
            output.metaclass_spans.clear();
            output.metaclass_arguments.clear();
            output.metaclass_argument_spans.clear();
            ++index_;
        }
        // `x: @m int = 0` is an object, which reflection reports.
        else if (!at_eof() && token_at(index_).text != "(" && token_at(index_).text != "@" &&
                 parser_detail::is_type_start(tokens_, index_)) {
            consume_type(output);
        }
        return true;
    }

    // `(name: type [= value], ...)` after `->`. The function returns `f_ret`:
    // an alias of the type for a single value, else a struct with one member
    // per value.
    auto consume_named_returns(declaration& output) -> bool {
        const auto open = index_;
        const auto close = matching_token(open);
        if (!close) {
            add_diagnostic("unterminated-parameters", token_at(open).span, "expected ')'");
            return false;
        }
        for (const auto& [begin, end] : context_.top_level_items(
                 open + 1, *close, parser_detail::angle_rule::declaration)) {
            const auto equals = context_.find_top_level(begin, end,
                parser_detail::angle_rule::type,
                [&](std::size_t position) { return token_at(position).text == "="; });
            auto value = initialized_parameter{};
            if (!consume_parameter_range(begin, equals, value.value, "out")) {
                add_diagnostic("invalid-named-return", token_at(begin).span,
                               "a named return value needs a name and a type");
                return false;
            }
            // An explicit `out` pack is already `out-parameter-pack`.
            if (value.value.is_variadic && value.value.passing != passing_style::out) {
                add_diagnostic("invalid-named-return", value.value.name_span,
                               "named return value '" + value.value.name + "' cannot be a pack");
                return false;
            }
            if (value.value.type.is_wildcard()) {
                add_diagnostic("invalid-named-return", token_at(begin).span,
                               "named return value '" + value.value.name +
                                   "' needs a type: a named return value's type is not deduced");
                return false;
            }
            // `out` (the default) and `forward` are the documented return passing styles.
            if ((token_at(begin).text == "in" && !token_at(begin).escaped_identifier) ||
                (value.value.passing != passing_style::in &&
                 value.value.passing != passing_style::out &&
                 value.value.passing != passing_style::forward)) {
                add_diagnostic("invalid-named-return", token_at(begin).span,
                               "a named return value cannot be '" + token_at(begin).text +
                               "' - it is 'out'");
                return false;
            }
            // A forwarding named return would be a reference the body binds.
            if (value.value.passing == passing_style::forward) {
                add_diagnostic("forward-named-return", token_at(begin).span,
                               "a named return value cannot be 'forward' - return one "
                               "value with '-> forward T'");
                return false;
            }
            const auto& name = value.value.name;
            if (std::ranges::any_of(output.parameters,
                                    [&](const auto& other) { return other.name == name; }) ||
                std::ranges::any_of(output.named_returns,
                                    [&](const auto& other) { return other.value.name == name; })) {
                add_diagnostic("duplicate-named-return", value.value.name_span,
                               "'" + name + "' already names a parameter or named return value");
                return false;
            }
            if (equals < end) {
                value.initializer = context_.expression(syntax_text(equals + 1, end),
                                                        token_at(equals + 1).span.begin);
            }
            output.named_returns.push_back(std::move(value));
        }
        if (output.named_returns.empty()) {
            add_diagnostic("invalid-named-return", token_at(open).span,
                           "expected a named return value");
            return false;
        }
        // A function expression has no struct to return, so it returns a single
        // named value as its type.
        if (is_function_expression_name(output.name)) {
            if (output.named_returns.size() > 1) {
                add_diagnostic("unsupported-named-return", token_at(open).span,
                               "a function expression cannot return multiple values");
            }
            output.type = output.named_returns.front().value.type;
            index_ = *close + 1;
            return true;
        }
        output.type = parse_type(named_return_struct_name(output.name));
        if (output.type.empty()) {
            add_diagnostic("unsupported-named-return", token_at(open).span,
                           "named return values are not supported on " + output.name);
            return false;
        }
        index_ = *close + 1;
        return true;
    }

    auto consume_return_type(declaration& output) -> bool {
        if (at_eof() || token_at(index_).text != "->") return false;
        ++index_;
        if (!at_eof() && token_at(index_).text == "(") return consume_named_returns(output);
        // The word at `index_`; an escaped name is no word.
        const auto word = [&] {
            return token_at(index_).escaped_identifier ? std::string_view{}
                                                       : std::string_view{token_at(index_).text};
        };
        // `move` (the default) and `forward` are the only return passing styles.
        if (const auto passing = context_.parameter_passing_style(token_at(index_));
            passing && *passing != passing_style::forward &&
            (parser_detail::is_type_start(tokens_, index_ + 1) ||
             token_at(index_ + 1).text == "_")) {
            if (*passing != passing_style::move) {
                add_diagnostic("invalid-return-passing", token_at(index_).span,
                               "only 'move' and 'forward' return passing style are allowed "
                               "from functions");
                return false;
            }
            ++index_;
        }
        if (at_eof() || (!parser_detail::is_type_start(tokens_, index_) &&
                         !is_keyword(token_at(index_), "forward") &&
                         token_at(index_).text != "_")) {
            add_diagnostic("missing-return-type", token_at(index_).span, "expected return type after '->'");
            return false;
        }
        if (word() == "forward" && !at_eof() && index_ + 1 < context_.token_count()) {
            if (token_at(index_ + 1).text == "_") {
                output.deduction = return_deduction::by_forwarding;
                output.type = {};
                index_ += 2;
                return true;
            }
            output.deduction = return_deduction::by_forwarding_typed;
            ++index_;
        }
        else if (word() == "forward_ref") {
            if (index_ + 1 >= context_.token_count() || token_at(index_ + 1).text != "_") {
                add_diagnostic("invalid-return-passing", token_at(index_).span,
                               "'forward_ref' is only valid for a deduced return type: "
                               "-> forward_ref _");
                return false;
            }
            output.deduction = return_deduction::by_forwarding_ref;
            output.type = {};
            index_ += 2;
            return true;
        }
        else if (token_at(index_).text == "_") {
            output.deduction = return_deduction::by_value;
            output.type = {};
            ++index_;
            return true;
        }
        if (token_at(index_).text == "auto") {
            diagnose_cpp1_auto(token_at(index_), output.name, "-> _");
        }
        auto return_type = declaration{};
        consume_type(return_type);
        output.type = std::move(return_type.type);
        if (output.type.kind != type_kind::deduced) {
            context_.check_cpp1_auto(output.type, output.name, "-> _");
        }
        return true;
    }

    // Moves past the malformed declaration that begins at `begin`: through its
    // `;` or its body's `}`, or to the `}` that ends the enclosing body.
    auto skip_member(std::size_t begin) -> void {
        index_ = begin;
        while (!at_eof() && token_at(index_).text != "}") {
            const auto& text = token_at(index_).text;
            if (detail::is_open_bracket(text)) {
                // A bracket left open ends at the closer that ends its scan.
                const auto close = detail::bracket_end(tokens_, index_, context_.token_count());
                if (close == context_.token_count()) {
                    index_ = context_.token_count() - 1;
                    return;
                }
                if (!detail::closes(text, token_at(close).text)) {
                    index_ = close;
                    continue;
                }
                index_ = close + 1;
                if (text == "{") break;
                continue;
            }
            ++index_;
            if (text == ";") break;
        }
        if (!at_eof() && token_at(index_).text == ";") ++index_;
    }

    auto parse_members(declaration& output, std::size_t open) -> bool {
        const auto enclosing = std::exchange(
            namespace_, output.kind == declaration_kind::namespace_node ? &output : namespace_);
        const auto reported = std::exchange(this_reported_, false);
        const auto result = parse_member_list(output, open);
        namespace_ = enclosing;
        this_reported_ = reported;
        return result;
    }

    auto parse_member_list(declaration& output, std::size_t open) -> bool {
        if (output.scope == declaration_scope::file) {
            output.scope = output.kind == declaration_kind::namespace_node
                ? declaration_scope::namespace_scope
                : declaration_scope::type_scope;
        }
        ++index_;
        // Of consecutive statements, only the first is reported.
        auto after_statement = false;
        while (!at_eof() && token_at(index_).text != "}") {
            const auto before = index_;
            auto member = std::make_unique<declaration>();
            member->span.begin = token_at(index_).span.begin;
            member->scope = output.kind == declaration_kind::namespace_node
                ? declaration_scope::namespace_scope : declaration_scope::type_scope;
            const auto using_result = consume_using(*member, index_);
            if (using_result == parser_detail::using_parse_result::valid) {
                if (output.kind == declaration_kind::type && member->using_name.ends_with("::_")) {
                    add_diagnostic("using-directive-in-type", token_at(before).span,
                                   "a type cannot contain a using-directive - qualify the names, "
                                   "or write 'using " + member->using_name +
                                   ";' in the enclosing namespace or a function body");
                }
                member->span.end = index_ > before ? token_at(index_ - 1).span.end : member->span.begin;
                output.members.push_back(std::move(member));
                continue;
            }
            if (using_result == parser_detail::using_parse_result::invalid) {
                skip_member(before);
                continue;
            }
            // `static` declares only a function-local object; the declaration
            // after it is read on.
            const auto skip_static = [&] {
                if (context_.diagnose_cpp1_specifier(index_)) {
                    ++index_;
                    return;
                }
                if (at_eof() || token_at(index_).text != "static" ||
                    token_at(index_).escaped_identifier ||
                    !is_declaration_name(token_at(index_ + 1))) {
                    return;
                }
                add_diagnostic("static-scope", token_at(index_).span,
                               output.kind == declaration_kind::namespace_node
                                   ? "'static' is only allowed on a function-local object"
                                   : "'static' is only allowed on a function-local object - "
                                     "a member function without 'this' is static, as is an "
                                     "object alias such as 'x: int == 0;'");
                ++index_;
            };
            skip_static();
            if (output.kind == declaration_kind::namespace_node &&
                context_.diagnose_misplaced_access(index_)) {
                ++index_;
            }
            else if (token_at(index_).kind == token_kind::keyword &&
                (token_at(index_).text == "public" || token_at(index_).text == "protected" ||
                 token_at(index_).text == "private")) {
                member->access = token_at(index_).text == "public" ? access_kind::public_access :
                    (token_at(index_).text == "protected" ? access_kind::protected_access :
                     access_kind::private_access);
                ++index_;
                // A using-declaration is public, and a member takes one
                // access-specifier; either is read on after the report.
                if (!at_eof() && token_at(index_).kind == token_kind::keyword &&
                    token_at(index_).text == "using") {
                    add_diagnostic("invalid-member-start", token_at(index_ - 1).span,
                                   "a using-declaration in a type is public, so it takes no "
                                   "access-specifier");
                    continue;
                }
                if (!at_eof() && token_at(index_).kind == token_kind::keyword &&
                    (token_at(index_).text == "public" || token_at(index_).text == "protected" ||
                     token_at(index_).text == "private")) {
                    add_diagnostic("invalid-member-start", token_at(index_).span,
                                   "a member takes one access-specifier");
                    continue;
                }
                skip_static();
                if (skip_unsupported_operator()) continue;
                if (!at_eof() && token_at(index_).text == ":") {
                    add_diagnostic("invalid-member-start", token_at(index_).span,
                                   "':' is not allowed after an access-specifier, which "
                                   "begins one declaration, as in '" +
                                   std::string{token_at(index_ - 1).text} + " x: int = 0;'");
                    skip_member(before);
                    continue;
                }
                if (context_.diagnose_cpp1_declaration(index_, context_.token_count())) {
                    skip_member(before);
                    continue;
                }
                if (at_eof() || is_unnamed_member(index_) ||
                    (!is_declaration_name(token_at(index_)) && token_at(index_).text != "this")) {
                    diagnose_member_name();
                    skip_member(before);
                    continue;
                }
            }
            if (context_.diagnose_cpp1_declaration(index_, context_.token_count())) {
                skip_member(before);
                continue;
            }
            if (skip_unsupported_operator()) continue;
            if (skip_misplaced_statement()) continue;
            if (begins_member_statement(after_statement)) {
                if (!std::exchange(after_statement, true)) {
                    add_diagnostic("statement-scope", token_at(index_).span,
                                   "a statement must be inside a function body - a " +
                                       std::string{output.kind == declaration_kind::type
                                                       ? "type" : "namespace"} +
                                       " body holds only declarations");
                }
                skip_member(index_);
                continue;
            }
            after_statement = false;
            if (token_at(index_).text == ";") {
                diagnose_empty_declaration();
                ++index_;
                continue;
            }
            // `this: Base` declares a base subobject.
            const auto is_base = token_at(index_).text == "this" &&
                index_ + 1 < context_.token_count() &&
                (token_at(index_ + 1).text == ":" || token_at(index_ + 1).text == ":=");
            if (!is_base && (!is_declaration_name(token_at(index_)) || is_unnamed_member(index_))) {
                diagnose_member_name();
                skip_member(before);
                continue;
            }
            const auto name = index_;
            if (context_.diagnose_pack_declaration(name)) {
                skip_member(before);
                continue;
            }
            member->name = token_at(index_).text;
            ++index_;
            if (token_at(index_).text == ",") {
                context_.diagnose_top_level_comma(index_ - 1, index_ + 2);
                skip_member(before);
                continue;
            }
            split_colon_equals();
            // Only an enumerator, `name;`, omits the ':'.
            if (!at_eof() && token_at(index_).text != ":" && token_at(index_).text != ";") {
                if ((has_metaclass(output, "enum") || has_metaclass(output, "flag_enum")) &&
                    (token_at(index_).text == "}" || is_declaration_name(token_at(index_)))) {
                    add_diagnostic("missing-semicolon", token_at(name).span,
                                   "expected ';' after the enumerator '" +
                                       context_.quoted(token_at(name)) + "'");
                }
                else {
                    add_diagnostic("missing-declaration-separator", token_at(name).span,
                                   "expected ':' after declaration name");
                }
                skip_member(before);
                continue;
            }
            if (!at_eof() && token_at(index_).text == ":") {
                ++index_;
                if (!at_eof() && token_at(index_).text == "<" &&
                    !consume_template_parameters(*member)) {
                    skip_member(before);
                    continue;
                }
                consume_final(*member);
                consume_lazy(*member);
                if (!at_eof() && parser_detail::is_type_kind(tokens_, index_)) {
                    member->kind = declaration_kind::type;
                    ++index_;
                }
                else if (!at_eof() && is_keyword(token_at(index_), "concept")) {
                    member->kind = declaration_kind::concept_declaration;
                    ++index_;
                }
                else if (!at_eof() && is_keyword(token_at(index_), "namespace")) {
                    member->kind = declaration_kind::namespace_node;
                    if (output.kind == declaration_kind::type) {
                        const auto alias = index_ + 1 < tokens_.size() &&
                            token_at(index_ + 1).text == "==";
                        add_diagnostic("namespace-in-type", token_at(index_).span,
                                       alias ? "types cannot contain namespace aliases - "
                                               "declare the alias in the enclosing namespace"
                                             : "types cannot contain namespaces");
                    }
                    ++index_;
                }
                else {
                    consume_type(*member);
                    context_.check_cpp1_auto(member->type, member->name, ":= value");
                }
            }
            auto complete = true;
            auto stage = 0;
            while (!at_eof() && (token_at(index_).kind == token_kind::punctuation ||
                                 is_keyword(token_at(index_), "requires") ||
                                 detail::is_exception_specifier(token_at(index_).text) || is_contract_start(index_) ||
                                 member->kind == declaration_kind::function)) {
                if (const auto part = signature_part();
                    part != 0 && !in_signature_order(*member, stage, part)) {
                    complete = false;
                }
                else if (token_at(index_).text == "throws") consume_throws(*member);
                else if (token_at(index_).text == "noexcept") consume_noexcept(*member);
                else if (is_contract_start(index_)) complete = consume_contract(*member);
                else if (token_at(index_).text == "@") complete = consume_metaclass(*member);
                else if (token_at(index_).text == "(" &&
                         member->kind != declaration_kind::function) {
                    complete = consume_parameters(*member);
                }
                else if (token_at(index_).text == "->") complete = consume_return_type(*member);
                else if (is_keyword(token_at(index_), "requires")) complete = consume_requires(*member);
                else if (token_at(index_).text == "==") {
                    if (member->kind == declaration_kind::function) {
                        complete = consume_body(*member);
                        break;
                    }
                    diagnose_alias_modifier(*member);
                    ++index_;
                    complete = consume_alias(*member);
                    if (complete && !at_eof() && token_at(index_).text == ";") ++index_;
                    break;
                }
                else if (token_at(index_).text == "=") {
                    if (block_initializer(*member, name)) {
                        complete = false;
                        break;
                    }
                    if (member->kind == declaration_kind::type &&
                        index_ + 1 < context_.token_count() &&
                        token_at(index_ + 1).text == "{") {
                        ++index_;
                        complete = parse_members(*member, index_);
                        break;
                    }
                    if (member->kind == declaration_kind::concept_declaration) {
                        if (index_ + 1 < context_.token_count() &&
                            token_at(index_ + 1).text == "{") {
                            add_diagnostic("concept-requires-expression",
                                           token_at(index_ + 1).span,
                                           "a concept definition requires an expression after '='");
                            complete = false;
                            break;
                        }
                        ++index_;
                        complete = consume_expression_body(*member);
                        break;
                    }
                    if (member->kind == declaration_kind::object &&
                        !member->parameters.size() && member->name != "operator=") {
                        if (parser_detail::empty_initializer(
                                tokens_, index_, std::min(index_ + 2, context_.token_count()))) {
                            add_diagnostic("missing-initializer", token_at(index_).span,
                                           "expected an initializer after '='");
                            complete = false;
                            break;
                        }
                        ++index_;
                        const auto initializer_begin = index_;
                        index_ = value_end(initializer_begin, [&](std::size_t position) {
                            return diagnose_declaration_start(position);
                        });
                        context_.diagnose_top_level_comma(initializer_begin, index_);
                        if (index_ != initializer_begin) expect_semicolon();
                        if (index_ != initializer_begin &&
                            !context_.diagnose_statement_initializer(initializer_begin)) {
                            member->body = std::make_unique<expression_statement>();
                            member->body->span.begin = token_at(initializer_begin).span.begin;
                            member->body->span.end = token_at(index_ - 1).span.end;
                            member->body->text = context_.expression(
                                syntax_text(initializer_begin, index_), member->body->span.begin);
                            context_.diagnose_juxtaposition(
                                member->body->text, initializer_begin, index_, false, true);
                        }
                        if (!at_eof() && token_at(index_).text == ";") ++index_;
                    }
                    else {
                        complete = consume_body(*member);
                    }
                    break;
                }
                else if (token_at(index_).text == ";") {
                    apply_error_type(*member);
                    complete = !diagnose_missing_body(*member, index_);
                    ++index_;
                    break;
                }
                else if (token_at(index_).text == "{" ||
                         member->kind == declaration_kind::function) {
                    diagnose_missing_equal();
                    complete = false;
                    break;
                }
                else {
                    expect_semicolon();
                    break;
                }
                if (!complete) break;
            }
            if (!complete) {
                skip_member(before);
                continue;
            }
            member->span.end = index_ > before ? token_at(index_ - 1).span.end : member->span.begin;
            diagnose_anonymous_object(*member, name);
            diagnose_uninitialized_deduced(*member);
            diagnose_lazy(*member);
            if (index_ == before) {
                add_diagnostic("member-progress-stalled", token_at(before).span,
                               "member parsing made no progress");
                return false;
            }
            output.members.push_back(std::move(member));
        }
        if (at_eof() || token_at(index_).text != "}") {
            add_diagnostic("unterminated-block", token_at(open).span,
                           parser_detail::unclosed_brace_message(token_at(open).span.begin.line));
            return false;
        }
        ++index_;
        return true;
    }

    auto consume_block_body(declaration& output, std::size_t open) -> bool {
        const auto close = matching_token(open);
        if (!close) {
            add_diagnostic("unterminated-block", token_at(open).span,
                           parser_detail::unclosed_brace_message(token_at(open).span.begin.line));
            return false;
        }
        output.block_body = std::make_unique<function_body>();
        output.block_body->span = {token_at(open).span.begin, token_at(*close).span.end};
        output.span.end = token_at(*close).span.end;
        index_ = open + 1;
        const auto reported = context_.diagnostic_count();
        const auto enclosing = context_.set_deduced_return(deduces_return(output));
        const auto throws = context_.set_throw_meaning(output.error_type.empty()
            ? parser_detail::token_cursor::throw_meaning::exception
            : parser_detail::token_cursor::throw_meaning::error);
        parser_detail::statement_parser{context_, tokens_}.parse_block(
            output.block_body->statements, index_, token_at(*close), 0);
        context_.set_deduced_return(enclosing);
        context_.set_throw_meaning(throws);
        if (index_ != *close && context_.diagnostic_count() == reported) {
            add_diagnostic("statement-recovery-failed", token_at(open).span,
                           "statement parser did not reach the closing brace");
        }
        if (index_ != *close) return false;
        index_ = *close + 1;
        return true;
    }

    // The end of the value at `begin`: its `;`, or a later position where
    // `stop` holds. A value with a `(` or `[` left open ends at the first `;`
    // after the bracket; one with a `{` left open, which holds statements or
    // alternatives, holds the rest of the text.
    template<class Stop>
    auto value_end(std::size_t begin, Stop stop) -> std::size_t {
        auto unclosed = std::optional<std::size_t>{};
        const auto end = context_.find_top_level(begin, context_.token_count() - 1,
            parser_detail::angle_rule::expression, [&](std::size_t position) {
                return token_at(position).text == ";" || (position != begin && stop(position));
            },
            [&](std::size_t open) { if (!unclosed) unclosed = open; });
        if (!unclosed) return end;
        // A bracket left open ends before the declarations of the function
        // expressions, which follow the source's tokens.
        auto last = *unclosed;
        while (last + 1 < context_.token_count() &&
               !(is_function_expression_name(token_at(last).text) &&
                 token_at(last + 1).text == ":")) {
            ++last;
        }
        // A `{` that no `}` closes holds the rest of the source, also inside a
        // bracket left open, as in `g(:() = {` while a body is typed.
        for (auto at = *unclosed; at < last; ++at) {
            if (token_at(at).text != "{") continue;
            const auto close = parser_detail::bracket_close(tokens_, at, last);
            if (!close) {
                const auto& open = token_at(at);
                add_diagnostic("unmatched-open-brace", open.span,
                               parser_detail::unclosed_brace_message(open.span.begin.line));
                return context_.token_count() - 1;
            }
            at = *close;
        }
        return parser_detail::unclosed_end(tokens_, *unclosed, std::min(end, last));
    }

    // `name:` or `name :=` begins a declaration, so ends a preceding
    // initializer that is missing its `;`.
    auto begins_declaration(std::size_t position) const -> bool {
        return is_declaration_name(token_at(position)) &&
            (token_at(position + 1).text == ":" || token_at(position + 1).text == ":=");
    }
    auto diagnose_declaration_start(std::size_t position) -> bool {
        if (!begins_declaration(position)) return false;
        add_diagnostic("missing-semicolon", token_at(position - 1).span,
                       "expected ';' at the end of the declaration");
        return true;
    }

    // Reports an object initialized with a block after the `=` at the cursor;
    // the declaration is then skipped.
    auto block_initializer(const declaration& output, std::size_t name) -> bool {
        return output.kind == declaration_kind::object && token_at(index_).text == "=" &&
            context_.diagnose_block_initializer(index_ + 1, token_at(name).span);
    }

    auto diagnose_anonymous_object(const declaration& output, std::size_t name) -> void {
        if (output.kind == declaration_kind::object && output.alias.empty() &&
            (output.body || output.block_body)) {
            context_.check_anonymous_object(output.name, output.type, token_at(name).span);
        }
        if (output.name == "_" && (output.kind == declaration_kind::function ||
                                   output.kind == declaration_kind::type ||
                                   output.kind == declaration_kind::concept_declaration ||
                                   (output.kind == declaration_kind::namespace_node &&
                                    !output.alias.empty()))) {
            context_.add_wildcard_name_diagnostic(token_at(name).span);
        }
    }

    auto diagnose_uninitialized_deduced(const declaration& output) -> void {
        if (output.kind == declaration_kind::object && output.type.kind == type_kind::deduced &&
            !output.body && !output.block_body && output.alias.empty()) {
            add_diagnostic("deduced-object-initializer", output.span,
                           "an object with a deduced type must have an = initializer");
        }
    }

    // Whether the function `output` deduces its single return value's type,
    // where `(x)` is grouping; a declared type `-> T` is initialized from `(x)` as `T{x}`.
    static auto deduces_return(const declaration& output) -> bool {
        return output.kind == declaration_kind::function && output.named_returns.empty() &&
            (output.type.empty() || output.deduction == return_deduction::by_value ||
             output.deduction == return_deduction::by_forwarding ||
             output.deduction == return_deduction::by_forwarding_ref);
    }

    auto consume_expression_body(declaration& output) -> bool {
        if (at_eof()) return false;
        const auto begin = index_;
        index_ = value_end(begin, [&](std::size_t position) { return begins_declaration(position); });
        if (const auto& stray = token_at(index_); stray.text == ")" || stray.text == "]") {
            add_diagnostic(stray.text == ")" ? "unmatched-close-parenthesis"
                                             : "unmatched-close-bracket",
                           stray.span, stray.text == ")" ? "')' has no matching '('"
                                                         : "']' has no matching '['");
        }
        if (index_ == begin) return false;
        context_.diagnose_top_level_comma(begin, index_);
        if (context_.diagnose_incomplete_function_expression(begin, index_)) {
            if (!at_eof() && token_at(index_).text == ";") ++index_;
            return true;
        }
        if (output.kind == declaration_kind::function && token_at(begin).text == "return") {
            add_diagnostic("expression-body-return", token_at(begin).span,
                           "a function with a single-expression body doesn't need to say "
                           "'return' - either omit 'return' or write a full { }-enclosed "
                           "function body");
            if (!at_eof() && token_at(index_).text == ";") ++index_;
            return true;
        }
        if (context_.diagnose_statement_initializer(
                begin, output.kind == declaration_kind::function)) {
            if (!at_eof() && token_at(index_).text == ";") ++index_;
            return true;
        }
        // A deduced `= (x);` returns `x`, as `return (x);` does.
        auto body_begin = begin;
        auto body_end = index_;
        if (deduces_return(output)) context_.strip_grouping(body_begin, body_end);
        output.body = std::make_unique<expression_statement>();
        output.body->span.begin = token_at(body_begin).span.begin;
        output.body->span.end = token_at(body_end - 1).span.end;
        output.body->text = context_.expression(syntax_text(body_begin, body_end),
                                                output.body->span.begin);
        // A body that does not parse is reported in place of a missing ';'. The
        // body of a function that returns a value is that value, as `return`'s
        // is, unless it is a `throw` statement.
        const auto returned = (output.deduction != return_deduction::none ||
            (!output.type.empty() && output.type.text != "void")) && !succeeds_with_nothing(output);
        const auto statement = output.kind == declaration_kind::function &&
            (!returned || token_at(body_begin).text == "throw");
        if (!context_.diagnose_juxtaposition(output.body->text, body_begin, body_end, statement,
                                             true) &&
            !diagnose_declaration_start(index_)) {
            expect_semicolon();
        }
        output.body_span = output.body->span;
        const auto fails = token_at(body_begin).text == "throw" && body_begin + 1 < body_end &&
            token_at(body_begin + 1).text == "(";
        if (!output.error_type.empty() && (fails || succeeds_with_nothing(output))) {
            // `= throw(e);`, or an expression whose value is not returned, is a statement.
            const auto begin = fails ? body_begin + 1 : body_begin;
            auto only = std::make_unique<cppfrontier::statement>(
                fails ? statement_kind::return_statement : statement_kind::expression);
            only->span = token_at(body_begin).span;
            only->as<cppfrontier::statement::expression_form>().text =
                context_.expression(syntax_text(begin, body_end), token_at(begin).span.begin);
            only->is_failure = fails;
            output.block_body = std::make_unique<function_body>();
            output.block_body->span = output.body->span;
            output.block_body->statements.push_back(std::move(only));
            output.body = nullptr;
        }
        if (!at_eof() && token_at(index_).text == ";") ++index_;
        return true;
    }

    // A declaration that does not end in a block ends in `;`. A missing one
    // is reported after the last token, which a declaration start or `}` follows.
    auto expect_semicolon() -> void {
        const auto& found = token_at(index_);
        if (found.text == ";" || found.text == ")" || found.text == "]") return;
        if (found.text == "}" || found.kind == token_kind::end_of_file) {
            add_diagnostic("missing-semicolon", token_at(index_ - 1).span,
                           "expected ';' at the end of the declaration");
        }
    }

    // Named return values become the first locals of the body, so the
    // initialization analysis checks them like any deferred local.
    auto consume_body(declaration& output) -> bool {
        apply_error_type(output);
        if (!consume_definition(output)) return false;
        if (output.kind == declaration_kind::function && output.block_body &&
            output.named_returns.empty()) {
            const auto returns_value = output.deduction != return_deduction::none ||
                (!output.type.empty() && output.type.text != "void");
            check_returns(output.block_body->statements, returns_value && !succeeds_with_nothing(output));
            if (succeeds_with_nothing(output)) return_success(output);
        }
        if (output.named_returns.empty()) return true;
        if (!output.block_body) {
            add_diagnostic("named-return-body", output.span,
                           "a function with named return values requires a '{ }' body");
            return false;
        }
        auto locals = statement_list{};
        for (const auto& named : output.named_returns) {
            auto local = std::make_unique<statement>(statement_kind::declaration_statement);
            local->span = named.value.name_span;
            auto data = statement::declaration_data{};
            data.name = named.value.name;
            data.type = named.value.type;
            data.initializer = named.initializer;
            data.is_named_return = true;
            local->as<statement::declaration_form>() = {
                context_.initialization(data.name, named.initializer.source()),
                std::move(data)};
            locals.push_back(std::move(local));
        }
        auto& statements = output.block_body->statements;
        reject_valued_returns(statements);
        statements.insert(statements.begin(), std::make_move_iterator(locals.begin()),
                          std::make_move_iterator(locals.end()));
        return true;
    }

    auto reject_valued_returns(const statement_list& statements) -> void {
        for_each_return(statements, [&](const statement& current, bool valued) {
            if (valued) {
                add_diagnostic("named-return-value", current.span,
                               "a function with named return values uses a bare 'return;'");
            }
        });
    }

    // A function with a single anonymous return value returns it from every
    // `return`; any other function returns no value.
    auto check_returns(const statement_list& statements, bool returns_value) -> void {
        for_each_return(statements, [&](const statement& current, bool valued) {
            if (valued == returns_value || current.is_failure) return;
            add_diagnostic("return-value-mismatch", current.span, returns_value
                ? "return statement must have an expression in a function with a single "
                  "anonymous return value"
                : "return statement with expression must be in a function with a single "
                  "anonymous return value");
        });
    }

    template <typename Visit>
    auto for_each_return(const statement_list& statements, Visit&& visit) -> void {
        for (const auto& current : statements) {
            if (current->kind == statement_kind::return_statement) {
                visit(*current, !current->as<statement::expression_form>().text.empty());
            }
            for_each_nested_list(*current, [&](const auto& nested) {
                for_each_return(nested, visit);
            });
        }
    }

    // The value [begin, end) of the alias `output`: a type-id, a namespace name
    // or an expression.
    auto check_alias_value(const declaration& output, std::size_t begin, std::size_t end)
        -> void {
        if (output.kind == declaration_kind::type) {
            context_.check_alias_type(begin, end);
        }
        else if (output.kind == declaration_kind::namespace_node) {
            context_.check_namespace_alias(begin, end);
        }
        else if (output.kind == declaration_kind::object) {
            context_.diagnose_juxtaposition(
                context_.expression(syntax_text(begin, end), token_at(begin).span.begin), begin,
                end, false, true);
        }
    }

    // A type or namespace is defined by its `= { ... }` body; there are no
    // forward declarations to write. One whose `=` has another value, at
    // `at`, may be meant as an alias (a namespace alias names a namespace),
    // or, when the value begins a declaration, as a body missing its braces.
    auto diagnose_missing_body(const declaration& output, std::size_t at) -> bool {
        if (output.kind != declaration_kind::type &&
            output.kind != declaration_kind::namespace_node) {
            return false;
        }
        const auto kind = std::string{output.kind == declaration_kind::type ? "type" : "namespace"};
        auto hint = std::string{" = { }' for an empty one"};
        if (token_at(at).text != ";") {
            const auto end = context_.find_top_level(at, context_.token_count() - 1,
                parser_detail::angle_rule::expression, [&](std::size_t position) {
                    return token_at(position).text == ";" || token_at(position).text == "}";
                });
            const auto ended = end < context_.token_count() && token_at(end).text == ";";
            const auto begins_declaration = token_at(at).kind == token_kind::identifier &&
                                            at + 1 < context_.token_count() &&
                                            (token_at(at + 1).text == ":" || token_at(at + 1).text == ":=");
            auto qualified_name = ended && token_at(end - 1).kind == token_kind::identifier;
            for (auto position = at; qualified_name && position < end; ++position) {
                qualified_name = token_at(position).kind == token_kind::identifier
                                     ? position + 1 == end || token_at(position + 1).text == "::"
                                     : token_at(position).text == "::";
            }
            if (begins_declaration) {
                // The declaration ends at its `;` or at the end of its braced body or value.
                auto last = std::optional<std::size_t>{};
                const auto stop = context_.find_top_level(at, context_.token_count() - 1,
                    parser_detail::angle_rule::declaration, [&](std::size_t position) {
                        return token_at(position).text == ";" || token_at(position).text == "{";
                    });
                if (stop < context_.token_count() && token_at(stop).text == ";") last = stop;
                else if (stop < context_.token_count() && token_at(stop).text == "{") last = matching_token(stop);
                if (last && *last + 1 < context_.token_count() && token_at(*last).text == "}" &&
                    token_at(*last + 1).text == ";") {
                    ++*last;
                }
                hint = " = { " + (last ? syntax_text(at, *last + 1) : std::string{"..."}) +
                       " }', with the declarations in braces";
            }
            // A value not ended by `;` is left to the expression's diagnostics.
            else if (!ended) return false;
            else if (output.kind == declaration_kind::namespace_node && !qualified_name) hint.clear();
            else hint = " == " + syntax_text(at, end) + ";' for an alias";
        }
        add_diagnostic("missing-body", token_at(at).span,
                       "a " + kind + " must have a '= { ... }' body" +
                           (hint.empty() ? "" : " - write '" + output.name + ": " + kind + hint));
        return true;
    }

    // `final` and metafunctions apply to a type defined by a body, not to the
    // alias whose `==` is at the cursor.
    auto diagnose_alias_modifier(const declaration& output) -> void {
        if (output.kind == declaration_kind::type &&
            (output.is_final || !output.metaclasses.empty())) {
            add_diagnostic("type-alias-modifier", token_at(index_).span,
                           "'==' declares a type alias, which cannot be 'final' or have "
                           "metafunctions - write '= { ... }' to define a type");
        }
    }

    // The value of an alias after its `==`, which ends at its `;` or where
    // one is missing.
    auto consume_alias(declaration& output) -> bool {
        const auto begin = index_;
        index_ = value_end(begin, [&](std::size_t position) {
            return diagnose_declaration_start(position);
        });
        if (index_ == begin) {
            add_diagnostic("missing-alias-value", token_at(index_).span,
                           output.kind == declaration_kind::type ? "expected a type after '=='"
                           : output.kind == declaration_kind::namespace_node
                               ? "expected a namespace after '=='"
                               : "expected a value after '=='");
            return false;
        }
        output.body_span = {token_at(begin).span.begin, token_at(index_ - 1).span.end};
        expect_semicolon();
        // A namespace alias names its target, which lookup reads.
        output.alias = output.kind == declaration_kind::namespace_node
            ? unescaped_names(syntax_text(begin, index_)) : syntax_text(begin, index_);
        check_alias_value(output, begin, index_);
        return true;
    }

    auto consume_definition(declaration& output) -> bool {
        if (at_eof()) return false;
        if (token_at(index_).text == "==") {
            diagnose_alias_modifier(output);
            ++index_;
            if (output.kind == declaration_kind::function) {
                output.is_constexpr = true;
                if (!at_eof() && token_at(index_).text == "{") {
                    return consume_block_body(output, index_);
                }
                if (consume_expression_body(output)) return true;
            }
            if (!consume_alias(output)) return false;
            if (!at_eof() && token_at(index_).text == ";") ++index_;
            return true;
        }
        if (token_at(index_).text != "=") return false;
        ++index_;
        if (!at_eof() && token_at(index_).text == ";") {
            if (diagnose_missing_body(output, index_)) return false;
            if (output.kind == declaration_kind::object) {
                add_diagnostic("missing-initializer", token_at(index_ - 1).span,
                               "expected an initializer after '='");
                return false;
            }
            ++index_;
            return true;
        }
        if (!at_eof() && token_at(index_).text == "{") {
            const auto open = index_;
            if (output.kind == declaration_kind::type ||
                output.kind == declaration_kind::namespace_node) {
                return parse_members(output, open);
            }
            if (output.kind == declaration_kind::concept_declaration) {
                add_diagnostic("concept-requires-expression", token_at(index_).span,
                               "a concept definition requires an expression after '='");
                return false;
            }
            // An object's braced list is an expression, reported as Cpp1.
            if (output.kind != declaration_kind::object) return consume_block_body(output, open);
        }
        if (diagnose_missing_body(output, index_)) return false;
        if (skip_misplaced_statement()) return true;
        if (consume_expression_body(output)) return true;
        add_diagnostic("expected-function-body", token_at(index_).span,
                       "expected function body after '='");
        return false;
    }

    auto consume_declaration(ast& tree) -> bool {
        const auto first = index_;
        auto output = std::make_unique<declaration>();
        output->span.begin = token_at(first).span.begin;

        const auto using_result = consume_using(*output, index_);
        if (using_result == parser_detail::using_parse_result::valid) {
            output->span.end = token_at(index_ - 1).span.end;
            tree.declarations.push_back(std::move(output));
            return true;
        }
        if (using_result == parser_detail::using_parse_result::invalid) {
            skip_declaration();
            return true;
        }

        if (skip_unsupported_operator()) return true;
        if (skip_misplaced_statement()) return true;
        const auto name = index_;
        if (context_.diagnose_pack_declaration(name)) {
            skip_declaration();
            return true;
        }
        if (!consume_name(*output)) return false;
        split_colon_equals();
        if (at_eof() || token_at(index_).text != ":") {
            add_diagnostic("missing-declaration-separator", output->span,
                           "expected ':' after declaration name" + cpp1_hint(name));
            skip_declaration();
            return true;
        }
        ++index_;
        if (!at_eof() && token_at(index_).text == "<" &&
            !consume_template_parameters(*output)) {
            skip_declaration();
            return true;
        }
        consume_final(*output);
        consume_lazy(*output);
        if (!at_eof() && parser_detail::is_type_kind(tokens_, index_)) {
            output->kind = declaration_kind::type;
            ++index_;
        }
        else if (!at_eof() && is_keyword(token_at(index_), "concept")) {
            output->kind = declaration_kind::concept_declaration;
            ++index_;
        }
        else if (!at_eof() && is_keyword(token_at(index_), "namespace")) {
            output->kind = declaration_kind::namespace_node;
            ++index_;
        }
        else {
            consume_type(*output);
            context_.check_cpp1_auto(output->type, output->name, ":= value");
        }

        auto complete = true;
        auto stage = 0;
        while (!at_eof() && (token_at(index_).kind == token_kind::punctuation ||
                             is_keyword(token_at(index_), "requires") ||
                             detail::is_exception_specifier(token_at(index_).text) || is_contract_start(index_) ||
                             output->kind == declaration_kind::function)) {
            if (const auto part = signature_part();
                part != 0 && !in_signature_order(*output, stage, part)) {
                complete = false;
            }
            else if (token_at(index_).text == "throws") consume_throws(*output);
            else if (token_at(index_).text == "noexcept") consume_noexcept(*output);
            else if (is_contract_start(index_)) complete = consume_contract(*output);
            else if (token_at(index_).text == "@") complete = consume_metaclass(*output);
            else if (token_at(index_).text == "(" &&
                     output->kind != declaration_kind::function) {
                complete = consume_parameters(*output);
            }
            else if (token_at(index_).text == "->") complete = consume_return_type(*output);
            else if (is_keyword(token_at(index_), "requires")) complete = consume_requires(*output);
            else if (token_at(index_).text == "=" || token_at(index_).text == "==") {
                complete = !block_initializer(*output, name) && consume_body(*output);
                break;
            }
            else if (token_at(index_).text == ";") {
                apply_error_type(*output);
                complete = !diagnose_missing_body(*output, index_);
                ++index_;
                break;
            }
            else if (token_at(index_).text == "{" ||
                     output->kind == declaration_kind::function) {
                diagnose_missing_equal();
                complete = false;
                break;
            }
            else if (const auto& stray = token_at(index_); stray.text != "}") {
                if (output->kind == declaration_kind::type && stray.text == ":") {
                    // `D: type : public B = { }` writes a Cpp1 base list.
                    auto base = index_ + 1;
                    while (token_at(base).text == "public" || token_at(base).text == "protected" ||
                           token_at(base).text == "private" || token_at(base).text == "virtual") {
                        ++base;
                    }
                    add_diagnostic("invalid-base", stray.span,
                                   "a base is declared in the type's body, as 'this: " +
                                       (is_declaration_name(token_at(base)) ? token_at(base).text
                                                                           : std::string{"Base"}) +
                                       " = ();'");
                }
                else if (!context_.diagnose_top_level_comma(index_ - 1, index_ + 2)) {
                    add_diagnostic("unexpected-token", stray.span,
                                   "'" + stray.text + "' is not part of the declaration");
                }
                complete = false;
                break;
            }
            else {
                expect_semicolon();
                break;
            }
            if (!complete) break;
        }
        output->span.end = index_ > first ? token_at(index_ - 1).span.end : output->span.begin;
        if (!complete) {
            skip_member(first);
            return true;
        }
        diagnose_anonymous_object(*output, name);
        diagnose_uninitialized_deduced(*output);
        diagnose_lazy(*output);
        tree.declarations.push_back(std::move(output));
        return true;
    }

    parser_detail::token_cursor context_;
    token_list& tokens_;
    std::size_t index_ = 0;
    // The namespace whose members are being parsed, and whether one of its
    // functions was reported for a `this` or `that` parameter.
    const declaration* namespace_ = nullptr;
    bool this_reported_ = false;
};

// The `{` inside the block of the unclosed `{` at `open` whose indentation
// shows it left open, and the line that shows it: the first line of a block,
// after the line of its `{`, indented at or left of the line where the
// statement of its `{` begins (left of it for a namespace, whose members are
// often not indented), or the line of its `}` indented left of it. Of the
// blocks the same line shows open, the innermost; none when that is the
// block of `open`. A line's indentation is where its text begins, a comment
// before its first token included, or for a line that begins in a block
// comment or a token, as a raw string, where the line of its start begins.
auto open_inner_brace(const source_text& source, const token_list& tokens, std::size_t open)
    -> std::optional<std::pair<std::uint32_t, std::uint32_t>> {
    struct block final {
        std::uint32_t line;
        std::uint32_t indentation;
        bool namespace_body;
    };
    // The indentation of the line where token `index` begins, which begins it.
    const auto indentation_of = [&](std::size_t index) -> std::uint32_t {
        auto line = tokens[index].span.begin.line;
        if (index > 0 && tokens[index - 1].span.end.line == line) {
            line = tokens[index - 1].span.begin.line;
        }
        else if (index > 0) {
            const auto from = tokens[index - 1].span.end;
            const auto gap = source.text_between(from, tokens[index].span.begin);
            auto at = from.line;
            // The line of the `/*` of the block comment the gap is in, or 0.
            auto opened = std::uint32_t{0};
            for (auto offset = std::size_t{0}; offset < gap.size(); ++offset) {
                if (opened != 0 && gap.compare(offset, 2, "*/") == 0) {
                    opened = 0;
                    ++offset;
                }
                else if (opened == 0 && gap.compare(offset, 2, "/*") == 0) {
                    opened = at;
                    ++offset;
                }
                else if (opened == 0 && gap.compare(offset, 2, "//") == 0) {
                    offset = gap.find('\n', offset);
                    if (offset == std::string::npos) break;
                }
                if (offset < gap.size() && gap[offset] == '\n' && ++at == line && opened != 0) {
                    line = opened;
                }
            }
        }
        if (line == 0 || line > source.lines().size()) return 1;
        const auto& text = source.lines()[line - 1].text;
        const auto first = text.find_first_not_of(" \t");
        return first == std::string::npos ? 1 : static_cast<std::uint32_t>(first) + 1;
    };
    const auto opens_namespace = [&](std::size_t index) {
        return index >= 2 && tokens[index - 1].text == "=" && tokens[index - 2].text == "namespace";
    };
    // The statement of `open` begins after a `;`, `{` or `}`.
    auto begins = open;
    while (begins > 0 && tokens[begins - 1].text != ";" && tokens[begins - 1].text != "{" &&
           tokens[begins - 1].text != "}") {
        --begins;
    }
    auto line = tokens[open].span.begin.line;
    auto first = open;
    while (first > 0 && tokens[first - 1].span.begin.line == line) --first;
    auto blocks = std::vector<block>{{line, indentation_of(begins), opens_namespace(open)}};
    auto indentation = indentation_of(first);
    // The indentation of the line where the current statement begins, after
    // a `;`, `{` or `}`.
    auto statement = indentation;
    auto starts = true;
    for (auto index = open + 1; index < tokens.size(); ++index) {
        const auto& value = tokens[index];
        // The extracted function expressions follow the section's tokens and
        // begin before their end.
        const auto& before = tokens[index - 1].span.begin;
        if (value.kind == token_kind::end_of_file ||
            std::pair{value.span.begin.line, value.span.begin.column} <
                std::pair{before.line, before.column}) {
            break;
        }
        if (value.span.begin.line != line) {
            line = value.span.begin.line;
            indentation = indentation_of(index);
            // The `}`s that begin the line close the innermost blocks.
            auto closing = std::size_t{0};
            while (index + closing < tokens.size() && tokens[index + closing].text == "}" &&
                   tokens[index + closing].span.begin.line == line) {
                ++closing;
            }
            for (auto at = blocks.size(); at-- > 0;) {
                const auto closed = blocks.size() - at <= closing;
                if (indentation < blocks[at].indentation ||
                    (!closed && !blocks[at].namespace_body &&
                     indentation == blocks[at].indentation)) {
                    if (at == 0) return std::nullopt;
                    return std::pair{blocks[at].line, line};
                }
            }
        }
        if (starts) statement = indentation;
        starts = value.text == "{" || value.text == "}" || value.text == ";";
        if (value.text == "{") blocks.push_back({line, statement, opens_namespace(index)});
        else if (value.text == "}") {
            blocks.pop_back();
            if (blocks.empty()) break;
        }
    }
    return std::nullopt;
}

// Names the inner `{` that indentation shows open in each report of an
// unclosed `{`.
auto add_open_inner_braces(const source_text& source, const token_list& tokens,
                           std::vector<diagnostic>& diagnostics) -> void {
    for (auto& reported : diagnostics) {
        const auto at = reported.span.begin;
        if (reported.message != parser_detail::unclosed_brace_message(at.line)) continue;
        const auto open = std::find_if(tokens.begin(), tokens.end(), [&](const token& value) {
            return value.text == "{" && value.span.begin.line == at.line &&
                value.span.begin.column == at.column;
        });
        if (open == tokens.end()) continue;
        const auto inner = open_inner_brace(source, tokens, static_cast<std::size_t>(open - tokens.begin()));
        if (!inner) continue;
        reported.message += " - the indentation of line " + std::to_string(inner->second) +
            " suggests that the '{' on line " + std::to_string(inner->first) +
            " is missing its '}'";
    }
}

}

auto parse_cpp2(const source_text& source, const token_list& tokens,
                const parse_options& options) -> parse_result {
    auto result = parse_result{};
    // A trailing comma before the `>` closing a template list is ignored; Cpp2
    // has no comma operator, so a `,` before `>` ends a list.
    auto adjusted = options;
    auto parser_tokens = token_list{};
    parser_tokens.reserve(tokens.size() + 1);
    for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
        if (tokens[index].text == "," && index + 1 < tokens.size() &&
            detail::angle_closes(tokens[index + 1].text) != 0) {
            adjusted.replacements.push_back({tokens[index].span, {}});
            continue;
        }
        parser_tokens.push_back(tokens[index]);
    }
    std::stable_sort(adjusted.replacements.begin(), adjusted.replacements.end(),
                     [](const auto& left, const auto& right) {
                         return std::pair{left.span.begin.line, left.span.begin.column} <
                             std::pair{right.span.begin.line, right.span.begin.column};
                     });
    auto eof = token{};
    eof.kind = token_kind::end_of_file;
    // The end of the source.
    const auto& starts = source.line_starts();
    eof.span.begin = source.data().empty() ? source_position{}
        : source_position{static_cast<std::uint32_t>(starts.size()),
                          static_cast<std::uint32_t>(source.data().size() - starts.back() + 1)};
    eof.span.end = eof.span.begin;
    parser_tokens.push_back(eof);
    if (auto too_deep = validate_nesting_depth(parser_tokens)) {
        result.diagnostics.push_back(*std::move(too_deep));
        return result;
    }

    const auto parser_trace = parser_detail::trace{"enter", options.trace};
    if (parser_trace.enabled()) {
        for (const auto& value : parser_tokens) {
            parser_trace.event(std::to_string(static_cast<int>(value.kind)) + ' ' + value.text + '@' +
                std::to_string(value.span.begin.line) + ':' + std::to_string(value.span.begin.column));
        }
    }

    auto parser = declaration_parser{source, parser_tokens, result.diagnostics, adjusted};
    result.tree = parser.parse();
    result.binding_operators = parser.binding_operators();
    add_open_inner_braces(source, options.written != nullptr ? *options.written : parser_tokens,
                          result.diagnostics);
    return result;
}

}
