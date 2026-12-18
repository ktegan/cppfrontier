#pragma once

#include "binder.hpp"
#include "compile.hpp"
#include "session.hpp"

#include <cppfrontier/lowered.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// Checks one document's translation again after each edit, as the language
// server does: a prefix of its lowered text is precompiled once, as a
// preamble built with -fpch-instantiate-templates, and reused while it does
// not change; a check may parse only some function bodies. The prefix is the
// text before the first function definition (after the last include, if one
// follows it) that the last parse found, or else the leading directives (the
// runtime and the includes). This header does not include Clang's headers.

namespace cppfrontier {

struct document_check_options final {
    // The source lines (first, last) of the main file whose function bodies
    // are parsed: a function definition whose Cpp2 line (by `#line`) is in
    // one of them, and every one of the lowered `.h2` headers. Every body
    // when empty.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> bodies;
    // Runs on the facts of the parse.
    std::function<void(const clang_facts&)> analyze;
    // Asked after each top-level declaration that the parse reads, and
    // before the facts are bound: once it is true, the parse ends, and the
    // check returns nothing.
    std::function<bool()> stop;
};

class document_checker final {
public:
    explicit document_checker(const clang_session& session);
    document_checker(document_checker&&) noexcept;
    auto operator=(document_checker&&) noexcept -> document_checker&;
    ~document_checker();

    // Checks `lowered.main`, read as the file `path`, with each of `files` in
    // place of the file at its path, as `compile_lowered` does without an
    // object file; nothing when `options.stop` ended the parse.
    [[nodiscard]] auto check(const lowered_unit& lowered, const std::string& path,
                             const std::vector<clang_file>& files = {},
                             const document_check_options& options = {}) -> std::optional<compiled_translation>;

    // Builds the declarations' preamble of the text checked last, which a
    // check of every body builds and a check of some bodies only reuses,
    // when one is pending.
    auto prepare(const lowered_unit& lowered, const std::string& path, const std::vector<clang_file>& files = {})
        -> void;
    [[nodiscard]] auto prepare_pending() const -> bool;

    // The bytes the preambles hold in memory, or 0 without one.
    [[nodiscard]] auto preamble_size() const -> std::size_t;
    // How many times a preamble was built.
    [[nodiscard]] auto preamble_builds() const -> std::size_t;

private:
    struct state;
    const clang_session* session_;
    std::unique_ptr<state> state_;
};

}
