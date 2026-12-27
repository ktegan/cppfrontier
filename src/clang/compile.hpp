#pragma once

#include "../facts.hpp"
#include "session.hpp"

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

    [[nodiscard]] auto has_errors() const -> bool;
};

// Compiles `lowered.main`, read as the file `path`, with each of `files` in
// place of the file at its path. A file of `lowered.headers`, which `files`
// must give at its path too, has its diagnostics translated as the main file's.
[[nodiscard]] auto compile_lowered(const clang_session& session, const lowered_unit& lowered,
                                   const std::string& path, const std::vector<clang_file>& files = {},
                                   const compile_options& options = {}) -> compiled_translation;

}
