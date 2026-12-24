#pragma once

#include <cppfrontier/ir.hpp>

#include "chain.hpp"

#include <cstddef>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cppfrontier {

// Where a name is looked up: in `scope`, within its item `ordinal`. Items are
// a scope's declarations or statements, in source order.
struct scope_point final {
    static constexpr auto none = static_cast<std::size_t>(-1);
    std::size_t scope = none;
    std::size_t ordinal = none;

    [[nodiscard]] auto valid() const noexcept -> bool { return scope != none; }
};

// The scopes of a program and the declarations in each. Namespace and type
// scopes are unordered: each member is visible throughout. In function,
// block, statement-parameter and function-expression scopes, a declaration
// is visible from its own item onward, so a local is in scope in its own
// initializer. A function expression's scope is nested where it appears, and
// so is the statement-parameter scope of the names an inspect alternative or
// a for-comprehension binds, which spans the rest of it.
class scope_model final {
public:
    enum class scope_kind : std::uint8_t {
        namespace_scope,
        type,
        function,
        block,
        statement_parameters,
        function_expression,
    };

    enum class entry_kind : std::uint8_t {
        object,
        function,
        type,
        namespace_node,
        concept_declaration,
        parameter,
        // A statement parameter `(x := value)`, which is in scope in its initializer.
        statement_parameter,
        template_parameter,
        // `using N::name;`, which names `target`.
        using_name,
    };

    struct entry final {
        std::string name;
        entry_kind kind = entry_kind::object;
        symbol_id symbol = invalid_symbol;
        source_span span;
        std::size_t scope = scope_point::none;
        std::size_t ordinal = scope_point::none;
        // The scope a namespace, type or function opens.
        std::size_t inner = scope_point::none;
        // The declared type of an object or parameter, and of a value template
        // parameter; empty for a type template parameter. A binding
        // `is T as n` of an inspect alternative or a pattern test has type `T`.
        type_id type;
        // The concept constraining a type template parameter `T: C`.
        type_id concept_type;
        // The types, `Into<T, int>`, that the requires clause of a template
        // parameter's declaration joins by `&&`.
        std::vector<type_id> required;
        // The qualified name a using-declaration or namespace alias names.
        std::string target;
        // The type a type alias names.
        std::string alias;
        // The bases of a type, its `this: Base` members.
        std::vector<type_id> bases;
        // The template parameters of a Cpp2 template.
        std::span<const template_parameter> template_parameters;
        bool is_template = false;
        // A function whose first parameter is `this`.
        bool has_this = false;
        // A `static` local or an alias, which is not an ordinary local object.
        bool is_static_or_alias = false;
        // An object declared with `==`, or a value template parameter: a
        // constant expression.
        bool is_constant = false;
        // An object declared `==` to an integer literal, as `N: i32 == 10;`.
        bool is_literal_constant = false;
        // A function declared with `==`.
        bool is_constexpr_function = false;
        // A name that an inspect alternative or a for-comprehension binds,
        // `is T as n` or `do (x)`, in scope in the rest of it.
        bool is_expression_binding = false;
        // An object of deduced type initialized by a function expression with
        // template parameters, whose `operator()` is a template.
        bool holds_generic_function = false;
        const statement* declaring_statement = nullptr;
        const parameter* declared_parameter = nullptr;
        // The capture `x$` of a function expression that its `_N` declares.
        const function_expression::capture* declared_capture = nullptr;
        // The Cpp1 declaration of an entry that `lookup_cpp1` finds; such an
        // entry has no scope, and its span is the line's. For a declaration
        // of an included header, what it is to the file: a Cpp1 declaration
        // of its `#include` line.
        const cpp1_model::declaration* cpp1 = nullptr;
        // Declared in an included `.h2` header.
        bool included = false;

        // Where the entry is declared: the point its type, alias, target and
        // bases name things from, and its enclosing type is found from.
        [[nodiscard]] auto point() const noexcept -> scope_point { return {scope, ordinal}; }
    };

    explicit scope_model(const ir_program& program);
    // The memoized lookups hold pointers to entries.
    scope_model(const scope_model&) = delete;
    auto operator=(const scope_model&) -> scope_model& = delete;
    scope_model(scope_model&&) = default;
    auto operator=(scope_model&&) -> scope_model& = default;

    // The point of a statement in a function body, or of a statement parameter.
    [[nodiscard]] auto at(const statement& value) const -> scope_point;
    [[nodiscard]] auto at(const initialized_parameter& value) const -> scope_point;
    // The innermost point containing a source position.
    [[nodiscard]] auto at(source_position position) const -> scope_point;
    // Inside a declaration: a function's signature and body, or an object's initializer.
    [[nodiscard]] auto inside(symbol_id declaration) const -> scope_point;
    // Where a declaration appears; for a function expression, the expression's point.
    [[nodiscard]] auto outside(symbol_id declaration) const -> scope_point;

    // Unqualified or qualified lookup of `name` at `point`, through enclosing
    // scopes, members of enclosing types, and `using` declarations.
    [[nodiscard]] auto lookup(std::string_view name, scope_point point) const -> const entry*;
    // Likewise, finding only namespaces in the last part, as for the name of a
    // using-directive or a namespace alias's target.
    [[nodiscard]] auto lookup_namespace(std::string_view name, scope_point point) const
        -> const entry*;
    // The qualified `name` at `point` with a leading namespace alias replaced
    // by the namespace it names, through aliases.
    [[nodiscard]] auto without_namespace_aliases(std::string name, scope_point point) const
        -> std::string;
    // Likewise, finding only namespaces, types and template parameters in the
    // last part, as for the qualifier `N` of `N::x`.
    [[nodiscard]] auto lookup_qualifier(std::string_view name, scope_point point) const
        -> const entry*;
    // The namespace-scope declarations of Cpp1 lines that `name` names at
    // `point`, those of the innermost enclosing namespace that has one, or
    // with a leading `::` of the file scope, wherever they appear in the
    // file. A Cpp1 namespace of the name of a Cpp2 one is the same namespace.
    // `lookup` does not find them.
    [[nodiscard]] auto lookup_cpp1(std::string_view name, scope_point point) const
        -> std::vector<const entry*>;
    // What an alias's target names, where the alias is declared but past
    // the alias itself, as the outer `N` in `N: namespace == N;` inside `N`;
    // the alias when nothing else is found.
    [[nodiscard]] auto alias_target(const entry& alias) const -> const entry*;
    // The functions `name` of the traits in scope at `point`, those that lookup
    // finds and those that constrain a template parameter there, each in the
    // namespace `Trait_functions` of the trait that declares it: those that
    // `selects`.
    [[nodiscard]] auto trait_functions(std::string_view name, scope_point point,
                                       const std::function<bool(const trait_function&)>& selects) const
        -> std::vector<const entry*>;
    // The function of a trait that `name`, `T::make`, names at `point`,
    // `::Default_functions::make` with the type `T` and the trait's arguments:
    // one without `this` of the trait that bounds the template parameter or
    // associated type `T`, or of a trait in scope where `T` is another type
    // that visibly has no member of that name.
    [[nodiscard]] auto static_trait_function(const type_id& name, scope_point point) const
        -> std::optional<trait_instance>;
    // Whether a trait is declared.
    [[nodiscard]] auto has_traits() const noexcept -> bool { return !traits_.empty(); }
    // The associated types that the components of `name` after its first name
    // at `point`: `Item` for `I::Item` where a trait constrains the template
    // parameter `I`, then one of the trait that bounds `Item`, and so on.
    [[nodiscard]] auto associated_types(const type_id& name, scope_point point) const
        -> std::vector<associated_type>;
    // The template arguments, `int`, of the generic trait declaring `function`
    // where `Into<int>` or a trait requiring it bounds the type `type`, a
    // template parameter, an associated type, or `_ is Into<int>`; else empty.
    [[nodiscard]] auto trait_arguments(const type_id& type, std::string_view function,
                                       scope_point point) const -> std::string;
    // The entries of the overload set that `lookup` finds `name` in: those
    // declared with its name in its scope and, for an unqualified name found
    // at namespace scope, the members of the namespaces nominated there.
    [[nodiscard]] auto lookup_overloads(std::string_view name, scope_point point) const
        -> std::vector<const entry*>;
    // A member of the namespace or type `owner` names, or of the type an alias
    // `owner` names, as for a base.
    [[nodiscard]] auto member(const entry& owner, std::string_view name) const -> const entry*;
    // The data member or function `name` of the base `base`, which the type
    // at `point` declares, or of its bases: a base declared here, its template
    // arguments ignored, since a member of a template base is named through
    // `this` in Cpp1.
    [[nodiscard]] auto base_member(const type_id& base, std::string_view name,
                                   scope_point point) const -> const entry*;
    // The type declared here that the base `base` of the type `owner` names,
    // or null, also when it depends on a template parameter.
    [[nodiscard]] auto base_of(const entry& owner, const type_id& base) const -> const entry*;
    // The nested type or type alias `name` of the base `base`, as for `base_member`.
    [[nodiscard]] auto base_nested_type(const type_id& base, std::string_view name,
                                        scope_point point) const -> const entry*;
    // The declaration a using-declaration or namespace alias names, else `value`.
    [[nodiscard]] auto resolve(const entry& value) const -> const entry*;
    // The type declared here that the type alias `value` names, through
    // aliases, else null; `value` when it is not an alias.
    [[nodiscard]] auto aliased(const entry& value) const -> const entry*;
    // Whether `written`, which names the type `found`, is a specialization of
    // a template whose name a Cpp1 line of `cpp1` holds, which may
    // specialize it with other members.
    [[nodiscard]] auto cpp1_specialized(const entry& found, const type_id& written,
                                        const cpp1_model& cpp1) const -> bool;
    // The type whose members are visible at `point` through `this`.
    [[nodiscard]] auto enclosing_type(scope_point point) const -> const entry*;
    // The innermost namespace scope that holds `scope`, or `scope` itself.
    [[nodiscard]] auto enclosing_namespace(std::size_t scope) const -> std::size_t;
    // Whether `point` is in an anonymous namespace, directly or not.
    [[nodiscard]] auto in_anonymous_namespace(scope_point point) const -> bool;
    // Whether `point` is in a function expression outside any function, as
    // in a data member's or a namespace object's initializer or a default
    // argument.
    [[nodiscard]] auto in_function_expression_outside_function(scope_point point) const -> bool;
    // The object member of the type nearest `position` whose declaration
    // holds it, as a data member whose initializer does, or null.
    [[nodiscard]] auto member_declaring(source_position position) const -> const entry*;
    // Whether `point` is in a template: in the scope of a template parameter
    // or of a function's parameter other than `this` and `that` whose type is
    // deduced (not a range `for` or `catch` parameter).
    [[nodiscard]] auto in_template(scope_point point) const -> bool;
    // Whether `value` is a template parameter of a function or function expression.
    [[nodiscard]] auto is_function_template_parameter(const entry& value) const -> bool;
    // Whether `value` is a template parameter of a function that a `forward`
    // parameter of type `value` may deduce as a reference.
    [[nodiscard]] auto forward_deduces(const entry& value) const -> bool;
    // Whether the type `value` declares an `operator=` with a
    // `std::initializer_list<T>` parameter, as an initializer_list constructor.
    [[nodiscard]] auto declares_list_constructor(const entry& value) const -> bool;
    // Whether the object or parameter `value` has an `operator()` template,
    // which `value<T>(args)` calls: it holds a generic function expression,
    // or its declared type, or `const` of it, is a type declared here that
    // declares one, a type not declared here or a type parameter.
    [[nodiscard]] auto has_operator_call_template(const entry& value) const -> bool;
    // The position of an entry among all, which orders entries as pointers do.
    [[nodiscard]] auto index_of(const entry& value) const -> std::size_t {
        return static_cast<std::size_t>(&value - entries_.data());
    }
    // Whether `point` is in the initializer of the object `value` declares.
    [[nodiscard]] auto under_initialization(const entry& value, scope_point point) const -> bool;
    // Whether `value` is an automatic local of a function that a function
    // expression enclosing `point` is nested in, which it cannot name.
    [[nodiscard]] auto outside_function_expression(const entry& value, scope_point point) const
        -> bool;
    // The entries declared with `value`'s name in its scope, `value` included.
    [[nodiscard]] auto overloads(const entry& value) const -> std::vector<const entry*>;
    // Whether the declarations of `name` directly in `scope` in different
    // branches of an `#if` group differ in kind, so that its kind is unknown
    // and lookup does not find it.
    [[nodiscard]] auto kind_unknown(std::size_t scope, std::string_view name) const -> bool {
        return scope < scopes_.size() && scopes_[scope].unknown_kinds.contains(name);
    }
    // The entries declared as `name` directly in `scope`, using-declarations
    // included.
    [[nodiscard]] auto declared(std::size_t scope, std::string_view name) const
        -> std::vector<const entry*>;
    // Whether `this` may name an object at `point`: outside every function,
    // as in a type or in a declaration a metafunction replaced, or in a
    // generated member, as the constructor a member's initializer is part
    // of, or a function with a `this` parameter, and the function
    // expressions in it.
    [[nodiscard]] auto has_this(scope_point point) const -> bool;
    // The qualified name, as `::N::f`, of `value` declared in a namespace, or
    // empty for one declared elsewhere.
    [[nodiscard]] auto qualified_name(const entry& value) const -> std::string;
    // The functions named `name` declared directly in a named namespace,
    // one entry per namespace.
    [[nodiscard]] auto namespace_functions(std::string_view name) const
        -> std::vector<const entry*>;
    // Whether the type template `value` has a value template parameter.
    [[nodiscard]] auto has_value_template_parameter(const entry& value) const -> bool;
    // Whether template argument `index` of the Cpp2 template `value` is a
    // value: each overload of it declares a value parameter there.
    [[nodiscard]] auto takes_value_argument(const entry& value, std::size_t index) const -> bool;
    // Whether `value` is declared directly in the scope `owner` opens.
    [[nodiscard]] auto declared_in(const entry& value, const entry& owner) const -> bool;
    // Whether the function `value` or an overload of it in its scope has `this`.
    [[nodiscard]] auto overload_has_this(const entry& value) const -> bool;
    // Whether unqualified `name` at `point` is found in a dependent base, which
    // Cpp1 lookup skips.
    [[nodiscard]] auto in_dependent_base(std::string_view name, scope_point point) const -> bool;
    // The member `name` of a base, declared here and not dependent, of the
    // type whose scope `inside` is in, or null. In Cpp1 it hides a template
    // parameter `name` of that type.
    [[nodiscard]] auto nondependent_base_member(scope_point inside, std::string_view name) const
        -> const entry*;
    // Whether unqualified `name` at `point` may name a member of a base not
    // declared here: lookup reaches a type, before it finds `name`, with such a
    // base that is not dependent, which Cpp1 lookup searches.
    [[nodiscard]] auto in_unseen_base(std::string_view name, scope_point point) const -> bool;
    // Whether unqualified lookup of `name` at `point` passes a using-directive
    // of a namespace not declared here, whose functions of Cpp1 code may
    // join the overload set, before it finds `name` outside a namespace.
    [[nodiscard]] auto nominates_unseen(std::string_view name, scope_point point) const -> bool;
    // Whether `value` is a member function of a type whose overloads all have
    // `this` and none takes `count` arguments after it, of which `expansions`
    // are pack expansions, each of any number of arguments.
    [[nodiscard]] auto no_member_takes(const entry& value, std::size_t count,
                                       std::size_t expansions = 0) const -> bool;
    // The local a declaration statement declares.
    [[nodiscard]] auto declared_by(const statement& value) const -> const entry*;
    // The local a binding declares; none for `_`.
    [[nodiscard]] auto declared_by(const statement::binding& value) const
        -> const entry*;
    // The entry of a function, statement, range or catch parameter.
    [[nodiscard]] auto declared_as(const parameter& value) const -> const entry*;
    // The range `for` loop whose parameter is `value`, if one is.
    [[nodiscard]] auto loop_of(const parameter& value) const -> const statement*;
    // The entry `_N` of a capture in its function expression's scope, which
    // lookup does not find.
    [[nodiscard]] auto declared_as(const function_expression::capture& value) const
        -> const entry*;
    // The parameter `name` of the function `function`.
    [[nodiscard]] auto parameter_of(symbol_id function, std::string_view name) const
        -> const entry*;
    // Every entry of the program's scopes.
    [[nodiscard]] auto entries() const noexcept -> const std::vector<entry>& { return entries_; }
    // The entries unqualified lookup at `point` may find, innermost scope
    // first: of each enclosing scope (of an ordered one, those declared at or
    // before the point), of the bases declared here of an enclosing type, and
    // of the namespaces that using-directives nominate. A name may repeat,
    // where an inner one hides an outer.
    [[nodiscard]] auto visible(scope_point point) const -> std::vector<const entry*>;
    // The members of the namespace or type `owner` names, and those of its
    // bases declared here.
    [[nodiscard]] auto members_of(const entry& owner) const -> std::vector<const entry*>;
    // The kind of `scope`, the scope that encloses it, and the source it spans.
    [[nodiscard]] auto kind_of(std::size_t scope) const -> scope_kind { return scopes_[scope].kind; }
    [[nodiscard]] auto spans_of(std::size_t scope) const -> const std::vector<source_span>& {
        return scopes_[scope].spans;
    }

private:
    // What a lookup finds: any entry; before `::`, only a namespace or a
    // type; or, as the name of a using-directive or a namespace alias's
    // target, only a namespace.
    enum class finds { any, qualifier, name_space };
    struct item final {
        source_span span;
        // The block and statement-parameter scopes anchored at this item.
        std::vector<std::size_t> blocks;
    };

    struct name_hash final {
        using is_transparent = void;
        auto operator()(std::string_view value) const noexcept -> std::size_t {
            return std::hash<std::string_view>{}(value);
        }
    };

    struct scope final {
        scope_kind kind = scope_kind::namespace_scope;
        std::size_t parent = scope_point::none;
        std::size_t anchor = scope_point::none;
        std::vector<source_span> spans;
        std::vector<item> items;
        std::vector<std::size_t> children;
        // `using N::_;` directives, with the ordinal where each appears and the
        // scope of the namespace it names, once resolved.
        struct using_directive final {
            std::size_t ordinal = scope_point::none;
            std::string target;
            std::size_t named = scope_point::none;
        };
        std::vector<using_directive> using_namespaces;
        // Whether a namespace is declared in this scope or one nested in it.
        bool nests_namespace = false;
        bool generated = false;
        // The entry of the namespace or type that opens this scope.
        std::size_t owner = scope_point::none;
        // The spans of the other non-generated child scopes: disjoint ones
        // ordered by begin, which allow a binary search in `at`, and those
        // that overlap one of them, as an implicit member's spans its type.
        std::vector<std::pair<source_span, std::size_t>> regions;
        std::vector<std::pair<source_span, std::size_t>> overlapping_regions;
        // The items whose begins, and in a scope without order also ends,
        // are not before the previous such item's, which allow a binary
        // search in `at`, and the others, as an implicit member's spans its type.
        std::vector<std::size_t> sorted_items;
        std::vector<std::size_t> unsorted_items;
        // The entries declared in this scope by name.
        std::unordered_map<std::string, std::vector<std::size_t>, name_hash, std::equal_to<>>
            names;
        // A function with a `this` parameter, or a generated or special
        // member, which may name `this`.
        bool has_this = false;
        // Whether this scope declares a template parameter, or a parameter
        // of deduced type outside a block, which makes it a template.
        bool declares_template = false;
        // A function expression in a default argument, which is evaluated
        // where the function is called, outside it.
        bool in_default_argument = false;
        // The names whose declarations here in different branches of one
        // `#if` group are of different kinds, which lookup stops at and does
        // not find, as for a name of Cpp1 lines.
        std::unordered_set<std::string, name_hash, std::equal_to<>> unknown_kinds;
    };

    std::vector<scope> scopes_;
    std::vector<entry> entries_;
    // Each trait's entry and declaration.
    std::vector<std::pair<std::size_t, const ir_declaration*>> traits_;
    // The entries of the Cpp1 declarations, and their indexes by qualified
    // name without a leading `::`.
    std::vector<entry> cpp1_entries_;
    std::unordered_map<std::string, std::vector<std::size_t>, name_hash, std::equal_to<>>
        cpp1_names_;
    // For each name, the namespace scopes in which a Cpp1 line declares it,
    // with what it declares.
    std::unordered_map<std::string, std::vector<std::pair<std::size_t, entry_kind>>, name_hash,
                       std::equal_to<>>
        cpp1_declared_;
    // The names of the function expressions that have template parameters.
    std::unordered_set<std::string, name_hash, std::equal_to<>> generic_function_expressions_;
    // Whether each type scope has a base of Cpp1 code; see `has_unseen_base`.
    std::vector<bool> unseen_bases_;
    // The names declared in any type scope, which a search of bases can find.
    std::unordered_set<std::string, name_hash, std::equal_to<>> member_names_;
    std::unordered_map<const void*, scope_point> statement_points_;
    std::unordered_map<const statement*, std::size_t> statement_entries_;
    std::unordered_map<const statement::binding*, std::size_t> binding_entries_;
    std::unordered_map<const parameter*, std::size_t> parameter_entries_;
    std::unordered_map<const parameter*, const statement*> range_loops_;
    std::unordered_map<const function_expression::capture*, std::size_t> capture_entries_;
    std::unordered_map<symbol_id, std::size_t> declaration_entries_;
    std::unordered_map<symbol_id, std::size_t> declaration_scopes_;
    // Symbols declared inside others by name and position, used while
    // building to find the symbols of parameters.
    std::map<std::tuple<std::string, std::uint32_t, std::uint32_t>, std::vector<const symbol*>>
        parameter_symbols_;
    // While building, the function expressions that default arguments hold.
    std::unordered_set<std::string> default_argument_expressions_;
    // While adding the declarations of included headers.
    bool including_ = false;
    // The Cpp1 declarations of the entries of included headers.
    std::deque<cpp1_model::declaration> included_cpp1_;
    // The lookups in progress, which `qualified`, `resolve` and
    // `find_in_bases` follow until one repeats.
    using qualified_lookup = std::tuple<std::string_view, std::size_t, std::size_t, finds>;
    using base_search = std::tuple<std::size_t, std::string_view, finds>;
    mutable chain<qualified_lookup> lookups_;
    mutable chain<const entry*> resolving_;
    mutable chain<base_search> base_searches_;
    // The type each alias names (`aliased`), found for every alias of the
    // chains followed, so that each is followed once.
    mutable std::unordered_map<const entry*, const entry*> aliased_;
    // Whether each alias decided is dependent (`is_dependent_entry`).
    mutable std::unordered_map<const entry*, bool> dependent_aliases_;
    // Whether the model is built, when the lookups above are kept: only an
    // outermost lookup of a built model, which no lookup in progress cuts short.
    [[nodiscard]] auto memoizes() const -> bool;
    bool built_ = false;
    friend auto is_dependent_entry(const entry* entry, const scope_model& scopes) -> bool;

    // Whether a declaration of `kind`, `type` and `initializer` is an object
    // that holds a generic function expression, see `entry::holds_generic_function`.
    [[nodiscard]] auto holds_generic_function(declaration_kind kind, const type_id& type,
                                              std::string_view initializer) const -> bool;
    auto add_scope(scope_kind kind, std::size_t parent, std::size_t anchor,
                   std::vector<source_span> spans, bool generated) -> std::size_t;
    auto add_item(std::size_t scope, source_span span) -> std::size_t;
    auto add_region(std::size_t scope, source_span span, std::size_t child) -> void;
    auto add_entry(entry value) -> std::size_t;
    // The symbol of `value`, declared in `parent` when one is given.
    [[nodiscard]] auto parameter_symbol(const parameter& value,
                                        std::optional<symbol_id> parent) const -> symbol_id;
    [[nodiscard]] auto template_parameter_symbol(const template_parameter& value,
                                                 symbol_id parent) const -> symbol_id;
    auto add_declaration(const ir_declaration& declaration, std::size_t scope, bool generated)
        -> void;
    // The declaration of the trait `trait`; null for another entry.
    [[nodiscard]] auto trait_declaration(const entry& trait) const -> const ir_declaration*;
    // The declaration of the trait that `bound` names at `point`, and what
    // replaces the names of its parameters, by the arguments of `bound`, and
    // of its associated types, by those of `type`.
    [[nodiscard]] auto applied_trait(const trait_instance& bound, const std::string& type,
                                     scope_point point) const
        -> std::optional<std::pair<const ir_declaration*, std::function<void(std::string&)>>>;
    // The traits and concepts that bound the type `type`, the template parameter
    // `parameter` or an associated type of it, in its declaration's requires
    // clause, after `bound`.
    [[nodiscard]] static auto bounds_of(const entry& parameter, std::string_view type,
                                        const trait_instance& bound) -> std::vector<trait_instance>;
    // The function `function` of the trait that bounds the type `type`, with
    // the arguments of its trait there; the first of several, without arguments
    // for instances of a generic trait that the arguments of a call tell apart.
    [[nodiscard]] auto bounding_trait(const type_id& type, std::string_view function,
                                      scope_point point) const -> std::optional<trait_function>;
    // The Cpp1 declaration of `declaration` of an included header in `scope`.
    auto included_cpp1(const ir_declaration& declaration, std::size_t scope)
        -> const cpp1_model::declaration&;
    auto add_function_scope(const ir_declaration& declaration, scope_kind kind,
                            std::size_t parent, std::size_t anchor, bool generated)
        -> std::size_t;
    auto add_statements(const statement_list& statements, std::size_t scope, bool generated)
        -> void;
    auto add_statement(const statement& value, std::size_t scope, bool generated) -> void;
    // Adds a scope for the names a condition of `value` binds, in which `body`
    // is nested, and returns the body's block scope; just the block without them.
    auto add_bound(const statement& value, const std::vector<statement::binding>& bindings,
                   const statement_list& body, std::size_t parent, std::size_t anchor,
                   bool generated) -> std::size_t;
    // Adds a block scope for `statements` and `leading`, unless both are empty, and returns it.
    auto add_nested(const statement_list& statements, std::size_t parent, std::size_t anchor,
                    const parameter* leading, bool generated) -> std::size_t;

    [[nodiscard]] auto ordered(std::size_t scope) const -> bool;
    [[nodiscard]] auto find_in(std::size_t scope, std::size_t ordinal, std::string_view name,
                               finds kind = finds::any) const -> const entry*;
    // Whether the scope `scope` is in a type template, its own or an enclosing type's.
    [[nodiscard]] auto in_type_template(std::size_t scope) const -> bool;
    // The type declared here that the base `base` names at `point`, through
    // aliases declared here, its template arguments ignored. `dependent` is
    // set when the base, or an alias in a type template, is written with a
    // template argument that depends on a template parameter, looked up at
    // `arguments_at` for the base; none outside a template.
    // The first member `name` of `base` or of its bases, of any kind.
    [[nodiscard]] auto base_declaration(const type_id& base, std::string_view name,
                                        scope_point point) const -> const entry*;
    // With `memoized`, the aliases followed take the type found in `aliased_`.
    [[nodiscard]] auto base_type(const type_id& base, scope_point point, scope_point arguments_at,
                                 bool& dependent, bool memoized = false) const -> const entry*;
    // A member of a base of the type whose scope is `scope`; `dependent`, if
    // given, is set when that base is dependent.
    [[nodiscard]] auto find_in_bases(std::size_t scope, std::string_view name, finds kind,
                                     bool* dependent = nullptr) const -> const entry*;
    // Whether the type whose scope is `scope`, or a base of it declared here,
    // has a base that is neither declared here nor dependent. `known` holds
    // the answers of the scopes decided, each decided once, and marks those
    // being decided; `cut` is set when the answer rests on one of those.
    [[nodiscard]] auto has_unseen_base(std::size_t scope, std::vector<std::uint8_t>& known, bool& cut) const
        -> bool;
    // A member of `scope`, or of a namespace a using-directive in it names.
    [[nodiscard]] auto find_member(std::size_t scope, std::string_view name,
                                   finds kind = finds::any) const -> const entry*;
    // `kind` is what the last part finds; each part before `::` finds a
    // namespace or a type.
    [[nodiscard]] auto qualified(std::string_view name, scope_point point,
                                 finds kind = finds::any) const -> const entry*;
    // With `set`, also adds the entries of the overload set the name is found in.
    [[nodiscard]] auto unqualified(std::string_view name, scope_point point,
                                   finds kind = finds::any,
                                   std::vector<const entry*>* set = nullptr) const
        -> const entry*;
    // Whether the kind of `name` in the namespace `scope` is unknown: a Cpp1
    // line there declares it as what `kind` finds, or its declarations there
    // disagree in kind across `#if` branches.
    [[nodiscard]] auto unknown_kind(std::size_t scope, std::string_view name, finds kind) const
        -> bool;
    // Whether a Cpp1 line declares `name` in the namespace `scope`, as what `kind` finds.
    [[nodiscard]] auto cpp1_declares(std::size_t scope, std::string_view name, finds kind) const
        -> bool;
};

// `type` with the type alias of this translation unit that names its core,
// under any `const` and pointers, replaced by the type it names, through
// aliases: `const *int` for `const P` and `P: type == *int`; a standard name
// is spelled in `std` (`in_std`).
[[nodiscard]] auto unaliased(type_id type, const scope_model& scopes, scope_point point)
    -> type_id;

// `type` with each namespace alias of this translation unit that leads a
// name in its core, also in a template argument or a function type, and
// names `std` or a namespace in it replaced by that namespace, through
// aliases: `std::optional<std::string>` for `n::optional<n::string>` and
// `n: namespace == std`, as the checks of standard types read names.
[[nodiscard]] auto in_std(type_id type, const scope_model& scopes, scope_point point) -> type_id;

// Whether a declared type is visibly a Cpp1 reference: `cpp1_ref<T>`,
// `cpp1_rvalue_ref<T>`, `const` of one, or an alias of this translation unit
// for one.
[[nodiscard]] auto is_reference_type(const type_id& type, const scope_model& scopes,
                                     scope_point point) -> bool;

// Whether `entry` is a type nested in a template, as for a data member's type.
[[nodiscard]] auto is_nested_in_template(const scope_model::entry* entry,
                                         const scope_model& scopes) -> bool;

// Whether `entry` is a dependent scope in a qualified name: a template
// parameter, an alias of a type that names one or a `decltype`, or a type
// nested in a template.
[[nodiscard]] auto is_dependent_entry(const scope_model::entry* entry, const scope_model& scopes)
    -> bool;

}
