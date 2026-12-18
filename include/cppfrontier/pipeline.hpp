#pragma once

#include <compare>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <cppfrontier/ast.hpp>
#include <cppfrontier/decisions.hpp>
#include <cppfrontier/ir.hpp>
#include <cppfrontier/lowered.hpp>
#include <cppfrontier/options.hpp>
#include <cppfrontier/source.hpp>
#include <cppfrontier/token.hpp>

namespace cppfrontier {

class scope_model;
class name_table;

// Pipeline stages, in order. Each is a pure function of its inputs. No stage
// after `apply_reflection` changes the program's declarations or statements,
// so the later stages share one `scope_model` of the reflected program.

// The tokens of lines [begin_line, end_line_exclusive), adding the errors for
// text that is not a token to `diagnostics` when given.
[[nodiscard]] auto tokenize(const source_text& source, std::uint32_t begin_line,
                            std::uint32_t end_line_exclusive,
                            std::vector<diagnostic>* diagnostics = nullptr) -> token_list;

// Source text the parser reads as `text`: an extracted function expression
// reads as its name, and a capture `x$` as the capture's name.
struct source_replacement final {
    source_span span;
    std::string text;
};

struct function_expression_result final {
    token_list tokens;
    std::vector<function_expression> expressions;
    std::vector<source_replacement> replacements;
    // A second capture `$` in one postfix expression, which is removed.
    std::vector<diagnostic> diagnostics;
    // The names each function expression mentions, nested ones included.
    std::map<std::string, std::set<std::string>> mentioned;
};

// Replaces each unnamed function expression `:(params) -> R = body` with an
// identifier naming a function declaration appended to the tokens. Names are
// numbered from `first_index`. The `experiments` decide what a `$` captures.
[[nodiscard]] auto extract_function_expressions(token_list tokens, std::size_t first_index,
                                                const experiment_set& experiments = {})
    -> function_expression_result;

// With the `try-operator` experiment, `?` is an operator rather than a Cpp1 conditional's.
// The captures of `expressions`, extracted from `tokens`, are checked as expressions.
// `source` spells the tokens, whose string literals may name function expressions.
[[nodiscard]] auto validate_cpp2(const token_list& tokens, const experiment_set& experiments = {},
                                 const std::vector<function_expression>& expressions = {},
                                 const source_text* source = nullptr)
    -> std::vector<diagnostic>;



// The parser recurses once per nested bracket or template argument list, so
// it rejects sources nested deeper than this before parsing.
inline constexpr auto max_nesting_depth = 256;

// The links of an operator chain, as an else-if chain, that count as one level
// of `max_nesting_depth`; a link takes a fraction of a bracket's stack.
inline constexpr auto chain_links_per_level = 4;

// A diagnostic at the first token nested deeper than `max_nesting_depth`, with
// each link of an operator chain a fraction of a level.
[[nodiscard]] auto validate_nesting_depth(const token_list& tokens) -> std::optional<diagnostic>;

// A `}` in Cpp1 code that closes no `{`.
[[nodiscard]] auto validate_cpp1_braces(const source_text& source) -> std::vector<diagnostic>;

// A Cpp1 line ending in an attribute or a specifier, such as `[[nodiscard]]`
// or `static`, that a Cpp2 declaration follows, which it would not apply to.
[[nodiscard]] auto validate_cpp1_line_ends(const source_text& source) -> std::vector<diagnostic>;

// Unmatched `#else` and `#endif` lines.
[[nodiscard]] auto validate_preprocessor(const source_text& source) -> std::vector<diagnostic>;

struct parse_options final {
    trace_sink trace;
    std::vector<source_replacement> replacements;
    experiment_set experiments;
    // The tokens as written, with function expressions in place, whose
    // indentation shows which '{' a '}' is missing from.
    const token_list* written = nullptr;
};

struct parse_result final {
    ast tree;
    std::vector<diagnostic> diagnostics;
    // The `as` of each binding `is T as name` parsed (experiment
    // `condition-bindings`), which validation reports as `mixed-is-as`.
    std::vector<source_span> binding_operators;
};

[[nodiscard]] auto parse_cpp2(const source_text& source, const token_list& tokens,
                              const parse_options& options = {}) -> parse_result;

// Upstream's `@print` rendering of the declaration in `text`
// (`pretty_print_visualize`), or nullopt when it is not understood.
[[nodiscard]] auto pretty_print_declaration(std::string_view text) -> std::optional<std::string>;

struct build_result final {
    ir_program program;
    std::vector<diagnostic> diagnostics;
};

// `template_names` are the template parameters in scope around `tree`.
[[nodiscard]] auto build_ir(const ast& tree, ir_program program = {},
                            std::vector<std::string> template_names = {}) -> build_result;

// What the namespace-scope declarations of a header take that a named
// return type of a file that includes it may need to avoid: its namespaces
// and using-directives, and the names of the form of a named return type,
// `x_ret` or `x_ret_N`, that it declares or gives its named return types,
// each under the namespace it is in, as `::a::b`.
struct named_return_names final {
    std::set<std::string> spaces;
    // The namespace of each `using a::_;` and the namespace it names.
    std::vector<std::pair<std::string, std::string>> directives;
    std::vector<std::pair<std::string, std::string>> names;
};
[[nodiscard]] auto read_named_return_names(const std::vector<ir_declaration>& declarations)
    -> named_return_names;

// What the headers that a file includes take: each header's namespaces and
// using-directives, and the namespaces in which they take a name.
struct included_named_return_names final {
    std::vector<const named_return_names*> headers;
    std::function<std::vector<std::string_view>(std::string_view name)> spaces_of;
};

// Gives the overloads of a function in one Cpp1 scope distinct named return
// types: `f_ret`, then `f_ret_2`, `f_ret_3`, ..., also distinct from the names
// that included headers take, `included`.
auto name_named_return_types(ir_program& program,
                             const included_named_return_names& included = {}) -> void;

// Reports a name that declares both a type and a function in one Cpp1 scope,
// unless its declarations in different branches of an `#if` group of
// `regions` differ in kind.
[[nodiscard]] auto check_type_function_names(const ir_program& program,
                                             const directive_regions& regions)
    -> std::vector<diagnostic>;

struct reflection_result final {
    ir_program program;
    std::vector<diagnostic> diagnostics;
};

[[nodiscard]] auto apply_reflection(ir_program program, const experiment_set& experiments = {})
    -> reflection_result;

// The symbol each identifier in `tokens` names, and each `p*` dereferences;
// `source` locates the qualifiers of a qualified name.
[[nodiscard]] auto resolve_symbols(const ir_program& program, const scope_model& scopes,
                                   const token_list& tokens, const source_text* source = nullptr)
    -> std::vector<symbol_reference>;

// A text that the safety analysis annotates, named by its part of a statement
// or declaration, so that it survives copies of the IR.
struct text_key final {
    enum class part : std::uint8_t {
        text,         // an expression statement's or declaration statement's text
        initializer,  // a declaration statement's initializer
        condition,
        next,
        message,      // a contract statement's message
        flag,         // contract statement flag `index`
        group,        // a contract statement's group
        parameter,    // the initializer of statement parameter `index`
        capture,      // capture `index` of a function expression
        body,         // a function's single-expression body
    };
    // A statement id; the function expression's or function's symbol for a
    // capture or a body.
    std::uint64_t node = 0;
    part which = part::text;
    std::uint32_t index = 0;

    friend auto operator<=>(const text_key&, const text_key&) = default;
};

[[nodiscard]] inline auto statement_key(const statement& value,
                                        text_key::part which = text_key::part::text,
                                        std::size_t index = 0) -> text_key {
    return {value.id, which, static_cast<std::uint32_t>(index)};
}

using last_use_map = std::map<text_key, std::vector<last_use>>;

// Deferred locals constructed by each statement: the first assignment on the
// path. Produced by the safety analysis and consumed by lowering, with the
// definite last uses that lowering moves or forwards.
struct initialization_plan final {
    std::map<statement_id, std::vector<construction>> constructions;
    last_use_map last_uses;
    // For each function with a `move that` parameter, the last uses in each text
    // of its body that has a last use of `that`, with that text's other last
    // uses. Kept per function: a generated move function shares its body with
    // the `in that` function it comes from.
    std::map<symbol_id, last_use_map> that_last_uses;
    // The returned texts, of a `-> forward _` function or an expression body,
    // that refer into a local or a `copy` or `move` parameter: their type,
    // which the return type deduces, must not be a reference.
    std::set<text_key> value_returns;
    // The initializers, a call `f(args)`, of reference locals that a
    // forwarding return returns: the call's result must be a reference, or
    // the local refers into a temporary.
    std::set<text_key> reference_results;
    // The function expressions with captures whose bodies change none of
    // them, whose lambdas are not `mutable`, and those of them whose bodies
    // may change one by a use that only a compile can tell (`assumed_const`).
    std::set<symbol_id> unchanged_captures;
    std::set<symbol_id> assumed_const;
    // The source positions, as line and column, of the whole arguments that
    // name an initialized object without `out`, which every function the
    // call may call takes `out`: the call passes `cpp2::impl::out(&x)`.
    std::set<std::pair<std::uint32_t, std::uint32_t>> out_arguments;

    [[nodiscard]] auto constructions_in(statement_id value) const
        -> const std::vector<construction>*;
    [[nodiscard]] auto last_uses_in(const text_key& text) const -> const std::vector<last_use>*;
    [[nodiscard]] auto that_last_uses_in(symbol_id function) const -> const last_use_map*;
};

struct safety_result final {
    std::vector<diagnostic> diagnostics;
    initialization_plan plan;
};

// `experiments` enables the `use-after-move` analysis. The names of text
// written in the source are those `names` holds. Without `decided`, a
// translation without a compile, a definite last use is not moved where the
// callee is one the translator knows takes a non-const lvalue reference
// (decision 43), and a function expression whose body may change a capture
// is `mutable`; with it, the decision round of a compile decides both, and
// `decided` holds the choices of the rounds before.
[[nodiscard]] auto analyze_safety(const ir_program& program, const scope_model& scopes,
                                  const experiment_set& experiments, const name_table* names = nullptr,
                                  const decisions* decided = nullptr)
    -> safety_result;
// As above, with the scope model of `program`.
[[nodiscard]] auto analyze_safety(const ir_program& program, const experiment_set& experiments = {})
    -> safety_result;

// A forwarding return that refers into an object the function owns: the
// `forward-return-reference` error.
inline constexpr auto forward_return_message = std::string_view{
    "a 'forward' return cannot return a reference into a local variable or an 'in', "
    "'copy', or 'move' parameter"};

// The message of the Cpp1 `static_assert` that a deduced return
// (`value_returns`) is not a reference.
inline constexpr auto deduced_reference_message = std::string_view{
    "this return refers into a local variable, a parameter or a temporary, "
    "which ends with the call"};

// A `-> forward T` or `-> forward_ref _` return of a temporary: the
// `forward-return-reference` error for a returned list, and the message of
// the Cpp1 `static_assert` that any other returned value is not a prvalue.
inline constexpr auto forward_temporary_message = std::string_view{
    "a 'forward' return cannot return a temporary"};

// The `lexer` error at a preprocessor directive inside a Cpp2 declaration,
// which leaves the tokens around it complete.
inline constexpr auto directive_in_declaration_message = std::string_view{
    "a preprocessor directive cannot appear inside a Cpp2 declaration"};

// The `invalid-inspect` error `validate_cpp2` reports at an inspect that has
// no alternative matching anything.
inline constexpr auto inspect_wildcard_message = std::string_view{
    "an inspect expression must have an `is _` match-anything wildcard alternative"};

// The types whose base names the `@sealed` type `base` and that are declared
// in its scope; those declared elsewhere are added to `elsewhere` when given.
[[nodiscard]] auto sealed_derived_types(const ir_program& program, const ir_declaration& base,
                                        std::vector<const ir_declaration*>* elsewhere = nullptr)
    -> std::vector<const ir_declaration*>;

struct emit_result final {
    std::string cpp1;
    // `cpp1`, with its pieces and the Cpp2 nodes its text was made for.
    lowered_file lowered;
    // Declarations that no order lets Cpp1 compile.
    std::vector<diagnostic> diagnostics;
};

// `names` are the names of `tokens`, resolved with `scopes`.
[[nodiscard]] auto emit_cpp1(const ir_program& program, const scope_model& scopes,
                             const name_table& names, const source_text& source,
                             const token_list& tokens, const translation_options& options,
                             const initialization_plan& plan) -> emit_result;
// As above, with the scope model of `program`.
[[nodiscard]] auto emit_cpp1(const ir_program& program, const source_text& source,
                             const token_list& tokens, const translation_options& options,
                             const initialization_plan& plan = {}) -> emit_result;

}
