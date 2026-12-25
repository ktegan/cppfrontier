#pragma once

// Definite last uses, a client of the backward analysis: a mention of a local
// or parameter where no later mention may follow on any path is moved, or
// forwarded, unless it is not safe to. See docs/LANGUAGE.md, "Moves and last
// use". What the callees and the holders of a name make of each mention comes
// from `last_use_sources`.

#include <cppfrontier/diagnostic.hpp>
#include <cppfrontier/expression.hpp>
#include <cppfrontier/ir.hpp>
#include <cppfrontier/pipeline.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../scope_model.hpp"

namespace cppfrontier::flow {

using scope_entry = scope_model::entry;

// A mention of a declaration in a text, or a use of one through a holder.
struct use_site final {
    // The text holding the mention: a capture has its own text.
    text_key text;
    std::vector<std::size_t> path;
    std::string name;
    // The declaration the mention names.
    const scope_entry* target = nullptr;
    // Inside a fold, the operand of a pack expansion `x...`, the guard or
    // value of a for-comprehension or a call of a macro of the file, also as a
    // capture of a function expression there, where the mention may be
    // evaluated more than once, so it is never moved from unless it names the
    // pack expanded.
    bool expanded = false;
    // The function name of a UFCS call `x.f()`, which names no member of `this`.
    bool function_name = false;
    // In a compile-time context, where a mention is not a use.
    bool compile_time = false;
    // A use that is not moved: a pattern test's subject, or a mention of a
    // name its bindings refer to; a pack indexed, `xs...[i]`, whose other
    // elements remain; a mention in the operand of a postfix `&`, `++` or `--`.
    bool unmoved_argument = false;
    // The inspect alternatives whose value holds the mention; see `mention`.
    std::vector<std::pair<const expression*, const expression*>> alternatives;
    // A whole argument every candidate callee takes `inout`: where.
    std::optional<source_span> inout_argument;
    // The call that holds that argument, when its result may refer to it: the
    // mention is a last use only where the result is discarded.
    const expression* referring_call = nullptr;
    // A whole argument, or a member path from the name passed as one, that
    // every candidate callee takes `move`: where.
    std::optional<source_span> move_argument;
    // A whole argument of a type known to be move-only that a callee may
    // copy: where.
    std::optional<source_span> move_only_argument;
    // For a use of a name that a holder refers to (`held_uses`), at a
    // mention of the holder: its name and, in text from the source, where.
    std::string holder;
    source_position holder_at;
    // The innermost inspect expression whose subject holds the mention.
    const expression* subject_of = nullptr;
    // The inspects of `alternatives` whose alternative holding the mention
    // binds no names, so that their subject is evaluated before the mention
    // and not read after it.
    std::vector<const expression*> after_subject;
    // The inspect expressions whose alternative's pattern or guard holds the mention.
    std::vector<const expression*> tests;
    // For a use of a name a range `for` loop's parameter refers to, at a
    // mention of the parameter, that loop.
    const statement* via_loop = nullptr;
};

// A mention of a name that a binding refers to: whether it is a use of the
// name and, for a range `for` loop's parameter, the loop.
struct referent final {
    std::vector<std::size_t> path;
    std::string name;
    const scope_entry* target;
    bool used;
    const statement* via_loop = nullptr;
    // The binding made from the name, when whether it refers to the name is
    // for its type to decide (`cpp2::owns_data`).
    const scope_entry* decider = nullptr;
    // For a name of unknown type put whole into a part, which takes it over
    // when it is a smart pointer, the stand-in (`last_use_sources::taker`)
    // that decides so.
    const scope_entry* taker = nullptr;
};

// The used referents reachable from a binding, also by target (indices of
// `items`). For each, the bindings whose types decide whether the binding
// holds it, through them: it does unless one of them owns its data; none
// when it does.
struct reachable_list final {
    std::vector<const referent*> items;
    std::vector<std::vector<const scope_entry*>> deciders;
    std::unordered_map<const scope_entry*, std::vector<std::size_t>> by_target;
};

// The uses at a mention of a holder of what it refers to, between the sites
// `at - 1` and `at` of its text: each is `use` with an item's path, name,
// target and loop.
struct held_uses final {
    std::size_t at;
    const reachable_list* reached;
    use_site use;
};

// The mentions in a text, and the indices of those of each declaration.
struct site_list final {
    std::vector<use_site> sites;
    std::vector<held_uses> held;
    std::unordered_map<const scope_entry*, std::vector<std::size_t>> by_target;
};

// A local whose destructor uses a declaration it refers to at the end of its
// scope: its index in its statement list, and that use.
struct joined_local final {
    std::size_t index = 0;
    use_site site;
};

// What the last uses depend on besides the control flow and the syntax: what
// the callees and holders make of each mention, and the types of names.
class last_use_sources {
public:
    virtual ~last_use_sources() = default;

    // The mentions in `text`, at `point`, each with the declaration it names,
    // and the uses through the holders it mentions. The initializer of a
    // declaration of type `constructed` passes its values to a constructor of
    // that type.
    virtual auto sites(const text_key& key, const parsed_expression& text, scope_point point,
                       const type_id* constructed) -> const site_list& = 0;
    // For each declaration that a local declared in `statements` refers to,
    // the last such local whose destructor joins a thread or waits for a
    // task, which uses the declaration until the end of its scope.
    virtual auto joined_in(const statement_list& statements)
        -> const std::unordered_map<const scope_entry*, joined_local>& = 0;
    // Whether the expression statement `text` at `point` calls a function
    // that does not return.
    [[nodiscard]] virtual auto stops(const parsed_expression& text, scope_point point) const
        -> bool = 0;
    // Whether the local or statement parameter `entry` is of a standard lock
    // type, as `std::lock_guard`, or of another standard type that cannot be
    // moved, as `std::mutex`, also through a type alias.
    [[nodiscard]] virtual auto standard_lock(const scope_entry& entry) const -> bool = 0;
    [[nodiscard]] virtual auto immovable_standard(const scope_entry& entry) const -> bool = 0;
    // Whether a declared type is or may be a Cpp1 reference.
    [[nodiscard]] virtual auto may_be_reference(const type_id& type, scope_point point) const
        -> bool = 0;
    // Whether forwarding a name of `type` moves an object.
    [[nodiscard]] virtual auto forwards_object(const type_id& type, scope_point point) const
        -> bool = 0;
    // Whether forwarding the destructured name `entry`, of its element's
    // type, which may be a reference, moves an object; nullopt when the
    // type is not known.
    [[nodiscard]] virtual auto forwards_element(const scope_entry& entry) const -> std::optional<bool> = 0;
    // The name that `decider` stands in for as a `referent::taker`, or null.
    [[nodiscard]] virtual auto taken_over(const scope_entry& decider) const
        -> const scope_entry* = 0;
};

// Records the definite last uses of the locals and parameters of `program` in
// `plan`, and reports where one is not safe to move.
auto find_last_uses(const ir_program& program, const scope_model& scopes,
                    last_use_sources& sources, initialization_plan& plan,
                    std::vector<diagnostic>& diagnostics) -> void;

}
