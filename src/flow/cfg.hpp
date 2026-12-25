#pragma once

// The control flow of Cpp2 code that the flow analyses follow: the order in
// which an expression evaluates its operands (C++17 sequencing, `&&`, `||`
// and inspect alternatives evaluated on some paths only, the early exits of
// `?`), and the uses of locals in a text placed in that order. The control
// flow between statements is structured, and `dataflow.hpp` walks it.

#include <cppfrontier/expression.hpp>
#include <cppfrontier/ir.hpp>

#include <cstddef>
#include <map>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "../mentions.hpp"
#include "../scope_model.hpp"

namespace cppfrontier::flow {

using scope_entry = scope_model::entry;

// How a text uses one local.
struct local_use final {
    mention_role role = mention_role::read;
    // The token of the mention in the text, or of the string or function
    // expression holding it.
    std::size_t token = 0;
    // For a linear local, a whole name that passes the value on: a whole
    // initializer, or a whole argument for a `copy`, `move` or `forward`
    // parameter.
    bool passes = false;
    // It passes the value on without moving it, in a defer body or a loop
    // that does not declare it.
    bool unmoved = false;
    // The operands holding the mention that are evaluated on some paths only,
    // outermost first, as the node and the index of the operand among its
    // children: an inspect alternative, and an operand after the first of
    // `&&` or `||`; and whether the mention is in each alternative's value. A
    // mention in an alternative's pattern or guard is evaluated also when a
    // later alternative is chosen.
    std::vector<std::pair<const expression*, std::size_t>> choices;
    std::vector<bool> in_values;
    // It is in the guard or value of a for-comprehension, which is evaluated
    // once per element.
    bool repeated = false;
    // Where a mention in a capture `x$` is, which `token` does not say.
    std::optional<source_span> span;
    // The token indices from the outermost text, as `mention::path`.
    std::vector<std::size_t> path;
    // The text whose interpolation holds the mention, which `where` locates
    // in it only when it is reported.
    const parsed_expression* interpolated = nullptr;

    [[nodiscard]] auto where() const -> std::optional<source_span>;
};

// The uses of locals in a text, by local.
using local_uses = std::map<const scope_entry*, std::vector<local_use>>;

// Whether `node` is a chain of `&&` or of `||`, whose later operands are
// evaluated on some paths only.
[[nodiscard]] auto is_short_circuit(const expression_text& text, const expression& node) -> bool;

// The index of the child of `node` that holds token `token`, if any.
[[nodiscard]] auto child_holding(const expression& node, std::size_t token)
    -> std::optional<std::size_t>;

// Sets `use.choices`, `use.in_values` and `use.repeated` for the mention at
// token `token` of `text`.
auto locate_use(const expression_text& text, std::size_t token, local_use& use) -> void;

// Whether C++17 sequences the evaluation of child `first` of `node` before its
// child `second`: the operands of `<<`, `>>`, `&&` and `||` and the elements of
// a list `(a, b)`, a braced list in Cpp1, left to right, an assignment's
// right operand before its left, an `inspect` subject and alternatives in
// order, and the pattern, guard and value of an alternative in order.
// Other operands, such as those of `+` and the arguments of a call, are
// unsequenced.
[[nodiscard]] auto sequenced(const expression_text& text, const expression& node,
                             std::size_t first, std::size_t second) -> bool;

// Whether the mention at token `first` of `text` is evaluated before the one at
// `second`, by the `sequenced` order of the operands where they part.
[[nodiscard]] auto evaluated_before(const expression_text& text, std::size_t first,
                                    std::size_t second) -> bool;

// Whether the mention at token `first` of `text` has been read by the time the
// one at `second` is evaluated: they part at operands that C++17 sequences
// (`sequenced`) whose earlier one yields a value, those of `&&` and `||`, an
// `inspect` subject before the value of an alternative (a name bound to it is
// a use of its own), and the alternatives and their parts in order. An operand of other
// operators, such as the left operand of `<<` or an element of a list, may be
// bound to a reference that is read after the later operands; the subject is
// such a reference, read again by a pattern and by the later alternatives.
[[nodiscard]] auto read_before(const expression_text& text, std::size_t first,
                               std::size_t second) -> bool;

// Whether evaluating `node` of `text` evaluates one of `outs`, `out`
// arguments in it, whenever it yields `outcome` (whatever it yields when
// empty). Every operand of a chain of `&&` is evaluated when it is true, and
// of `||` when it is false, only its first otherwise, through `!` and
// parentheses; an inspect evaluates one of its alternatives, and an
// alternative its pattern, its guard, which is true, and its value, which
// yields the outcome; the patterns after `|` are tested when the first
// fails. The operands of other expressions are evaluated.
[[nodiscard]] auto evaluates_out(const expression_text& text, const expression& node,
                                 const std::vector<const local_use*>& outs,
                                 std::optional<bool> outcome) -> bool;

// Whether one of `outs`, `out` arguments, initializes its object before the
// mention at token `token` of `text` whenever that is evaluated: where the
// path to the mention passes an operand, another operand that C++17 sequences
// before it (`sequenced`) and evaluates whenever it is evaluates one of
// `outs` (`evaluates_out`) whenever it yields what lets the path go on: true
// for an earlier operand of `&&` and an alternative's guard, false for one of
// `||`. An alternative is tried when the ones before it fail, and the patterns
// after `|` are tested when the first fails.
[[nodiscard]] auto outs_initialize_before(const expression_text& text,
                                          const std::vector<const local_use*>& outs,
                                          std::size_t token) -> bool;

// Whether at most one of two uses is evaluated: they are in different
// alternatives of one inspect expression, the earlier in its value.
[[nodiscard]] auto exclusive(const local_use& a, const local_use& b) -> bool;

// The second of two `out` arguments in `uses` that can both be evaluated.
[[nodiscard]] auto repeated_out(const std::vector<local_use>& uses) -> const local_use*;

// The later of two uses in `uses`, one the operand of `++` or `--`, that can
// both be evaluated and that C++17 does not sequence (`sequenced`), as in
// `i++ + i`, which is undefined behavior; with that operator.
[[nodiscard]] auto unsequenced_increment(const expression_text& text,
                                         const std::vector<local_use>& uses)
    -> std::pair<const local_use*, std::string_view>;

// `uses`, the uses of `text`, in the order they are evaluated. Under
// `try-operator`, each operand of a `?` is evaluated before the rest of its
// statement, in the order the operands are hoisted, and the function may
// return after each one: the uses in each operand, outside the operands
// within it, and then the uses outside every operand.
[[nodiscard]] auto evaluation_groups(const parsed_expression& text, local_uses uses,
                                     bool try_operator) -> std::vector<local_uses>;

// Whether `loop`, the form of `statement`, ends only by a `break`: a while
// or do loop whose condition is `true` or `(true)`.
[[nodiscard]] auto is_endless(const statement& statement, const statement::loop_form& loop)
    -> bool;

// The span of token `token` of `text`, or `fallback` when the text does not
// know where it begins.
[[nodiscard]] auto token_span(const parsed_expression& text, std::size_t token,
                              source_span fallback) -> source_span;

// The span of the name that the mention `path` of `text` names in an
// interpolation of a string literal, or nullopt for one outside a literal.
[[nodiscard]] auto interpolated_span(const parsed_expression& text,
                                     const std::vector<std::size_t>& path)
    -> std::optional<source_span>;

}
