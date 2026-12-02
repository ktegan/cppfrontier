#pragma once

#include <cppfrontier/ir.hpp>

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <set>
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
// initializer. A function expression's scope is nested where it appears.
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
        // parameter; empty for a type template parameter.
        type_id type;
        // The qualified name a using-declaration or namespace alias names.
        std::string target;
        // The type a type alias names.
        std::string alias;
        // The bases of a type, its `this: Base` members.
        std::vector<type_id> bases;
        bool is_template = false;
        // A function whose first parameter is `this`.
        bool has_this = false;
        // A `static` local or an alias, which is not an ordinary local object.
        bool is_static_or_alias = false;
        // An object declared with `==`, or a value template parameter: a
        // constant expression.
        bool is_constant = false;
        // A function declared with `==`.
        bool is_constexpr_function = false;
        // An object of deduced type initialized by a function expression with
        // template parameters, whose `operator()` is a template.
        bool holds_generic_function = false;
        const statement* declaring_statement = nullptr;
        const parameter* declared_parameter = nullptr;
    };

    explicit scope_model(const ir_program& program);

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
    // The nested type or type alias `name` of the base `base`, as for `base_member`.
    [[nodiscard]] auto base_nested_type(const type_id& base, std::string_view name,
                                        scope_point point) const -> const entry*;
    // The declaration a using-declaration or namespace alias names, else `value`.
    [[nodiscard]] auto resolve(const entry& value) const -> const entry*;
    // The type declared here that the type alias `value` names, through
    // aliases, else null; `value` when it is not an alias.
    [[nodiscard]] auto aliased(const entry& value) const -> const entry*;
    // Whether `written`, which names the type `found`, is a specialization of
    // a template whose name a Cpp1 line holds, `cpp1_words`, which may
    // specialize it with other members.
    [[nodiscard]] auto cpp1_specialized(const entry& found, const type_id& written,
                                        const std::set<std::string, std::less<>>& cpp1_words) const
        -> bool;
    // The type whose members are visible at `point` through `this`.
    [[nodiscard]] auto enclosing_type(scope_point point) const -> const entry*;
    // The innermost namespace scope that holds `scope`, or `scope` itself.
    [[nodiscard]] auto enclosing_namespace(std::size_t scope) const -> std::size_t;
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
    // The entries declared as `name` directly in `scope`, using-declarations
    // included.
    [[nodiscard]] auto declared(std::size_t scope, std::string_view name) const
        -> std::vector<const entry*>;
    // The qualified name, as `::N::f`, of `value` declared in a namespace, or
    // empty for one declared elsewhere.
    [[nodiscard]] auto qualified_name(const entry& value) const -> std::string;
    // Whether the type template `value` has a value template parameter.
    [[nodiscard]] auto has_value_template_parameter(const entry& value) const -> bool;
    // Whether `value` is declared directly in the scope `owner` opens.
    [[nodiscard]] auto declared_in(const entry& value, const entry& owner) const -> bool;
    // Whether the function `value` or an overload of it in its scope has `this`.
    [[nodiscard]] auto overload_has_this(const entry& value) const -> bool;
    // Whether unqualified `name` at `point` is found in a dependent base, which
    // Cpp1 lookup skips.
    [[nodiscard]] auto in_dependent_base(std::string_view name, scope_point point) const -> bool;
    // Whether unqualified `name` at `point` may name a member of a base not
    // declared here: lookup reaches a type, before it finds `name`, with such a
    // base that is not dependent, which Cpp1 lookup searches.
    [[nodiscard]] auto in_unseen_base(std::string_view name, scope_point point) const -> bool;
    // Whether unqualified lookup of `name` at `point` passes a using-directive
    // of a namespace not declared here, whose functions of Cpp1 code may
    // join the overload set, before it finds `name` outside a namespace.
    [[nodiscard]] auto nominates_unseen(std::string_view name, scope_point point) const -> bool;
    // Whether `value` is a member function of a type whose overloads all have
    // `this` and none takes `count` arguments after it.
    [[nodiscard]] auto no_member_takes(const entry& value, std::size_t count) const -> bool;
    // The local a declaration statement declares.
    [[nodiscard]] auto declared_by(const statement& value) const -> const entry*;
    // The local a binding declares; none for `_`.
    [[nodiscard]] auto declared_by(const statement::binding& value) const
        -> const entry*;
    // The entry of a function, statement, range or catch parameter.
    [[nodiscard]] auto declared_as(const parameter& value) const -> const entry*;
    // The parameter `name` of the function `function`.
    [[nodiscard]] auto parameter_of(symbol_id function, std::string_view name) const
        -> const entry*;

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
    };

    std::vector<scope> scopes_;
    std::vector<entry> entries_;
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
    std::unordered_map<symbol_id, std::size_t> declaration_entries_;
    std::unordered_map<symbol_id, std::size_t> declaration_scopes_;
    // Symbols declared inside others by name and position, used while
    // building to find the symbols of parameters.
    std::map<std::tuple<std::string, std::uint32_t, std::uint32_t>, std::vector<const symbol*>>
        parameter_symbols_;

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
                               finds kind = finds::any, int depth = 0) const -> const entry*;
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
    [[nodiscard]] auto base_type(const type_id& base, scope_point point, scope_point arguments_at,
                                 bool& dependent, int depth) const -> const entry*;
    // A member of a base of the type whose scope is `scope`; `dependent`, if
    // given, is set when that base is dependent.
    [[nodiscard]] auto find_in_bases(std::size_t scope, std::string_view name, finds kind,
                                     int depth, bool* dependent = nullptr) const -> const entry*;
    // Whether the type whose scope is `scope`, or a base of it declared here,
    // has a base that is neither declared here nor dependent.
    [[nodiscard]] auto has_unseen_base(std::size_t scope) const -> bool;
    // A member of `scope`, or of a namespace a using-directive in it names.
    [[nodiscard]] auto find_member(std::size_t scope, std::string_view name,
                                   finds kind = finds::any, int depth = 0) const -> const entry*;
    // `kind` is what the last part finds; each part before `::` finds a
    // namespace or a type.
    [[nodiscard]] auto qualified(std::string_view name, scope_point point, int depth,
                                 finds kind = finds::any) const -> const entry*;
    // With `set`, also adds the entries of the overload set the name is found in.
    [[nodiscard]] auto unqualified(std::string_view name, scope_point point,
                                   finds kind = finds::any, int depth = 0,
                                   std::vector<const entry*>* set = nullptr) const
        -> const entry*;
    [[nodiscard]] auto resolve(const entry& value, int depth) const -> const entry*;
};

// `type` with the type alias of this translation unit that names its core,
// under any `const` and pointers, replaced by the type it names, through
// aliases: `const *int` for `const P` and `P: type == *int`.
[[nodiscard]] auto unaliased(type_id type, const scope_model& scopes, scope_point point)
    -> type_id;

// Whether a declared type is visibly a Cpp1 reference: `cpp1_ref<T>`,
// `cpp1_rvalue_ref<T>`, `const` of one, or an alias of this translation unit
// for one.
[[nodiscard]] auto is_reference_type(const type_id& type, const scope_model& scopes,
                                     scope_point point, int depth = 0) -> bool;

}
