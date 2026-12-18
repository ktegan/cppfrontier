#pragma once

#include <cppfrontier/pipeline.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "cpp1_expression_renderer.hpp"
#include "lowering_context.hpp"
#include "lowering_detail.hpp"

// Rendering a piece of the program: a declaration, its parts and statements,
// for the emitter (emitter.cpp), which places the pieces.

namespace cppfrontier {

using lowering_detail::line_text;

// The function body `output` that keeps statements on their source lines, the
// line at its end, where the function begins, and whether it is generated, so
// its generated statements are on its line.
struct line_anchor final {
    const line_text* output = nullptr;
    lowering_detail::line_counter lines;
    source_position function;
    bool generated = false;
};

// Names in a list that the copies of the options share: a copy adds a node
// before the shared ones, which other copies do not see.
struct name_list final {
    std::vector<std::string> names;
    std::shared_ptr<const name_list> rest;
};

// A type whose members are being rendered, and the type enclosing it.
struct enclosing_type final {
    const ir_declaration* type = nullptr;
    const enclosing_type* outer = nullptr;
};

// The options for the expressions at the current point, with the state of the
// function being rendered.
struct lowering_options final : cpp1_expression_options {
    const initialization_plan* plan = nullptr;
    // The last uses, by text, in a function with a `move that` parameter,
    // which include those of `that`; see `initialization_plan`.
    const last_use_map* that_last_uses = nullptr;
    // Keeps statements on their source lines.
    line_anchor* anchor = nullptr;
    // What a bare `return;` returns in a function with named return values.
    std::string named_return_value;
    // A return that computes no value, `return;` or `return name;`, first
    // runs the postconditions; otherwise the guard's destructor runs them.
    bool run_postconditions = false;
    // Experiment `defer`: the names that are read after a `return`, by the
    // defers registered so far in the enclosing blocks or by a postcondition,
    // which the guard checks after the defers.
    std::shared_ptr<const name_list> deferred_names;
    // The function returns `-> forward`, a reference or by `decltype`, so a
    // returned name is the object itself unless it is the function's own.
    bool forwarding_return = false;
    // The function returns a reference, `-> forward T` or `-> forward_ref _`.
    bool reference_return = false;
    // The function has one typed return, so a returned expression list such
    // as `(1, 2)` is list-initialized.
    bool braced_return_list = false;
    // The declared `-> T` return type as it begins `return T{1, 2};`, so that a
    // list may call an explicit constructor, and as it begins `return T{x};`
    // for a grouped `(x)`.
    std::string braced_return_type;
    std::string grouped_return_type;
    // The declared `-> T` return type, whose `(x)` is returned as
    // `cpp2::impl::braced<T>(x)` where `T{x}` may take an `x` of type `T`
    // as an initializer_list's element.
    const type_id* declared_return_type = nullptr;
    // `[captures]<T>(params) mutable -> R`, which replaces the signature of the
    // function declaration standing in for a function expression.
    std::string lambda_head;
    // The constexpr member functions defined after all types.
    const std::set<const ir_declaration*>* members_defined_late = nullptr;
    // The member functions whose result type is deduced defined in their type.
    const std::set<const ir_declaration*>* deduced_members_in_class = nullptr;
    // The member functions defined in a constrained nested type template.
    const std::set<const ir_declaration*>* members_in_constrained_class = nullptr;
    // The out-of-line object aliases defined right after their outermost type,
    // and after them the constexpr member functions that read them.
    const std::set<const ir_declaration*>* aliases_defined_early = nullptr;
    // The nested types defined after a type outside their enclosing type
    // that needs that type complete.
    const std::set<const ir_declaration*>* nested_types_defined_late = nullptr;
    // The namespace-scope types defined with the function definitions.
    const std::set<const ir_declaration*>* types_defined_late = nullptr;
    // In a `==` (constexpr) function or a function expression, whose
    // contracts may be checked in a constant evaluation.
    bool constant_evaluable = false;
    // A function definition that is the function's first declaration, which
    // carries its default arguments.
    bool first_declaration = false;
    // The declaration that the one being rendered is defined ahead of: it and
    // the types declared after it are not yet defined.
    const ir_declaration* defined_ahead_of = nullptr;
    // A function defined outside its class and a namespace-scope object are
    // `inline`: in a header, to be defined in every translation unit that
    // includes it, and for the members of a type in an anonymous namespace.
    bool inline_definitions = false;
    // The types whose members are being rendered, innermost first.
    const enclosing_type* enclosing_types = nullptr;
    // A nested type declared earlier in its type, whose definition repeats
    // no template parameter defaults.
    bool declared_earlier = false;
    // The Cpp1 label of the innermost enclosing loop when a jump from a nested
    // loop names it, and whether an enclosing loop is named so.
    std::string loop_label;
    bool in_jump_target = false;
};

// As upstream, the member functions of a type outside any function are declared
// in the type and defined after all type definitions.
enum class member_mode : std::uint8_t {
    // Member functions are defined in their type.
    inline_body,
    // Member functions are only declared in their type.
    declaration,
    // An out-of-line definition of a member function.
    definition,
};

// The declarations of a program by symbol, each with the declaration that
// declares it, which lowering's decisions by bindings read.
class declaration_index final {
public:
    explicit declaration_index(const ir_program& program);
    declaration_index(const declaration_index&) = delete;
    auto operator=(const declaration_index&) -> declaration_index& = delete;

    // The declaration of `symbol`; null if none.
    [[nodiscard]] auto of(symbol_id symbol) const -> const ir_declaration*;
    // The declaration that declares `declaration`; null at file scope.
    [[nodiscard]] auto parent(const ir_declaration& declaration) const -> const ir_declaration*;
    // Whether `inner` is `outer` or is declared in it, at any depth.
    [[nodiscard]] auto within(const ir_declaration& inner, const ir_declaration& outer) const -> bool;

private:
    std::unordered_map<symbol_id, const ir_declaration*> by_symbol_;
    std::unordered_map<const ir_declaration*, const ir_declaration*> parents_;
};

// Whether each alias is defined out of line, or none while it is being decided.
using alias_decisions = std::map<const ir_declaration*, std::optional<bool>>;

// Decides by bindings whether each type-scope object alias of `program` is
// defined out of line, once, and sets the decisions in `context`.
class program_aliases final {
public:
    program_aliases(const ir_program& program, lowering_context& context);
    // Defines `member` out of line, after a late constant its value names.
    auto define_out_of_line(const ir_declaration& member) -> void { decided_[&member] = true; }
    program_aliases(const program_aliases&) = delete;
    auto operator=(const program_aliases&) -> program_aliases& = delete;

private:
    alias_decisions decided_;
};

// A rendered definition and the source line it begins on.
struct line_chunk final {
    std::uint32_t line = 0;
    line_text text;
    std::uint32_t end_line = 0;
    // The function, object or lazy member a definition defines, or the
    // namespace it opens.
    const ir_declaration* declaration = nullptr;
    // Whether it closes a namespace.
    bool closes = false;
};

[[nodiscard]] auto render_name(std::string_view name) -> std::string;

[[nodiscard]] auto render_using(std::string_view name) -> std::string;

// The head of a namespace definition; `_` is the unnamed namespace.
[[nodiscard]] auto namespace_head(std::string_view name) -> std::string;

// The name that a using-declaration `using a::b;` declares, `b`.
[[nodiscard]] auto using_declared_name(const ir_declaration& declaration) -> std::string;

// The nested types of `type` that need it complete, as a base or a member held
// whole, directly or through another such nested type, that evaluate in
// their declarations a member function of a type in it, which `type` does not
// need them complete for, and those in `late`, by their bindings: each is
// declared in `type` and defined after it, following the others it needs.
[[nodiscard]] auto nested_types_defined_after(const ir_declaration& type, const lowering_context* context,
                                const std::set<const ir_declaration*>* late = nullptr)
    -> std::vector<const ir_declaration*>;

// Options for text at `point`, where it is known.
[[nodiscard]] auto options_at(lowering_options options, scope_point point) -> lowering_options;

[[nodiscard]] auto render_template_prefix(const ir_declaration& declaration, const lowering_context* context,
                            const scope_model* scopes, bool with_defaults = true,
                            const enclosing_type* outside = nullptr)
    -> std::string;

[[nodiscard]] auto render_constraint(const ir_declaration& declaration, const lowering_context* context,
                       const scope_model* scopes) -> std::string;

[[nodiscard]] auto render_function_constraint(
    const ir_declaration& declaration, const lowering_context* context, const scope_model* scopes,
    const wrapped_parameter_list& wrapped = {}) -> std::string;

// functions.md: a function that returns a value is `[[nodiscard]]`. As upstream,
// assignment, increment, decrement and stream operators are not, nor are
// function expressions.
[[nodiscard]] auto nodiscard_prefix(const ir_declaration& declaration, const lowering_context* context)
    -> std::string;

// A `qualifier` such as `X::` names the type of an out-of-line member
// definition, which repeats no `explicit`, `virtual`, `override`, or `final`.
[[nodiscard]] auto render_function_signature(const ir_declaration& declaration, bool with_defaults,
                               const lowering_context* context, std::string_view qualifier = {},
                               const scope_model* scopes = nullptr) -> std::string;

// As upstream, `operator++` and `operator--` taking only their operand also
// define the postfix form, which returns a copy taken before the prefix
// operator, unless their type cannot be copied.
[[nodiscard]] auto postfix_counterpart(const ir_declaration& declaration) -> std::optional<ir_declaration>;

[[nodiscard]] auto render_postfix_signature(const ir_declaration& postfix, const lowering_context* context,
                              const scope_model* scopes,
                              std::string_view qualifier = {}, bool is_inline = false)
    -> std::string;

// The node of `declaration`, or none if it is generated.
[[nodiscard]] auto declaration_node(const ir_declaration& declaration) -> std::optional<cpp2_ref>;

// The node of text a metafunction or lowering made for `declaration`.
[[nodiscard]] auto generated_node(const ir_declaration& declaration) -> std::optional<cpp2_ref>;

// `make()`, text made for `declaration`, tagged with it.
template<class Make>
auto tagged_declaration(const ir_declaration& declaration, Make make) {
    auto scope = lowering_detail::tag_scope{declaration_node(declaration)};
    return scope.close(make());
}

// The Cpp1 name of `declaration`, tagged with the name where it is written.
[[nodiscard]] auto declared_name(const ir_declaration& declaration) -> std::string;

// The declaration of a namespace function, with its named return struct and
// postfix counterpart, whose named return structs are in the namespace `space`.
[[nodiscard]] auto render_function_declaration(const ir_declaration& declaration,
                                               const lowering_context* context,
                                               const scope_model* scopes, std::string_view space)
    -> std::string;

// Whether the result struct of the member function `function` names a type
// that is incomplete where the function is declared, also in a template
// argument, as `std::optional<T>` may need it complete: one of `types`, which
// enclose it, or a nested type defined after one of them. The struct is then
// declared in its type and defined after the outermost one.
[[nodiscard]] auto is_named_return_struct_defined_after(const ir_declaration& function,
                                          const enclosing_type* types,
                                          const lowering_context* context) -> bool;

// `struct f_ret { int a; int b; }; ` for `f: () -> (a: int, b: int)`, and
// `using f_ret = int; ` for `f: () -> (a: int)`, on the line of the
// declaration it precedes, so that both map to the function's source line.
// With `declared_only`, `struct f_ret; `; with `qualifier`, `struct X::f_ret
// {...}; ` defines the struct of a member of `X` after `X`. With `space`, a
// namespace-scope struct is in the inline namespace `space`, so that the
// structs of two translation units do not violate the one-definition rule.
// One defined after the types `outside` encloses names their members as a
// template head there does.
[[nodiscard]] auto render_named_return_struct(const ir_declaration& declaration, const lowering_context* context,
                                bool declared_only = false,
                                std::string_view qualifier = {}, std::string_view space = {},
                                const enclosing_type* outside = nullptr) -> std::string;

// Experiment `lazy`: a lazy object is a `cpp2::lazy<T>` holder, whose
// initializer is a function it runs on the first use, which returns
// `T{init}`, or `std::type_identity_t<T>{init}` when `T` is not a simple type
// specifier, such as `int const*`.
[[nodiscard]] auto render_lazy_declarator(const type_id& type, std::string_view name,
                            const lowering_context* context) -> std::string;

// A namespace-scope object is declared `extern` in source order and defined
// after the function definitions, as upstream.
[[nodiscard]] auto is_deferred_object(const ir_declaration& declaration) -> bool;

// Whether a type member function is defined outside its type in `declaration`
// mode. A constexpr one is defined in its type, so that a constant after the
// type can evaluate it, unless it is in `options.members_defined_late` or
// `options.aliases_defined_early`, as is one in `options.deduced_members_in_class`.
// One in `options.members_in_constrained_class` is always defined in its type.
[[nodiscard]] auto is_defined_out_of_line(const ir_declaration& declaration, const lowering_options& options)
    -> bool;

// Whether the type-scope object alias `member` is declared in its type and
// defined after all type definitions (`program_aliases`).
[[nodiscard]] auto is_alias_defined_out_of_line(const ir_declaration& member,
                                                const lowering_context* context) -> bool;

[[nodiscard]] auto render_declaration(const ir_declaration& declaration,
                        lowering_options expression_options,
                        member_mode mode = member_mode::inline_body,
                        std::string_view qualifier = {}, std::string_view heads = {})
    -> line_text;

// Appends the definitions of the nested types of `type`, at any depth, that
// are defined after their enclosing type, each qualified and after the
// template heads of its enclosing types.
auto render_nested_types_defined_after(const ir_declaration& type, lowering_options options,
                                       member_mode mode, line_text& result,
                                       std::string heads = {}, std::string qualifier = {})
    -> void;

// The definition of `member`, a nested type of the namespace-scope `type`
// defined late, with the nested types defined after it.
[[nodiscard]] auto render_nested_type_defined_late(const ir_declaration& type, const ir_declaration& member,
                                     lowering_options options) -> line_text;

// Appends the result structs of the member functions of `type` and its nested
// types that are defined after the outermost type, each qualified and after
// the template heads of its enclosing types.
auto render_named_return_structs_defined_after(const ir_declaration& type,
                                               const lowering_options& options, line_text& result,
                                               std::string heads = {}, std::string qualifier = {},
                                               const enclosing_type* outer = nullptr) -> void;

// The out-of-line definitions of the member functions of `type` and its nested
// types, each at its own line, without the object aliases and functions
// defined early, or (`early`) only those; `heads` holds the template heads of the enclosing types,
// and `enclosing` each of them with its qualifier.
auto render_out_of_line_members(
    const ir_declaration& type, lowering_options expression_options,
    std::vector<line_chunk>& result, bool early = false, std::string heads = {},
    std::string qualifier = {},
    std::vector<std::pair<const ir_declaration*, std::string>> enclosing = {}) -> void;

// `[captures](params) mutable -> R { body }` from the function declaration
// standing in for an unnamed function expression.
// A lambda directly inside a member function with `this` also captures `this`,
// which its members and UFCS calls of member functions use; any other name of
// the enclosing function must be captured with `$`.
[[nodiscard]] auto render_function_expression(const ir_declaration& declaration,
                                const function_expression& expression,
                                lowering_options expression_options,
                                bool capture_this = false) -> line_text;


// A function expression's lambda, and the number of line breaks in its source.
struct rendered_lambda final {
    line_text text;
    std::uint32_t lines = 0;
};

// The function expressions of a program, which are rendered where they are
// used, not as declarations: the function that encloses each, which capture
// `this` or nothing, and the names in the source of each.
class function_expressions final {
public:
    // `lambdas` are the declarations standing in for the function expressions,
    // `identifiers` and `source_tokens` the identifier tokens and all tokens
    // of the source by position.
    function_expressions(const ir_program& input, const std::vector<const ir_declaration*>& lambdas,
                         const scope_model& scopes, const name_table& names,
                         const std::vector<const token*>& identifiers,
                         const std::vector<const token*>& source_tokens,
                         const lowering_options& options);
    function_expressions(const function_expressions&) = delete;
    auto operator=(const function_expressions&) -> function_expressions& = delete;

    // The names in each function expression's source, which its placeholder in
    // rendered text stands for until it is substituted. The source names a
    // capture `x$` as its `_N` name, so its expression's names are added.
    [[nodiscard]] auto source_names() const
        -> const std::map<std::string, std::set<std::string>, std::less<>>& {
        return source_names_;
    }
    // The function expressions without captures that do not capture `this`.
    [[nodiscard]] auto capture_free() const -> const std::set<std::string, std::less<>>& {
        return capture_free_;
    }
    // The first declaration of the function expression `name`, or null.
    [[nodiscard]] auto named(std::string_view name) const -> const ir_declaration*;
    // Whether a lambda is outside function bodies, directly or in the bodies of
    // other lambdas.
    [[nodiscard]] auto outside_function_bodies(const ir_declaration& lambda) const -> bool;
    // The lambda of the function expression `name`, if it is one.
    [[nodiscard]] auto render(const std::string& name) const -> std::optional<rendered_lambda>;

private:
    // The written function or lambda most nearly enclosing `lambda`, or null.
    [[nodiscard]] auto enclosing_function(const ir_declaration& lambda) const -> const ir_declaration*;
    [[nodiscard]] auto in_default_argument(const ir_declaration& lambda) const -> bool;
    // A lambda in a member function with `this`, directly or in other
    // lambdas, captures `this`; a default argument cannot.
    [[nodiscard]] auto in_member_with_this(const ir_declaration& lambda) const -> bool;
    // Whether every base of `type`, and of its bases, is a type declared here,
    // whose members lookup finds.
    [[nodiscard]] auto bases_known(const scope_model::entry& type) const -> bool;
    // A lambda in a member function with `this` captures `this` when its text,
    // its interpolations and the captures of the lambdas nested in it
    // included, names `this`, a non-static data member or member function of
    // a type, or a name that a base not declared here may declare, outside an
    // unevaluated operand. A name after `.` that is not called, or that the
    // call makes a member call, names a member of that object. Its own
    // captures are evaluated outside it, and its text has none.
    // Whether a function expression in a member function with `this` needs
    // `this`: a name in it binds to a member with `this`, or a called name
    // after `.` makes a UFCS call whose fallback `f(x, args)` names one.
    [[nodiscard]] auto captures_this(const ir_declaration& lambda) const -> bool;

    const ir_program& input_;
    const scope_model& scopes_;
    const name_table& names_;
    const std::vector<const token*>& source_tokens_;
    const lowering_options& options_;
    std::map<std::string, std::set<std::string>, std::less<>> source_names_;
    std::set<std::string, std::less<>> capture_free_;
    // The first lambda of each name.
    std::unordered_map<std::string_view, const ir_declaration*> lambdas_named_;
    // The written function or lambda most nearly enclosing each lambda; a
    // generated member spans its whole type.
    std::unordered_map<const ir_declaration*, const ir_declaration*> innermost_enclosing_;
    std::vector<source_span> unsafe_blocks_;
};

}
