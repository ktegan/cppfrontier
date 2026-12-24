#pragma once

#include <cppfrontier/diagnostic.hpp>
#include <cppfrontier/lowered.hpp>
#include <cppfrontier/options.hpp>
#include <cppfrontier/pipeline.hpp>
#include <cppfrontier/translator.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "clang/session.hpp"

// The check of a translation unit, a main file and the `.h2` headers it
// reads, which the command line and the language server make alike.

namespace cppfrontier {

class facts;

// Clang's settings for the translations made with `options`: the standard, the
// standard library mode, -fno-exceptions, -fno-rtti and the include directories.
[[nodiscard]] auto session_options_of(const translation_options& options) -> clang_session_options;

// `lowered` as file `file` of a unit, header `file - 1`, at `path`.
[[nodiscard]] auto as_unit_file(lowered_file lowered, std::string path, std::uint32_t file) -> lowered_file;

// The typed checks' diagnostics of each of `files`, the translations of a unit's
// main file and headers that `types` was bound from, of which the first `count`
// are checked.
[[nodiscard]] auto run_typed_checks(const facts& types, std::span<const translation_result* const> files,
                                    std::size_t count) -> std::vector<std::vector<diagnostic>>;

// Removes from `compiled`, Clang's diagnostics of the file with `program`, each
// one that restates a typed error at its place: the runtime's mixed-sign check,
// Clang's narrowing error or warning on a narrowed literal, and its
// `owned-address-return` (-Wreturn-stack-address) of a return that an
// `escaping-borrow` reports; also an error in the function that a metafunction
// generates from the one the typed error is in, which Clang places where that
// function begins.
auto drop_restated(std::vector<diagnostic>& compiled, const std::vector<diagnostic>& typed,
                   const ir_program& program) -> void;

// Adds `typed` to `compiled` in source order, without what it restates.
auto add_typed_diagnostics(std::vector<diagnostic>& compiled, const std::vector<diagnostic>& typed,
                           const ir_program& program) -> void;

}
