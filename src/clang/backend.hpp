#pragma once

#include "session.hpp"

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

// Object files and executables from translated Cpp1: one in-process parse,
// whose AST an analysis may read before Clang's code generation, then a link
// by the clang++ driver. This header does not include Clang's headers.

namespace clang {
class ASTContext;
class DiagnosticConsumer;
class Sema;
}

namespace cppfrontier {

struct clang_object_options final {
    // -g: debug information, whose line table names the Cpp2 files of `#line` directives.
    bool debug_info = false;
    // Clang's optimization flag, such as `-O2`; empty for -O0.
    std::string optimization;
    // Runs on the parsed translation unit before code generation, with Sema
    // still usable; code generation follows only when no error was reported.
    std::function<void(clang::ASTContext&, clang::Sema&)> analyze;
};

struct clang_object final {
    std::vector<clang_diagnostic> diagnostics;
    // Whether the object file was written, which it is only without errors.
    bool written = false;
};

struct clang_run_options final {
    // The object file to write; empty for -fsyntax-only.
    std::filesystem::path object;
    bool debug_info = false;
    std::string optimization;
    // Runs when the AST context exists, before parsing.
    std::function<void(clang::ASTContext&)> begin;
    // As `clang_object_options::analyze`.
    std::function<void(clang::ASTContext&, clang::Sema&)> analyze;
};

// Parses `code`, read as the file `path`, with each of `files` in place of the
// file at its path, and writes the object file if asked, reporting diagnostics
// to `consumer`. Returns whether it wrote the object file, or, without one,
// whether the parse had no errors.
[[nodiscard]] auto run_clang(const clang_session& session, std::string_view code, const std::string& path,
                             const std::vector<clang_file>& files, const clang_run_options& options,
                             clang::DiagnosticConsumer& consumer) -> bool;

// Compiles `code`, read as the file `path`, with each of `files` in place of
// the file at its path, to the object file `object`.
[[nodiscard]] auto compile_object(const clang_session& session, std::string_view code,
                                  const std::string& path, const std::vector<clang_file>& files,
                                  const std::filesystem::path& object,
                                  const clang_object_options& options = {}) -> clang_object;

// Links `objects` into the executable `executable` with the clang++ driver,
// whose diagnostics go to standard error. Returns an empty string, or why the
// link failed.
[[nodiscard]] auto link_executable(const std::vector<std::filesystem::path>& objects,
                                   const std::filesystem::path& executable) -> std::string;

}
