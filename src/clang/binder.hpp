#pragma once

#include "../facts.hpp"
#include "session.hpp"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// `facts` from Clang's AST of a translation's lowered text: the binder reads
// each node of the AST in the main file and the lowered `.h2` headers, finds
// the Cpp2 node that the text at its location was made for in its file's
// lowered map, and records what Clang knows of it in the context it was
// found in. This header does not include Clang's headers.

namespace clang {
class ASTContext;
class FunctionDecl;
class Sema;
}

namespace cppfrontier {

// Where a binding came from, the kind of Clang node.
enum class binding_source : std::uint8_t {
    name,         // a reference to a declaration: DeclRefExpr, MemberExpr, a constructor's member initializer
    declaration,  // a declared variable, parameter or binding
    type,         // a written type
    call,         // a call whose callee is named in Cpp2
    operator_call,  // an overloaded operator other than `()`, or a checked subscript
    dereference,  // a built-in `*`
    ufcs,         // a CPP2_UFCS call, decoded to the function it calls
    construct,    // a type's construction, `T(args)`
    is_as,        // a call of cpp2::impl::is, as_, is_value or type_is
    inspect,      // an inspect's immediately called lambda
    closure,      // a function expression's lambda
    expression,   // any other expression whose text is exactly a Cpp2 expression's or call's
    conversion    // an implicit arithmetic conversion of such an expression's value that can lose it
};

// What one Clang node says about a Cpp2 node in one context.
struct binding final {
    context_id context = pattern_context;
    binding_source source = binding_source::name;
    // Found in a template's pattern, where most answers are dependent.
    bool dependent = false;
    // One of several nodes a pack expansion makes for one Cpp2 node.
    bool in_pack = false;
    // Whether the node names its entity, which a dependent name or call does not.
    bool resolved = true;
    std::optional<type_ref> type;
    // A conversion's type before it.
    std::optional<type_ref> from;
    std::optional<value_category> category;
    unmoved_argument unmoved = unmoved_argument::none;
    std::optional<decl_ref> declaration;
    // An index into the callees.
    std::optional<std::uint32_t> callee;
    // What two bindings in one context must agree on to be one answer.
    std::string signature;
    // The bound entity's own name, such as the callee's, or `_N` for a capture.
    std::string entity;
    // A description, for reports.
    std::string text;
};

// How a Cpp2 node is bound, over all contexts.
enum class binding_state : std::uint8_t {
    bound,              // in at least one context that is not a pattern, one answer per context
    dependent_only,     // only in a template's pattern
    callee_unresolved,  // a call whose callee is not resolved in any context
    ambiguous,          // different answers in one context, not from a pack
    unbound             // no Clang node
};

struct binding_report final {
    binding_state state = binding_state::unbound;
    // Several answers in a context that a pack expansion made.
    bool pack = false;
    // The bound entities' names.
    std::vector<std::string> names;
    // One line per binding: "[context] text".
    std::vector<std::string> detail;
};

class body_summaries;

// A member of a class, as code completion and signature help list it.
struct class_member final {
    enum class kind : std::uint8_t { object, function, type, constructor };
    // A constructor's is its class's.
    std::string name;
    kind of = kind::object;
    // A data member's type, or a function's `(passing type, ...) -> result`, in Cpp2.
    std::string detail;
    // A function's parameters, `in x: int`, and result type.
    std::vector<std::string> parameters;
    std::string result;
    bool is_public = true;
    bool is_static = false;
};

class clang_facts final : public facts {
public:
    [[nodiscard]] auto contexts(const cpp2_ref& entity) const -> std::vector<context_id> override;
    [[nodiscard]] auto context_name(context_id context) const -> std::string override;
    [[nodiscard]] auto type_of(const cpp2_ref& node, context_id context) const
        -> std::optional<type_ref> override;
    [[nodiscard]] auto category(const cpp2_ref& node, context_id context) const
        -> std::optional<value_category> override;
    [[nodiscard]] auto callee(const cpp2_ref& call, context_id context) const
        -> std::optional<callee_info> override;
    [[nodiscard]] auto declaration(const cpp2_ref& name, context_id context) const
        -> std::optional<decl_ref> override;
    [[nodiscard]] auto pack(const cpp2_ref& node, context_id context) const -> std::vector<type_ref> override;
    [[nodiscard]] auto narrowing(const cpp2_ref& node, context_id context) const
        -> std::optional<narrowing_conversion> override;
    [[nodiscard]] auto unmoved(const cpp2_ref& name, context_id context) const -> unmoved_argument override;
    [[nodiscard]] auto type(type_ref value) const -> const type_info& override;
    [[nodiscard]] auto decl(decl_ref value) const -> const decl_info& override;
    [[nodiscard]] auto owns(type_ref value) const -> ownership override;
    [[nodiscard]] auto same(type_ref left, type_ref right) const -> bool override;
    // Known for the concepts the program itself checks a type against.
    [[nodiscard]] auto satisfies(type_ref value, std::string_view concept_name) const
        -> std::optional<bool> override;
    // Read from the body while Clang's AST lives, once per function.
    [[nodiscard]] auto effect(decl_ref function, bool dispatched) const -> body_effect override;
    [[nodiscard]] auto cleared_by_end(type_ref value) const -> std::vector<std::string> override;
    // The class whose objects values of `value` are, through references and
    // cv-qualifiers, by its canonical Cpp1 spelling; empty for another type.
    [[nodiscard]] auto class_key(type_ref value) const -> const std::string&;
    // The named members of that class and of its bases, but a hidden base
    // member, constructors, destructors and operators; read while Clang's
    // AST lives.
    [[nodiscard]] auto members(type_ref value) const -> std::vector<class_member>;

    // Every binding of `node`, in all contexts.
    [[nodiscard]] auto bindings(const cpp2_ref& node) const -> const std::vector<binding>&;
    [[nodiscard]] auto report(const cpp2_ref& node) const -> binding_report;
    // The nodes with bindings.
    [[nodiscard]] auto nodes() const -> std::vector<cpp2_ref>;

private:
    friend class binder;
    friend class fact_interner;

    struct type_entry final {
        type_info info;
        ownership owns = ownership::unknown;
        // The canonical type's spelling, and without top-level cv-qualifiers,
        // which `same` compares.
        std::string canonical;
        std::string unqualified;
        // `class_key`, and the Clang type, an opaque `QualType`.
        std::string class_key;
        const void* clang_type = nullptr;
    };
    struct context_entry final {
        std::string name;
        // The declaration the context instantiates, and its output offset.
        std::optional<cpp2_ref> entity;
        std::uint32_t offset = 0;
        // One of the functions one Cpp2 `operator=` lowers to, outside a template.
        bool variant = false;
    };

    // The bindings of `node` in `context`, or else in the pattern, or else in
    // the functions of an `operator=` outside a template, of the first source
    // the node's kind prefers that has any.
    [[nodiscard]] auto chosen(const cpp2_ref& node, context_id context) const -> std::vector<const binding*>;
    // The one binding `chosen` agrees on, or null.
    [[nodiscard]] auto single(const cpp2_ref& node, context_id context) const -> const binding*;

    std::map<cpp2_ref, std::vector<binding>> bindings_;
    std::vector<type_entry> types_;
    std::vector<decl_info> decls_;
    std::vector<callee_info> callees_;
    // Index 0 is the pattern.
    std::vector<context_entry> contexts_{1};
    // The output ranges of each declaration.
    std::map<cpp2_ref, std::vector<std::pair<std::uint32_t, std::uint32_t>>> entity_ranges_;
    std::map<std::pair<std::string, std::string>, bool> satisfied_;
    // The Clang declaration of each function a call resolves to.
    std::map<decl_ref, const clang::FunctionDecl*> functions_;
    // Made by the binder, read lazily.
    std::shared_ptr<body_summaries> effects_;
    const clang::ASTContext* context_ = nullptr;
};

// The facts of `lowered`, whose main file `context` parsed as its main
// file and whose headers it read; a header's nodes are in its file.
[[nodiscard]] auto bind_facts(const lowered_unit& lowered, clang::ASTContext& context)
    -> std::unique_ptr<clang_facts>;

// One parse of a translation and its facts.
struct bound_translation final {
    clang_unit unit;
    // Null when Clang could not parse.
    std::unique_ptr<clang_facts> facts;
    double parse_seconds = 0;
    double bind_seconds = 0;
};

// Parses `lowered.main` as the file `path` and binds it.
[[nodiscard]] auto bind_translation(const clang_session& session, const lowered_unit& lowered,
                                    const std::string& path, const std::vector<clang_file>& files = {})
    -> bound_translation;

}
