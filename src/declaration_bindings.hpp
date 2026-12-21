#pragma once

#include <cppfrontier/experiments.hpp>
#include <cppfrontier/ir.hpp>
#include <cppfrontier/source.hpp>
#include <cppfrontier/token.hpp>

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "member_calls.hpp"
#include "scope_model.hpp"

namespace cppfrontier {

// How an identifier token names what lookup finds.
enum class name_use : std::uint8_t {
    name,       // a name, possibly qualified
    qualifier,  // a qualifier `a` or `a::b` of `a::b::c`, at its last component, or
                // the template `u` of `u<int>::f`
    member,     // a member after `.` or `..`
    ufcs,       // the function `f` of `x.f()` on an object that visibly has no member `f`
    maybe_ufcs, // the function `f` of `x.f()` on an object whose members are not all known
    capture,    // a capture `x$`: what `x` names where its function expression appears
};

// Where an identifier token is.
enum class name_origin : std::uint8_t {
    token,          // a token of the source
    interpolation,  // in an interpolation `(x)$` of a string literal
    capture,        // in a capture's expression, `x` of `x$`, read where its function expression is
    macro,          // a word of the definition of the macro named at its span, or of a
                    // macro that definition names, read where that macro is named
};

// What an identifier token of the source names, by scope lookup at its position.
struct name_resolution final {
    source_span span;
    // The name looked up: as written, or a qualifier's leading parts.
    std::string name;
    // What lookup finds, and what that names through a using-declaration or
    // namespace alias; null when lookup finds nothing.
    const scope_model::entry* found = nullptr;
    const scope_model::entry* target = nullptr;
    name_use use = name_use::name;
    name_origin origin = name_origin::token;
    // For the name `f` of a call `x.f(args)` or `x.f<T>(args)`, what it calls.
    member_call call;
    // For a capture `x$`, the capture, whose expression is evaluated at
    // `outside`, where its function expression appears; `found` is what a
    // capture of a name `x` or `(x)` names there. For a name of a text
    // without a source position (`resolve_names_at`), `outside` is where it
    // is looked up.
    const function_expression::capture* capture = nullptr;
    scope_point outside;
    // For the name `f` of a call `x.f(args)` without template arguments that
    // is no member call and needs no hidden-function wrapper: whether `f` is
    // one identifier, not a fundamental type's, that names nothing but
    // namespace members, as a namespace-scope function object's would. Where
    // it is written decides whether the call calls one
    // (`declaration_binding::function_object`).
    bool function_object = false;
};

// The tokens of a text that has no position in the source, as one a
// metafunction generated, and where its names are looked up.
struct located_text final {
    token_list tokens;
    scope_point point;
};

// Each identifier token of `tokens`, and of the captures of the program's
// function expressions, with what it names; `source` locates the qualifiers
// of a qualified name. The program's `references` are those that name a symbol.
[[nodiscard]] auto resolve_names(const ir_program& program, const scope_model& scopes,
                                 const token_list& tokens, const source_text* source)
    -> std::vector<name_resolution>;

// Each identifier token of `texts` with what it names, looked up at its
// text's point; the names of each text end at its entry of `ends`.
[[nodiscard]] auto resolve_names_at(const ir_program& program, const scope_model& scopes,
                                    std::span<const located_text> texts,
                                    std::vector<std::size_t>& ends)
    -> std::vector<name_resolution>;

// The names of a program's source, resolved once (`resolve_names`), which
// every pass reads by position.
class name_table final {
public:
    name_table(const ir_program& program, const scope_model& scopes, const token_list& tokens,
               const source_text* source);

    [[nodiscard]] auto all() const -> const std::vector<name_resolution>& { return names_; }
    // The name of the source token that begins at `position`, or with
    // `qualifier`, the qualifier there, as `a` of `a::b`; null if none.
    [[nodiscard]] auto at(source_position position, bool qualifier = false) const
        -> const name_resolution*;
    // The name, or with `qualifier` the qualifier, that token `index` of
    // `text` begins, when the text knows where it is written and the name
    // there is the token's: its own, or a qualified name `a::b` for its
    // first token `a`, or a qualifier `a::b` for its last token `b`.
    [[nodiscard]] auto at(const expression_text& text, std::size_t index,
                          bool qualifier = false) const -> const name_resolution*;
    // The program's references: the names that name a symbol.
    [[nodiscard]] auto references() const -> std::vector<symbol_reference>;
    // The scopes the names are looked up in.
    [[nodiscard]] auto scopes() const -> const scope_model& { return *scopes_; }

private:
    const scope_model* scopes_;
    std::vector<name_resolution> names_;
    // The names of tokens of the source, by position.
    std::vector<const name_resolution*> by_position_;
};

// What a use needs of the declaration it binds to before it in Cpp1.
enum class binding_need : std::uint8_t {
    declared,
    complete,  // a type held whole, constructed, or qualifying a name
    defined,   // a function or object evaluated in a constant expression, a
               // function whose result type is deduced, or an object read
               // in a namespace object's initializer
};

// The part of a declaration that uses a name.
enum class binding_piece : std::uint8_t {
    template_head,  // template parameters and a `requires` clause
    signature,      // parameter and result types and default arguments
    type,           // an object's declared type
    value,          // an object's initializer; an alias's, concept's or using-declaration's value
    body,           // a function's body, contracts and named returns' initializers,
                    // and a type's own text
};

enum class binding_kind : std::uint8_t {
    declaration,  // a Cpp2 declaration of a namespace or type, `target`
    local,        // a parameter, template parameter or local, `target`
    dependent,    // a name qualified by a template parameter, as `T::x`
    cpp1,         // a namespace-scope declaration of a Cpp1 line, `target`
                  // (`scope_model::lookup_cpp1`), or a declaration of an
                  // included header, which is one of its `#include` line
    maybe_cpp1,   // a name a Cpp1 line holds or an `#include` may declare
    unresolved,   // anything else, such as a member of a type not declared here
};

struct declaration_binding final {
    const name_resolution* name = nullptr;
    const scope_model::entry* target = nullptr;
    binding_piece piece = binding_piece::body;
    binding_need need = binding_need::declared;
    binding_kind kind = binding_kind::unresolved;
    // For `cpp1`, the first line that declares it; for `maybe_cpp1`, the
    // first Cpp1 line that holds the name or may declare any name; for a
    // `declaration` of a type, the first Cpp1 line that declares its name
    // too, as `template<> class B<int>` specializes a template `B`.
    std::uint32_t cpp1_line = 0;
    // Whether the name is in a type at a place an object of that type holds
    // whole: not behind a pointer or reference, nor in a template argument
    // that the template does not hold (one of the program as its own
    // members hold their parameters), as an object's type, a value
    // parameter's or a result type, or the operand of `sizeof`.
    bool held = false;
    // Whether it is held only through a template of Cpp1 code, which may hold
    // it through a pointer: what holds it follows it where an order can, as a
    // need a cycle loses first.
    bool held_softly = false;
    // For the name `f` of a call that `name_resolution::function_object`
    // describes, `f` not a support name: whether the call calls its
    // namespace's function object for `f`, as it does where it is written
    // outside function bodies (in a template head, a signature, an object's
    // declared type, a namespace object's, constant's, concept's or alias's
    // value, or a lazy member's) or in the body of a function expression
    // there, though not in a type's data member's initializer, which its
    // constructors evaluate. The renderer marks such a call
    // `CPP2_UFCS_OBJECT(f)`, and the layout and the dependency graph order
    // the object.
    bool function_object = false;
};

// Each declaration's range of a list of bindings grouped by declaration.
using binding_ranges = std::unordered_map<symbol_id, std::pair<std::size_t, std::size_t>>;

// The bindings of the names each declaration of a namespace or type uses,
// computed once from the scope model's lookup of each source token. A
// declaration's uses of itself are not among them.
// A declaration that a metafunction generated is bound by lookup inside it
// (`resolve_names_at`). Function expressions have none of their own: a
// function expression's names are its enclosing declaration's.
class declaration_bindings final {
public:
    // With `checked_arithmetic`, the `wrapping_*` helpers are support names.
    declaration_bindings(const name_table& names, const ir_program& program,
                         const scope_model& scopes, bool checked_arithmetic = false);
    // With the names resolved here.
    declaration_bindings(const ir_program& program, const scope_model& scopes,
                         const token_list& tokens, const source_text& source);

    // The bindings in the text of `declaration` outside the declarations
    // nested in it, in source order.
    [[nodiscard]] auto of(symbol_id declaration) const -> std::span<const declaration_binding>;
    [[nodiscard]] auto all() const -> const std::vector<declaration_binding>& { return bindings_; }
    // The uses of `declaration`'s own name in its text that find it, as a
    // function's recursive calls, which `of` leaves out, bound so too.
    [[nodiscard]] auto uses_of_itself(symbol_id declaration) const
        -> std::span<const declaration_binding>;
    // Whether the call whose name is `name`, of the name table, calls a
    // function object (`declaration_binding::function_object`).
    [[nodiscard]] auto calls_function_object(const name_resolution& name) const -> bool {
        return object_calls_.contains(&name);
    }

private:
    auto index_object_calls() -> void;

    std::shared_ptr<const name_table> own_names_;
    // The names of the declarations whose text has no source position.
    std::vector<name_resolution> located_;
    // The words of the macros the declarations name.
    std::deque<name_resolution> macro_words_;
    std::vector<declaration_binding> bindings_;
    binding_ranges ranges_;
    std::vector<declaration_binding> self_uses_;
    binding_ranges self_ranges_;
    std::unordered_set<const name_resolution*> object_calls_;
};

// The names one of lowering's text scans finds in the text of a declaration
// of a namespace, which `compare_bindings` checks against the bindings.
struct scanned_names final {
    std::string scan;
    const ir_declaration* declaration = nullptr;
    std::set<std::string> names;
};

// Whether `type` holds an operand of `decltype`, `sizeof` or `alignof`, or a
// requires-expression, whose names it does not evaluate.
[[nodiscard]] auto has_unevaluated_operand(const type_id& type) -> bool;

// Where the bindings and the text scans disagree about the namespace-scope
// declarations and types a declaration names, one line each:
// `line: scan: declaration: text-only|binding-only|same-named 'name': class`.
[[nodiscard]] auto compare_bindings(const declaration_bindings& bindings,
                                    const ir_program& program, const scope_model& scopes,
                                    const std::vector<scanned_names>& scans)
    -> std::vector<std::string>;

}
