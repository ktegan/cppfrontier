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
#include "function_expression_index.hpp"
#include "lowering_context.hpp"
#include "lowering_detail.hpp"
#include "member_placement.hpp"
#include "source_nodes.hpp"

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

// How the function being rendered returns its values.
struct return_rendering final {
    // What a bare `return;` returns in a function with named return values.
    std::string named_value;
    // A return that computes no value, `return;` or `return name;`, first
    // runs the postconditions; otherwise the guard's destructor runs them.
    bool runs_postconditions = false;
    // The function returns `-> forward`, a reference or by `decltype`, so a
    // returned name is the object itself unless it is the function's own.
    bool forwards = false;
    // The function returns a reference, `-> forward T` or `-> forward_ref _`.
    bool is_reference = false;
    // The function has one typed return, so a returned expression list such
    // as `(1, 2)` is list-initialized.
    bool braces_list = false;
    // The declared `-> T` return type as it begins `return T{1, 2};`, so that a
    // list may call an explicit constructor, and as it begins `return T{x};`
    // for a grouped `(x)`.
    std::string braced_type;
    std::string grouped_type;
    // The declared `-> T` return type, whose `(x)` is returned as
    // `cpp2::impl::braced<T>(x)` where `T{x}` may take an `x` of type `T`
    // as an initializer_list's element.
    const type_id* declared_type = nullptr;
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
    return_rendering returns;
    // Experiment `defer`: the names that are read after a `return`, by the
    // defers registered so far in the enclosing blocks or by a postcondition,
    // which the guard checks after the defers.
    std::shared_ptr<const name_list> deferred_names;
    // Where declarations are defined; null when every one is where it is declared.
    const declaration_placement* placement = nullptr;
    // In a `==` (constexpr) function or a function expression, whose
    // contracts may be checked in a constant evaluation.
    bool constant_evaluable = false;
    // The declaration that the one being rendered is defined ahead of: it and
    // the types declared after it are not yet defined.
    const ir_declaration* defined_ahead_of = nullptr;
    // A function defined outside its class and a namespace-scope object are
    // `inline`: in a header, to be defined in every translation unit that
    // includes it, and for the members of a type in an anonymous namespace.
    bool inline_definitions = false;
    // The types whose members are being rendered, innermost first.
    const enclosing_type* enclosing_types = nullptr;
    // The Cpp1 label of the innermost enclosing loop when a jump from a nested
    // loop names it, and whether an enclosing loop is named so.
    std::string loop_label;
    bool in_jump_target = false;

    // `placement`, or without one the default placement.
    [[nodiscard]] auto places() const -> const declaration_placement& {
        static const auto none = declaration_placement{};
        return placement != nullptr ? *placement : none;
    }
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

// How one declaration is rendered, which the declarations in it do not share.
struct declaration_form final {
    member_mode mode = member_mode::inline_body;
    // For a member defined outside its type, that type's name, as in `X::`,
    // and in `definition` mode the template heads of its enclosing types.
    std::string_view qualifier;
    std::string_view heads;
    // `[captures]<T>(params) mutable -> R`, which replaces the signature of the
    // function declaration standing in for a function expression.
    std::string lambda_head;
    // A function definition that is the function's first declaration, which
    // carries its default arguments.
    bool first_declaration = false;
    // A nested type declared earlier in its type, whose definition repeats
    // no template parameter defaults.
    bool declared_earlier = false;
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

[[nodiscard]] auto render_declaration(const ir_declaration& declaration,
                                      const lowering_options& expression_options,
                                      declaration_form form = {}) -> line_text;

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

// The lambda of the function expression `name` of `expressions`, if it is one.
[[nodiscard]] auto render_lambda(const function_expression_index& expressions,
                                 const std::string& name, const lowering_options& options)
    -> std::optional<rendered_lambda>;

}
