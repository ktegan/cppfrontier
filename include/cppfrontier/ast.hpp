#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include <cppfrontier/expression.hpp>
#include <cppfrontier/source.hpp>
#include <cppfrontier/type.hpp>

namespace cppfrontier {

using symbol_id = std::uint64_t;
constexpr symbol_id invalid_symbol = 0;

struct ast_node {
    source_span span;
};

struct expression_statement final : ast_node {
    parsed_expression text;
};

// `virtual`, `override`, or `final` before `this`.
enum class virtual_specifier : std::uint8_t { none, virtual_function, override_function, final_function };

struct parameter final {
    passing_style passing = passing_style::in;
    type_id type;
    std::string name;
    source_span name_span;
    // `x: int = 1`; emitted only where the function is first declared.
    parsed_expression default_value;
    virtual_specifier this_specifier = virtual_specifier::none;
    // `implicit out this`: a default constructor that is not `explicit`.
    bool is_implicit = false;
    // `args...: T` declares a function parameter pack.
    bool is_variadic = false;
};

// A parameter with an initializer: a statement parameter `(x := value)` or a
// named return value `-> (x: int = value)`.
struct initialized_parameter final {
    parameter value;
    parsed_expression initializer;
};

// Whether the statement parameter `value` is a new object constructed from a
// parenthesized list, `(x: T = (args))`: a typed `in` one, a `T const`, or a
// `move` or `forward` one whose type deduces nothing, a `T`, from a list
// `()`, `(a, b)` or `(xs...)`; such a one binds one value `(x)` as `= x` does.
[[nodiscard]] inline auto constructs_from_list(const initialized_parameter& value) -> bool {
    const auto& type = value.value.type;
    const auto passing = value.value.passing;
    if (!value.initializer.source().starts_with('(') || type.is_wildcard()) return false;
    if (passing == passing_style::in) return true;
    if ((passing != passing_style::move && passing != passing_style::forward) ||
        type.core().is_wildcard()) {
        return false;
    }
    const auto& tree = value.initializer.tree();
    return tree.root.children.size() == 1 && is_list_group(tree.tokens, tree.root.children.front());
}

[[nodiscard]] inline auto is_main_args_parameter(const parameter& value) noexcept -> bool {
    return value.name == "args" && value.passing == passing_style::in &&
        value.type.is_wildcard() && !value.type.is_cpp1_auto();
}

enum class declaration_kind : std::uint8_t {
    function,
    object,
    namespace_node,
    type,
    concept_declaration,
    using_declaration,
};

enum class access_kind : std::uint8_t { default_access, public_access, protected_access, private_access };

enum class declaration_scope : std::uint8_t { file, namespace_scope, type_scope, function_scope };

enum class return_deduction : std::uint8_t {
    none,
    by_value,
    by_forwarding,
    by_forwarding_ref,
    by_forwarding_typed,
};

struct template_parameter final {
    std::string name;
    source_span name_span;
    // A value parameter's type, such as `i32` in `N: i32`, or `_`; empty for a
    // type parameter, `T` or `T: type`.
    type_id type;
    // A type parameter's default type.
    type_id default_type;
    // A value parameter's default value.
    parsed_expression default_value;
    // `T: A & B` or `T: A | B` (experiment `type-operators`): the parameter is a
    // type and the declaration requires the conjunction or disjunction. Also
    // `T: C<T>` and `T: C<U>, U`, whose concept names a parameter that a Cpp1
    // template head has not declared yet.
    type_id constraint;
    bool is_variadic = false;

    [[nodiscard]] auto is_type_parameter() const noexcept -> bool { return type.empty(); }
    [[nodiscard]] auto has_default() const noexcept -> bool {
        return !default_type.empty() || !default_value.empty();
    }
};

// The `<group, flags...>(condition, message)` of a contract; an empty group is
// the default group.
struct contract_clause {
    // Where the `pre`, `post` or `assert` begins in the source.
    source_position begin;
    parsed_expression group;
    std::vector<parsed_expression> flags;
    parsed_expression condition;
    parsed_expression message;

    [[nodiscard]] auto is_unevaluated() const -> bool { return group.source() == "unevaluated"; }
    // The group as an expression, as in `assert<group*>(c)`; empty for the
    // default group and `unevaluated`.
    [[nodiscard]] auto group_expression() const -> const parsed_expression& {
        static const auto none = parsed_expression{};
        const auto& name = group.source();
        return name == "_" || name == "default" || is_unevaluated() ? none : group;
    }
};

// A function's `pre<group, flags...>(condition, message)` or `post(...)`.
// Each capture `x$` in a postcondition reads as a name bound to `x` on entry.
struct function_contract final : contract_clause {
    struct capture final {
        std::string name;
        parsed_expression expression;
    };

    bool is_post = false;
    std::vector<capture> captures;
};

// A metafunction applied to a type, such as `@enum<u8>`.
struct metafunction_use final {
    struct argument final {
        // As written.
        std::string text;
        source_span span;
    };
    std::string name;
    // Where `@name` is written.
    source_span span;
    std::vector<argument> arguments;

    [[nodiscard]] auto has_arguments_of(const metafunction_use& other) const -> bool {
        return std::ranges::equal(arguments, other.arguments, {}, &argument::text, &argument::text);
    }
};

struct declaration_signature {
    declaration_kind kind = declaration_kind::object;
    access_kind access = access_kind::default_access;
    std::string name;
    // The declared type; a function's return type.
    type_id type;
    return_deduction deduction = return_deduction::none;
    std::vector<template_parameter> template_parameters;
    parsed_expression requires_clause;
    // Where the clause is, and the `"message"` of `requires C else "message"`.
    source_span requires_span;
    std::string requires_message;
    std::vector<parameter> parameters;
    // `-> (name: type, ...)`; `type` then names the generated result struct.
    std::vector<initialized_parameter> named_returns;
    std::vector<metafunction_use> metafunctions;
    declaration_scope scope = declaration_scope::file;
    bool is_entry_point = false;
    // A function declared with `==`.
    bool is_constexpr = false;
    // A function declared `throws`.
    bool throws = false;
    // Experiment `checked-noexcept`: a function declared `noexcept`.
    bool is_noexcept = false;
    // Experiment `typed-throws`: the `E` of a function declared `throws(E)`,
    // whose `type` is then `std::expected<T, E>`.
    type_id error_type;
    // A `final type`.
    bool is_final = false;
    // Experiment `trait`: `Item: type;` in a `@trait`, an associated type.
    bool is_associated_type = false;
    // Experiment `lazy`: a `name: lazy T = init` object, initialized on first use.
    bool is_lazy = false;
    std::vector<function_contract> contracts;
};

// The type a function returns when it does not fail: `T` for `throws(E) -> T`.
[[nodiscard]] inline auto success_type(const declaration_signature& declaration) noexcept
    -> const type_id& {
    return declaration.error_type.empty() ? declaration.type
                                          : declaration.type.components.back().arguments.front();
}

// The first use of the metafunction `name` on `declaration`, or null.
[[nodiscard]] inline auto metafunction_use_of(const declaration_signature& declaration,
                                              std::string_view name) noexcept
    -> const metafunction_use* {
    const auto found = std::ranges::find(declaration.metafunctions, name, &metafunction_use::name);
    return found == declaration.metafunctions.end() ? nullptr : &*found;
}

[[nodiscard]] inline auto has_metafunction(const declaration_signature& declaration,
                                           std::string_view name) noexcept -> bool {
    return metafunction_use_of(declaration, name) != nullptr;
}

// Receiver and special-member shapes. `this` must be the first parameter and
// `that` the second.
[[nodiscard]] inline auto is_this_parameter(const parameter& value) noexcept -> bool {
    return value.name == "this";
}

[[nodiscard]] inline auto is_that_parameter(const parameter& value) noexcept -> bool {
    return value.name == "that";
}

[[nodiscard]] inline auto receiver(const declaration_signature& declaration) noexcept
    -> const parameter* {
    return !declaration.parameters.empty() && is_this_parameter(declaration.parameters.front())
        ? &declaration.parameters.front() : nullptr;
}

[[nodiscard]] inline auto has_receiver(const declaration_signature& declaration,
                                       passing_style passing) noexcept -> bool {
    const auto* value = receiver(declaration);
    return value != nullptr && value->passing == passing;
}

[[nodiscard]] inline auto that_parameter(const declaration_signature& declaration) noexcept
    -> const parameter* {
    return declaration.parameters.size() > 1 && is_that_parameter(declaration.parameters[1])
        ? &declaration.parameters[1] : nullptr;
}

[[nodiscard]] inline auto is_special_operator(const declaration_signature& declaration,
                                              passing_style receiver_passing) noexcept -> bool {
    return declaration.kind == declaration_kind::function && declaration.name == "operator=" &&
        has_receiver(declaration, receiver_passing);
}

// `operator=: (out this, ...)` is a constructor.
[[nodiscard]] inline auto is_value_set_constructor(const declaration_signature& declaration) noexcept
    -> bool {
    return is_special_operator(declaration, passing_style::out);
}

// `operator=: (inout this, ...)` is an assignment.
[[nodiscard]] inline auto is_value_set_assignment(const declaration_signature& declaration) noexcept
    -> bool {
    return is_special_operator(declaration, passing_style::inout);
}

// `operator=: (move this)` is a destructor.
[[nodiscard]] inline auto is_destructor(const declaration_signature& declaration) noexcept
    -> bool {
    return is_special_operator(declaration, passing_style::move);
}

enum class statement_kind : std::uint8_t {
    expression,
    discard_statement,
    block,
    try_statement,
    if_statement,
    while_statement,
    do_statement,
    for_statement,
    break_statement,
    continue_statement,
    return_statement,
    declaration_statement,
    destructuring_statement,
    using_declaration,
    contract_statement,
    // Experiment `defer`: a block that runs when its enclosing block exits.
    defer_statement,
    // An `unsafe` block: a block whose runtime checks are not emitted.
    unsafe_block,
};

// Identifies a statement, so that analysis results about it survive copies
// of the IR. Unique within the process.
using statement_id = std::uint64_t;

[[nodiscard]] inline auto next_statement_id() noexcept -> statement_id {
    static auto next = std::atomic<statement_id>{0};
    return next.fetch_add(1, std::memory_order_relaxed) + 1;
}

struct statement;
using statement_list = std::vector<std::unique_ptr<statement>>;

// Shared by the AST and IR; the IR builder copies statements and assigns symbols.
// `form` holds the data of the kind: see `form_of`.
struct statement final : ast_node {
    struct declaration_data final {
        symbol_id symbol = invalid_symbol;
        std::string name;
        type_id type;
        parsed_expression initializer;
        std::string alias;
        std::vector<template_parameter> template_parameters;
        declaration_kind kind = declaration_kind::object;
        bool is_alias = false;
        bool is_static = false;
        // A local holding one of the function's named return values.
        bool is_named_return = false;
    };

    struct handler final {
        parameter caught;
        statement_list body;
    };

    // A name that a destructuring, a condition's pattern test or a
    // let-else declares.
    struct binding final {
        std::string name;
        source_span span;
        symbol_id symbol = invalid_symbol;
    };

    // `expression`, `discard_statement` and `return_statement`; a bare
    // `return` has empty text.
    struct expression_form final {
        parsed_expression text;
    };

    struct declaration_form final {
        // `name = initializer;`, or the statement text when it declares nothing.
        parsed_expression text;
        std::optional<declaration_data> declaration;
        // A let-else, `name := value as T else { ... }`, whose
        // initializer is `value as T`, runs `else_body` unless `value is T`.
        statement_list else_body;
        source_span else_keyword;
        bool is_let_else = false;
    };

    // `(a, b) := initializer;`: a deduced local
    // for each element of the initializer, in order; `_` discards an element.
    struct destructuring_form final {
        using binding = statement::binding;
        std::vector<binding> bindings;
        parsed_expression initializer;
        // A let-else, `(a, b) := value as T else { ... }`.
        statement_list else_body;
        source_span else_keyword;
        bool is_let_else = false;
    };

    struct using_form final {
        std::string name;
    };

    // `assert<group, flags...>(condition, message)`.
    using contract_form = contract_clause;

    // `break_statement` and `continue_statement`.
    struct jump_form final {
        std::string label;
        // The target loop's `label_instance`.
        std::size_t label_instance = 0;
        // Whether the target is not the innermost enclosing loop, so the
        // jump is a Cpp1 `goto`.
        bool crosses_loops = false;
    };

    // `block`, `try_statement`, `defer_statement` and `unsafe_block`; only a
    // try has handlers.
    // A block with parameters is a parameterized statement, and its body holds
    // that statement.
    struct block_form final {
        statement_list body;
        std::vector<handler> handlers;
        std::vector<initialized_parameter> parameters;
    };

    struct if_form final {
        parsed_expression condition;
        statement_list body;
        // A plain `else` holds its statements; `else if` holds one if-statement
        // with `is_else_if` set.
        statement_list else_body;
        // The names the condition's pattern tests bind, in order, in scope in the body.
        std::vector<binding> bindings;
        bool has_else = false;
        bool is_else_if = false;
        bool is_constexpr = false;
    };

    // `while_statement`, `do_statement` and `for_statement`. A for statement's
    // condition is its range.
    struct loop_form final {
        std::string label;
        parsed_expression condition;
        parsed_expression next;
        std::optional<parameter> range_parameter;
        statement_list body;
        // The names a while condition's pattern tests bind, in order, in scope in the body.
        std::vector<binding> bindings;
        // The number of earlier loops of the function with this label, which
        // gives each loop its own Cpp1 labels.
        std::size_t label_instance = 0;
        // Whether a jump from a nested loop targets this loop, which then
        // has Cpp1 labels.
        bool needs_labels = false;
    };

    using form_type = std::variant<expression_form, declaration_form, destructuring_form,
                                   using_form, jump_form, block_form, if_form, loop_form,
                                   contract_form>;

    statement_kind kind = statement_kind::expression;
    symbol_id symbol = invalid_symbol;
    // A copy of the statement keeps its id.
    statement_id id = next_statement_id();
    // Experiment `typed-throws`: `throw(e);` in a function declared
    // `throws(E)`, a `return_statement` that returns the error `(e)`.
    bool is_failure = false;
    form_type form;

    statement() = default;
    explicit statement(statement_kind value) : kind{value}, form{form_of(value)} {}

    [[nodiscard]] static auto form_of(statement_kind kind) -> form_type {
        switch (kind) {
        case statement_kind::declaration_statement: return declaration_form{};
        case statement_kind::destructuring_statement: return destructuring_form{};
        case statement_kind::using_declaration: return using_form{};
        case statement_kind::break_statement:
        case statement_kind::continue_statement: return jump_form{};
        case statement_kind::block:
        case statement_kind::try_statement:
        case statement_kind::defer_statement:
        case statement_kind::unsafe_block: return block_form{};
        case statement_kind::if_statement: return if_form{};
        case statement_kind::while_statement:
        case statement_kind::do_statement:
        case statement_kind::for_statement: return loop_form{};
        case statement_kind::contract_statement: return contract_form{};
        default: return expression_form{};
        }
    }

    template <typename Form>
    [[nodiscard]] auto as() -> Form& { return std::get<Form>(form); }
    template <typename Form>
    [[nodiscard]] auto as() const -> const Form& { return std::get<Form>(form); }
    template <typename Form>
    [[nodiscard]] auto is() const noexcept -> bool { return std::holds_alternative<Form>(form); }
};

// The expression text of an expression or declaration statement.
[[nodiscard]] inline auto statement_text(const statement& value) -> const parsed_expression* {
    if (const auto* form = std::get_if<statement::expression_form>(&value.form)) return &form->text;
    if (const auto* form = std::get_if<statement::declaration_form>(&value.form)) return &form->text;
    return nullptr;
}

// Calls `visit` on each statement list nested directly in `value`, in source order.
template <typename Statement, typename Visitor>
auto for_each_nested_list(Statement& value, Visitor&& visit) -> void {
    std::visit([&](auto& form) {
        using form_type = std::remove_cvref_t<decltype(form)>;
        if constexpr (std::is_same_v<form_type, statement::block_form>) {
            visit(form.body);
            for (auto& handler : form.handlers) visit(handler.body);
        }
        else if constexpr (std::is_same_v<form_type, statement::if_form>) {
            visit(form.body);
            visit(form.else_body);
        }
        else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
            visit(form.body);
        }
        else if constexpr (std::is_same_v<form_type, statement::declaration_form> ||
                           std::is_same_v<form_type, statement::destructuring_form>) {
            if (form.is_let_else) visit(form.else_body);
        }
    }, value.form);
}

// Calls `visit` with each `return` in `statements` and whether it has a value.
template <typename Visitor>
auto for_each_return(const statement_list& statements, Visitor&& visit) -> void {
    for (const auto& current : statements) {
        if (current->kind == statement_kind::return_statement) {
            visit(*current, !current->template as<statement::expression_form>().text.empty());
        }
        for_each_nested_list(*current, [&](const auto& nested) { for_each_return(nested, visit); });
    }
}

// A block body; its span is from `{` through `}`.
struct function_body final : ast_node {
    statement_list statements;
};

struct declaration final : ast_node, declaration_signature {
    using node_kind = declaration_kind;
    std::vector<std::unique_ptr<declaration>> members;
    source_span body_span;
    std::unique_ptr<expression_statement> body;
    std::unique_ptr<function_body> block_body;
    parsed_expression alias;
    std::string using_name;
    // A pack using-declaration `using Ts::f...;`.
    bool using_pack = false;
};

struct ast final {
    std::vector<std::unique_ptr<declaration>> declarations;
};
}
