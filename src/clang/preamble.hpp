#pragma once

#include "binder.hpp"
#include "compile.hpp"
#include "session.hpp"

#include <cppfrontier/language_server.hpp>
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
// runtime and the includes). The declarations' preamble is built on a thread
// of its own, while checks go on with the preamble they have, and serves a
// text that differs from its prefix only in blank lines and `#line`
// directives, as an edit that moves the lines of the declarations makes it:
// the check parses the preamble's prefix and places its lines where the text
// has them. This header does not include Clang's headers.

namespace cppfrontier {

struct document_check_options final {
    // The source lines (first, last) of the main file whose function bodies
    // are parsed: a function definition whose Cpp2 line (by `#line`) is in
    // one of them, and every one of the lowered `.h2` headers. Every body
    // when empty.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> bodies;
    // Runs on the facts of the parse.
    std::function<void(const clang_facts&)> analyze;
    // As `compile_options::decided`, for the bodies that are parsed.
    const decisions* decided = nullptr;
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

    // Starts building the declarations' preamble of the text checked last,
    // which checks reuse but do not build, when one is pending and none is
    // being built. `before`, if given, runs first on the building thread, as
    // a test holds the build with it.
    auto prepare(const lowered_unit& lowered, const std::string& path, const std::vector<clang_file>& files = {},
                 std::function<void()> before = {}) -> void;
    [[nodiscard]] auto prepare_pending() const -> bool;
    // Whether a preamble is being built, or was built and is not yet kept,
    // which the next check or `finish_preparing` does.
    [[nodiscard]] auto preparing() const -> bool;
    auto finish_preparing() -> void;

    // The bytes the preambles hold in memory, or 0 without one.
    [[nodiscard]] auto preamble_size() const -> std::size_t;
    // Which preamble the last check parsed after.
    [[nodiscard]] auto last_preamble() const -> check_preamble;

private:
    struct state;
    const clang_session* session_;
    std::unique_ptr<state> state_;
};

}
