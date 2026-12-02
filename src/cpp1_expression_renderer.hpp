#pragma once

#include <cppfrontier/experiments.hpp>
#include <cppfrontier/expression.hpp>

#include "cpp1_type_renderer.hpp"
#include "scope_model.hpp"

#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cppfrontier {

// The statements that `e?` operands hoist before the statement being rendered
// (the `try-operator` experiment): `auto&& name = e; if (!name) return ...;`.
struct try_hoisting final {
    std::vector<std::string> statements;
    // Names issued so far in the translation unit.
    std::size_t count = 0;
};

// A deferred local or `out` parameter, which rendered text uses through its wrapper.
struct wrapped_parameter final {
    std::string name;
    // The Cpp1 type, or empty when deduced.
    std::string type;
    // An `out` parameter, which every assignment constructs.
    bool out = false;
    // The declaration, which applies only where `name` finds it.
    const scope_model::entry* entry = nullptr;
};

// The wrapped parameters that rendered text may name, in the order they were
// added. Copies share them until one adds another, so that the options of
// each statement copy in constant time.
class wrapped_parameter_list final {
public:
    wrapped_parameter_list() = default;
    wrapped_parameter_list(std::initializer_list<wrapped_parameter> values) {
        for (const auto& value : values) push_back(value);
    }

    auto push_back(wrapped_parameter value) -> void {
        if (filter_) *this = materialized();
        if (!storage_) storage_ = std::make_shared<storage>();
        else if (storage_.use_count() > 1) storage_ = std::make_shared<storage>(*storage_);
        storage_->positions[value.name].push_back(storage_->items.size());
        storage_->items.push_back(std::move(value));
    }

    // The parameters that a text naming `names`, or any name when there is
    // no set, can use at `point`: each it names that lookup finds there. It
    // is found lazily, since a text that may name any, through a string or a
    // function expression, names few.
    [[nodiscard]] auto applied(std::optional<std::set<std::string, std::less<>>> names,
                               const scope_model* scopes, scope_point point) const
        -> wrapped_parameter_list {
        auto result = filter_ ? materialized() : *this;
        result.filter_ = std::make_shared<const filter>(filter{std::move(names), scopes, point});
        return result;
    }

    [[nodiscard]] auto items() const -> const std::vector<wrapped_parameter>& {
        static const auto none = std::vector<wrapped_parameter>{};
        if (filter_) {
            if (!filtered_) filtered_ = std::make_shared<const std::vector<wrapped_parameter>>(
                materialized().items());
            return *filtered_;
        }
        return storage_ ? storage_->items : none;
    }
    [[nodiscard]] auto begin() const { return items().begin(); }
    [[nodiscard]] auto end() const { return items().end(); }

    // The first parameter named `name`, or null.
    [[nodiscard]] auto find(std::string_view name) const -> const wrapped_parameter* {
        if (!storage_ || (filter_ && filter_->names && !filter_->names->contains(name))) {
            return nullptr;
        }
        const auto found = storage_->positions.find(name);
        if (found == storage_->positions.end()) return nullptr;
        for (const auto position : found->second) {
            const auto& value = storage_->items[position];
            if (!filter_ || applies(value)) return &value;
        }
        return nullptr;
    }

private:
    struct storage final {
        std::vector<wrapped_parameter> items;
        std::map<std::string, std::vector<std::size_t>, std::less<>> positions;
    };
    struct filter final {
        std::optional<std::set<std::string, std::less<>>> names;
        const scope_model* scopes = nullptr;
        scope_point point;
    };

    // Whether `value`, which the text names, is the declaration the name finds.
    [[nodiscard]] auto applies(const wrapped_parameter& value) const -> bool {
        return filter_->scopes == nullptr || value.entry == nullptr || !filter_->point.valid() ||
            filter_->scopes->lookup(value.name, filter_->point) == value.entry;
    }

    // The parameters that apply, without a filter.
    [[nodiscard]] auto materialized() const -> wrapped_parameter_list {
        auto result = wrapped_parameter_list{};
        if (!storage_) return result;
        for (const auto& value : storage_->items) {
            if ((!filter_->names || filter_->names->contains(value.name)) && applies(value)) {
                result.push_back(value);
            }
        }
        return result;
    }

    std::shared_ptr<storage> storage_;
    std::shared_ptr<const filter> filter_;
    mutable std::shared_ptr<const std::vector<wrapped_parameter>> filtered_;
};

struct cpp1_expression_options {
    using wrapped_parameter = cppfrontier::wrapped_parameter;

    bool check_division_by_zero = true;
    bool check_subscripts = true;
    bool check_null_dereference = true;
    // `<`, `<=`, `>` and `>=` through `cpp2::impl::cmp_*`, which rejects mixed-sign integers.
    bool check_comparisons = true;
    experiment_set experiments;
    // With experiment `checked-arithmetic`: `+`, `-`, `*`, `/`, `%`, unary `-`,
    // their compound assignments, `++` and `--` on known integers through
    // `cpp2::checked_*`.
    bool check_arithmetic = true;
    // The captures of the function expression whose body is rendered that
    // are known integers, as `_0` for `x$` of an `int` `x`.
    std::vector<std::string> integer_captures;
    // UFCS calls use the `_NONLOCAL` macros, for code outside function bodies.
    bool nonlocal = false;
    // `x.f(args)` is a member call, as in the operand of `decltype` in a type,
    // which is rendered without name lookup.
    bool member_calls = false;
    // The text is a `requires` clause or part of a type, which is a constant
    // or unevaluated, so a chained comparison repeats its middle operands
    // instead of holding them in a lambda, which differs in each declaration
    // of a template. A division is not checked, since dividing by zero is not
    // a constant, and an `as` passes no source location, a default argument
    // that Clang cannot mangle in a template's signature.
    bool constant = false;
    // The text is a value template argument in a type, rendered without
    // `scopes`, where a name may be a type or a constant.
    bool type_argument = false;
    // Name lookup for the rendered text, which appears at `point`.
    const scope_model* scopes = nullptr;
    scope_point point;
    // Template parameters the text names as dependent scopes, for text that
    // has no `scopes`, as an expression in a type.
    std::vector<std::string> dependent_names;
    // Values of fundamental type the text names, for text that has no `scopes`.
    std::vector<std::string> fundamental_names;
    wrapped_parameter_list wrapped_parameters;
    // Definite last uses in the rendered text, which render as rvalues.
    const std::vector<last_use>* last_uses = nullptr;
    // The assignments in the rendered text that construct a deferred local;
    // another assignment to one assigns its `.value()`.
    const std::vector<construction>* constructions = nullptr;
    // The `try-operator` experiment: where `?` operands are hoisted.
    try_hoisting* try_hoists = nullptr;
    // Where `render_cpp1_expression` declares each value that the whole text
    // refers into (see `cpp1_condition_operand::roots`), named after
    // `held_roots_name`, so that a reference bound to the text keeps it alive.
    std::string* held_roots = nullptr;
    std::string held_roots_name;
    // The function expressions whose lambdas capture nothing; any other may
    // capture.
    const std::set<std::string, std::less<>>* capture_free_lambdas = nullptr;
};

// Experiment `lazy`: a lazy object, which every rendered expression reads
// through `.value()`. A name applies where lookup finds its symbol, or
// everywhere when the expression has no `point`.
struct lazy_object final {
    std::string name;
    symbol_id symbol = invalid_symbol;
};

// Makes `objects` the lazy objects of every expression rendered on this thread
// while it lives, in any position: a body, an initializer, a default argument
// or a signature. Lowering one program creates one.
class lazy_objects_scope final {
public:
    explicit lazy_objects_scope(std::vector<lazy_object> objects);
    ~lazy_objects_scope();
    lazy_objects_scope(const lazy_objects_scope&) = delete;
    auto operator=(const lazy_objects_scope&) -> lazy_objects_scope& = delete;

private:
    std::vector<lazy_object> objects_;
    const std::vector<lazy_object>* previous_;
};

// The runtime checks that the `-no-*-checks` flags leave on.
struct runtime_checks final {
    bool division_by_zero = true;
    bool subscripts = true;
    bool null_dereference = true;
    bool comparisons = true;
    // Experiment `checked-arithmetic`.
    bool arithmetic = true;
};

// Makes `checks`, and those of the enclosing scope, the runtime checks of
// every expression rendered on this thread while it lives, in any position,
// as for `lazy_objects_scope`. Lowering one program creates one, and an
// `unsafe` block (experiment `unsafe`) one without checks.
class runtime_checks_scope final {
public:
    explicit runtime_checks_scope(runtime_checks checks);
    ~runtime_checks_scope();
    runtime_checks_scope(const runtime_checks_scope&) = delete;
    auto operator=(const runtime_checks_scope&) -> runtime_checks_scope& = delete;

private:
    runtime_checks checks_;
    const runtime_checks* previous_;
};

// Enables `experiments`, with those of the enclosing scope, in every
// expression rendered on this thread while it lives, in any position, as for
// `lazy_objects_scope`. Lowering one program creates one.
class experiments_scope final {
public:
    explicit experiments_scope(experiment_set experiments);
    ~experiments_scope();
    experiments_scope(const experiments_scope&) = delete;
    auto operator=(const experiments_scope&) -> experiments_scope& = delete;

private:
    experiment_set experiments_;
    const experiment_set* previous_;
};

// Turns off the runtime checks that the `-no-*-checks` flags control, and
// checked arithmetic, as for code inside an `unsafe` block (experiment `unsafe`).
inline auto disable_runtime_checks(cpp1_expression_options& options) -> void {
    options.check_division_by_zero = false;
    options.check_subscripts = false;
    options.check_null_dereference = false;
    options.check_comparisons = false;
    options.check_arithmetic = false;
}

[[nodiscard]] auto render_cpp1_expression(
    std::string_view text, cpp1_expression_options options = {}) -> std::string;
[[nodiscard]] auto render_cpp1_expression(
    const parsed_expression& expression, cpp1_expression_options options = {}) -> std::string;

// Whether `expression` is known to have an integer type at `options.point`,
// for the `checked-arithmetic` experiment.
[[nodiscard]] auto is_known_integer(const parsed_expression& expression,
                                    const cpp1_expression_options& options) -> bool;

// Each item of `expression` when it is a list `(a, b, ...)` (see `whole_list`),
// else the whole expression.
[[nodiscard]] auto render_cpp1_expression_items(
    const parsed_expression& expression, cpp1_expression_options options = {})
    -> std::vector<std::string>;

// An operand of the top-level `&&` chain of a condition with pattern tests
// (experiment `condition-bindings`): a test, or for a pattern test the
// subject, its test of the name that holds it, its bindings' declarations,
// and the compile-time conditions, nested in turn, under which they are valid.
struct cpp1_condition_operand final {
    // The declarations `auto&& name_root_k = value;`, before the subject's,
    // of each temporary the subject refers into through member accesses,
    // subscripts, member calls and `as` casts, as `mk()` in `mk()[1]`, which
    // the subject reads through them, so that they live as long as it does.
    std::string roots;
    std::string subject;
    std::string test;
    std::string bindings;
    std::vector<std::string> guards;
    // The operand's first token.
    std::size_t first = 0;
};

// The operands of `condition`, whose pattern test `k` holds its subject in
// `name` followed by `k`.
[[nodiscard]] auto render_cpp1_condition(const parsed_expression& condition,
                                         cpp1_expression_options options, std::string_view name)
    -> std::vector<cpp1_condition_operand>;
// A let-else initializer `value as T` (experiment `let-else`) whose value is
// held in `name`: the value, the test `name is T`, and in `bindings`, `name as T`.
[[nodiscard]] auto render_cpp1_let_else(const parsed_expression& initializer,
                                        cpp1_expression_options options, std::string_view name)
    -> cpp1_condition_operand;
// Tokens `first` to `last` as a type, with the names that depend on a template
// parameter found from `point`, or in `parameters`, marked; see `mark_dependent_names`.
[[nodiscard]] auto parse_dependent_type(const std::vector<expression_token>& tokens,
                                        std::size_t first, std::size_t last,
                                        const scope_model* scopes, scope_point point,
                                        std::vector<std::string> parameters = {},
                                        type_parse_options type_options = {}) -> type_id;
[[nodiscard]] auto parse_dependent_type(std::string_view text, const scope_model* scopes,
                                        scope_point point,
                                        std::vector<std::string> parameters = {},
                                        type_parse_options type_options = {}) -> type_id;

// `type` with each `decltype(x)` of a deferred local or `out` parameter `x` in
// `wrapped` replaced by `x`'s declared type, not that of its wrapper.
[[nodiscard]] auto with_declared_types(
    type_id type, const wrapped_parameter_list& wrapped)
    -> type_id;
// `type` with each `decltype(e)` and value argument rendered as in a function
// body with `options`, where `x.f()` is a UFCS call, not a member call.
[[nodiscard]] auto with_body_expressions(type_id type, const cpp1_expression_options& options)
    -> type_id;
// `type` with each `decltype(x)`, or `decltype(x)::member`, whose `x` finds a
// deferred local or `out` parameter at `options.point` replaced by its declared
// type; without a point, those in `options.wrapped_parameters`; and qualified
// as by `qualify_dependent_base_types`.
[[nodiscard]] auto with_declared_types(type_id type, const cpp1_expression_options& options)
    -> type_id;
// Qualifies each name in `type` that names, at `point`, a nested type of a
// dependent base declared here, `vt` as `typename b<T>::vt`, since Cpp1 does
// not look into a dependent base.
auto qualify_dependent_base_types(type_id& type, const scope_model& scopes, scope_point point)
    -> void;
// Qualifies the types of the declarations, parameters and named returns in
// `program` so.
auto qualify_dependent_base_types(ir_program& program, const scope_model& scopes) -> void;

struct interpolation final {
    std::string expression;
    std::optional<std::string> format;
};
// The interpolations `(expr)$` and `(expr:format)$` in a string literal token, in order.
[[nodiscard]] auto read_interpolations(std::string_view literal) -> std::vector<interpolation>;
// The expressions of the interpolations in a string literal token, in order.
[[nodiscard]] auto interpolated_expressions(std::string_view literal) -> std::vector<std::string>;
// The offset in `literal` of the character at `offset` in the interpolated
// expression `ordinal` of `interpolated_expressions(literal)`.
[[nodiscard]] auto interpolated_offset(std::string_view literal, std::size_t ordinal,
                                       std::size_t offset) -> std::size_t;
// The offset in `literal` of the character `extra` characters into token
// `token` of `parsed`, the interpolated expression `ordinal` of
// `interpolated_expressions(literal)`.
[[nodiscard]] auto interpolated_token_offset(std::string_view literal, std::size_t ordinal,
                                             const expression_text& parsed, std::size_t token,
                                             std::size_t extra = 0) -> std::size_t;
// The offset in `literal` and the size of the token that `path` names in its
// interpolations, as a mention's path does: an interpolation's ordinal and a
// token of its expression, then the same for a string literal token there.
[[nodiscard]] auto interpolated_path_offset(std::string_view literal,
                                            std::span<const std::size_t> path)
    -> std::optional<std::pair<std::size_t, std::size_t>>;
// Whether the subject `node` of an `is` or `inspect` is visibly a type at
// `point`, which makes `node is X` a compile-time query on the type.
[[nodiscard]] auto is_type_subject(const std::vector<expression_token>& tokens,
                                   const expression& node, const scope_model& scopes,
                                   scope_point point) -> bool;
// Whether `T{x}`, initializing `type` from the one value `value` over
// `tokens`, may take an `x` that is already a `T` as the one element of an
// initializer_list constructor, so that `cpp2::impl::braced<T>(x)` initializes
// it instead: `value` is not a literal, a grouped list `((a, b))` or a pack
// expansion `(xs...)`, and `type`, possibly `const`, names a class template's
// specialization, a type of this translation unit that declares an
// initializer_list constructor, a type template parameter that no `forward`
// parameter deduces (as a reference), or an alias of one of these.
[[nodiscard]] auto initializes_through_braced(const type_id& type,
                                              const std::vector<expression_token>& tokens,
                                              const expression& value,
                                              const scope_model* scopes, scope_point point)
    -> bool;
// Whether `value` is a constant whose narrowing `T{x}` checks by its value: a
// literal, possibly grouped or signed, `true`, `false` or `nullptr`, a
// `sizeof`, `sizeof...` or `alignof`, a name of an object declared with `==`
// or of a value template parameter, or a binary operation on these.
[[nodiscard]] auto is_constant_value(const std::vector<expression_token>& tokens,
                                     const expression& value, const scope_model* scopes,
                                     scope_point point) -> bool;
// Whether the expression `:T = x`, with `T` the `type` and `x` the one value
// `value`, is `cpp2::impl::braced<T>(x)`: where `initializes_through_braced`,
// and, for an `x` that is not a literal or a list, where `T` may be a Cpp1
// reference, which GCC's `T{x}` does not bind to `x`: it is visibly one, or a
// type template parameter that a `forward` parameter deduces.
// Whether `type` may be a Cpp1 reference: it is visibly one, or a type
// template parameter that a `forward` parameter deduces, or with
// `any_parameter` any type template parameter.
[[nodiscard]] auto may_be_reference_type(const type_id& type, const scope_model* scopes,
                                         scope_point point, bool any_parameter = false) -> bool;
[[nodiscard]] auto value_initializes_through_braced(const type_id& type,
                                                    const std::vector<expression_token>& tokens,
                                                    const expression& value,
                                                    const scope_model* scopes, scope_point point)
    -> bool;
// Whether `name` is a Cpp2 support name such as `finally`, which Cpp1 spells `cpp2::finally`.
[[nodiscard]] auto is_cpp2_support_name(std::string_view name) -> bool;
// Whether `name` renders as `cpp2::name` in an expression: a support name, and
// with `checked-arithmetic` a `wrapping_*` helper. Declaring one is an error.
[[nodiscard]] auto is_cpp2_support_name(std::string_view name, const experiment_set& experiments)
    -> bool;

// The operator between operands `index - 1` and `index` of the binary `node`,
// as one string: `>=` may be lexed as `>` `=`.
[[nodiscard]] auto binary_operator(const std::vector<expression_token>& tokens,
                                   const expression& node, std::size_t index) -> std::string;
// The kind of a comparison operator in a chain: 'l' for `<` and `<=`, 'g' for
// `>` and `>=`, 'e' for `==`, 'n' for `!=`, or '\0' for another operator.
[[nodiscard]] auto comparison_kind(std::string_view op) noexcept -> char;

}
