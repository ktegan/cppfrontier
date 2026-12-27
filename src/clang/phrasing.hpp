#pragma once

#include "compile.hpp"

#include <cppfrontier/lowered.hpp>

#include <clang/Basic/Diagnostic.h>

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace clang {
class FunctionDecl;
}

// The Cpp2 wording of Clang's diagnostics on a translation, keyed by Clang's
// diagnostic ID and the kind of Cpp2 node the diagnostic is on.

namespace cppfrontier {

// A diagnostic as Clang reported it, with its types spelled in Cpp2.
struct clang_report final {
    clang::DiagnosticsEngine::Level level{};
    unsigned id = 0;
    // Clang's text, with Cpp2 types.
    std::string message;
    // Each argument's text, with Cpp2 types and without quotes.
    std::vector<std::string> arguments;
    // Each argument as Clang's message shows it, with Cpp2 types: a name or
    // type in quotes, a declaration context as `namespace 'N'` or `the
    // global namespace`, a text as given.
    std::vector<std::string> spelled;
    // The arguments that are the type of an `out` parameter, by index.
    std::vector<std::size_t> out_types;
    // The offsets in the translated file of the location and of the first
    // range's beginning; a macro argument's is where it is spelled.
    std::optional<std::uint32_t> offset;
    std::optional<std::uint32_t> range;
    // Without `offset`, the index in `lowered_unit::headers` of the lowered
    // header the location is in, and its offset there.
    std::optional<std::pair<std::size_t, std::uint32_t>> header;
    // The presumed location, which `#line` directives give.
    std::string file;
    std::uint32_t line = 0;
    std::uint32_t column = 0;
    // For a note that a function template specialization was instantiated,
    // or a call of an object of a class template specialization that failed:
    // the function as Cpp2 spells it ("show<int>"), its qualified name,
    // whether the translated file declares it, the template arguments of its
    // class, if a class template specialization, and its own.
    std::string instantiated;
    std::string function;
    bool user = false;
    std::vector<std::string> class_types;
    std::vector<std::string> types;
    // The function template specialization of such a note, while the parse's AST lives.
    const clang::FunctionDecl* specialization = nullptr;
};

// A warning or error and the notes Clang attached to it.
struct clang_report_group final {
    clang_report primary;
    std::vector<clang_report> notes;
};

// Stands in a message for the text of the Cpp2 token the diagnostic is placed on.
inline constexpr auto name_placeholder = std::string_view{"$NAME"};
// The runtime's class that a UFCS call calls, and its call operator.
inline constexpr auto ufcs_receiver_class = "cpp2::ufcs_receiver";
inline constexpr auto ufcs_receiver_call = "cpp2::ufcs_receiver::operator()";

// The Cpp2 diagnostic for a group.
struct phrased final {
    std::string code;
    std::string message;
    // Where the diagnostic belongs, when not at the primary location: at the
    // primary's first range, or at argument `argument` of the call there.
    enum class place : std::uint8_t { primary, range, argument };
    place at = place::primary;
    unsigned argument = 0;
    // Whether the message is Clang's own.
    bool clang_text = false;
    // Whether the notes say why, as Clang words them; otherwise only notes on
    // candidates and declarations are kept, as pointers to them.
    bool notes_explain = false;
    // An error, though Clang warns.
    bool error = false;
};

// The Cpp2 phrasing of `group`, whose location is on a Cpp2 node of kind `kind`.
[[nodiscard]] auto phrase(const clang_report_group& group, node_kind kind) -> phrased;

// Why no candidate of the failed call `group` takes its arguments, where one
// reason holds for all of them, or empty: `'f' takes 2 arguments, but this call
// passes 3`.
[[nodiscard]] auto call_failure(const clang_report_group& group) -> std::string;

// Whether `report` is one of Clang's warnings of undefined behavior that
// happens whenever the code it is on runs, which is an error on a Cpp2 line.
[[nodiscard]] auto undefined_behavior(const clang_report& report) -> bool;

// Whether a note says only where an instantiation, a macro expansion or a
// default argument came from, or gives Cpp1 advice.
[[nodiscard]] auto context_note(unsigned id) -> bool;

// Whether `id` is a note on an overload candidate.
[[nodiscard]] auto candidate_note(unsigned id) -> bool;

// Whether a call fails since each member function it could call changes its
// object, which is const.
[[nodiscard]] auto changes_const_object(const clang_report_group& group) -> bool;

// Whether `id` is a note that says where something is declared.
[[nodiscard]] auto declaration_note(unsigned id) -> bool;

// The first note of `group` with one of `ids`, or null.
[[nodiscard]] auto note_with(const clang_report_group& group, std::initializer_list<unsigned> ids) -> const clang_report*;

// The rule that `report` is of, if a typed check reports the same.
[[nodiscard]] auto rule_of(const clang_report& report) -> clang_rule;

// The `n`th quoted text of `message`.
[[nodiscard]] auto quoted(const std::string& message, std::size_t n = 0) -> std::string;

// `'a'`, `'a' or 'b'`.
[[nodiscard]] auto quoted_names(const std::vector<std::string>& names) -> std::string;

}
