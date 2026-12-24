#pragma once

#include "../facts.hpp"
#include "session.hpp"

#include <cppfrontier/decisions.hpp>
#include <cppfrontier/diagnostic.hpp>
#include <cppfrontier/lowered.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

// A translation compiled in process: one parse of its lowered text, which
// Clang checks, the binder binds, and code generation emits as an object file
// when asked. Clang's diagnostics come back as Cpp2 diagnostics on the
// translated file. This header does not include Clang's headers.

namespace cppfrontier {

struct compile_options final {
    // The object file to write; empty to only check the translation.
    std::filesystem::path object;
    // -g: debug information, whose line table names the Cpp2 files of `#line` directives.
    bool debug_info = false;
    // Clang's optimization flag for the object file, such as `-O2`; empty for -O0.
    std::string optimization;
    // Runs on the facts of the parse, before code generation.
    std::function<void(const facts&)> analyze;
    // The decisions the translation was lowered with. When given, a parse
    // with errors also finds the decisions of another round
    // (`compiled_translation::next`).
    const decisions* decided = nullptr;
};

// A definite last use that the decision round keeps unmoved, and why: the
// call it is an argument of is ill-formed with it moved, and binds it to an
// lvalue reference without the move; or, speculatively, the call
// is ill-formed and what it binds is not known, or the last use has no
// resolved call and is on a line with an error, as in an instantiation
// that failed.
struct decided_site final {
    cpp2_ref last_use;
    bool speculative = false;
    std::string reason;
};

// What the translation of Clang's diagnostics kept and dropped, for reports.
struct diagnostic_counts final {
    // Clang's warnings and errors, and its notes.
    std::size_t clang_reports = 0;
    std::size_t clang_notes = 0;
    // Errors after the first of a Cpp2 statement.
    std::size_t cascades = 0;
    // Notes outside the translated file, or on where an instantiation or
    // macro expansion came from.
    std::size_t context_notes = 0;
    // Diagnostics with Clang's own message.
    std::size_t clang_text = 0;
};

// The rules of Clang's that a typed check reports too, at the same place.
enum class clang_rule : std::uint8_t {
    other,
    // An error or warning on a value that a conversion does not keep.
    narrowing,
    // A return of `std::nullopt` or a `std::unexpected` that does not convert.
    empty_return,
    // A comparison with a string literal, or of two arrays.
    address_comparison,
    ignored_result,
    shift_count,
    division_by_zero,
    pure_virtual_call,
    returned_address,
    dangling
};

// A Cpp2 diagnostic made of one of Clang's, and the rule it is of.
struct compiled_diagnostic final : diagnostic {
    clang_rule rule = clang_rule::other;
};

struct compiled_translation final {
    // Cpp2 diagnostics on the translated file, in source order.
    std::vector<compiled_diagnostic> diagnostics;
    // Cpp2 diagnostics on each lowered header, by its index in
    // `lowered_unit::headers`, in source order: those that no location in the
    // translated file, such as where an instantiation was requested, places.
    std::vector<std::vector<compiled_diagnostic>> headers;
    // Diagnostics with no place in the translated file, such as an error in a
    // header that the translated file does not instantiate, as Clang reported them.
    std::vector<clang_diagnostic> elsewhere;
    // Whether the object file was written, or, with none, whether the
    // translation compiles without errors.
    bool compiled = false;
    diagnostic_counts counts;
    // With `compile_options::decided`: the decisions for another round, when
    // this parse finds last uses to keep unmoved besides those. The parse
    // is then not final: it was not analyzed, and its diagnostics are those
    // of a lowering that the next round replaces.
    std::optional<decisions> next;
    // The last uses this parse decided to keep unmoved.
    std::vector<decided_site> sites;

    [[nodiscard]] auto has_errors() const -> bool;
};

// Compiles `lowered.main`, read as the file `path`, with each of `files` in
// place of the file at its path. A file of `lowered.headers`, which `files`
// must give at its path too, has its diagnostics translated as the main file's.
[[nodiscard]] auto compile_lowered(const clang_session& session, const lowered_unit& lowered,
                                   const std::string& path, const std::vector<clang_file>& files = {},
                                   const compile_options& options = {}) -> compiled_translation;

// A lowering for `compile_lowered`: the unit and the lowered headers' text at their paths.
struct lowered_input final {
    lowered_unit lowered;
    std::vector<clang_file> files;
};

struct decided_translation final {
    // The final round's compile.
    compiled_translation compiled;
    // The decisions the final round was lowered with, and the parses made.
    decisions decided;
    std::size_t rounds = 0;
    // The sites each round decided, in order.
    std::vector<decided_site> sites;
};

// The decision round (decisions 43, 46 and 48): compiles `lower({})`, in which
// every definite last use is moved and every function expression whose body
// only may change a capture is const, and, while a parse with errors finds
// last uses to keep unmoved or function expressions to make `mutable`,
// compiles `lower` of all those found so far, to a fixed point, for at most
// `max_rounds` parses. The last parse the bound allows is lowered
// `at_bound`, with every definite last use unmoved and every such function
// expression `mutable`, and gets a
// `decision-round-bound` warning; its errors are the program's.
// `options.decided` is ignored.
inline constexpr std::size_t max_rounds = 5;
// The rounds from the decisions `first`, each `compile` of the decisions so
// far, which gives those of another round in `compiled_translation::next`;
// nothing once it gives nothing.
[[nodiscard]] auto decision_rounds(
    decisions first, const std::function<std::optional<compiled_translation>(const decisions&)>& compile)
    -> std::optional<decided_translation>;
[[nodiscard]] auto compile_decided(const clang_session& session, const std::string& path,
                                   const std::function<lowered_input(const decisions&)>& lower,
                                   const compile_options& options = {}) -> decided_translation;

}
