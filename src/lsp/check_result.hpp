#pragma once

// What a check of a document found, and how a check of only some of its
// bodies continues the last one.

#include <cppfrontier/lowered.hpp>
#include <cppfrontier/translator.hpp>

#include "../clang/compile.hpp"
#include "fact_entries.hpp"
#include "line_change.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace cppfrontier::lsp {

// The members of a class, for completion and signature help.
using member_list = std::vector<class_member>;

// What a check found, for the text it checked.
struct check_result final {
    std::vector<std::string> lines;
    // Clang's and the typed checks' diagnostics on the document.
    std::vector<diagnostic> diagnostics;
    // Clang's diagnostics on each lowered header, by its canonical path.
    std::map<std::string, std::vector<diagnostic>> headers;
    std::vector<fact_entry> facts;
    // The facts of each lowered header, by its canonical path, from the last
    // check that parsed every body.
    std::map<std::string, std::vector<fact_entry>> header_facts;
    // The members of each class that a fact's `class_key` names.
    std::map<std::string, std::shared_ptr<const member_list>> members;
    // The lowered headers it read.
    std::vector<clang_file> files;
};

// Source lines [first, last] of declarations.
using line_extents = std::vector<std::pair<std::uint32_t, std::uint32_t>>;

[[nodiscard]] auto within(const line_extents& extents, std::uint32_t line) -> bool;

// Adds the smallest declaration around each line `hunk` changed in the
// translation's lowered text to `extents`. A deletion touches the lines
// around it.
auto add_touched(const lowered_file& lowered, const line_change::hunk& hunk, line_extents& extents) -> void;

// The declarations outside `touched` whose results in `before` `change` may
// have made stale: those with a fact whose target in the document begins or
// ends on a changed line, or a diagnostic whose note is on one. When it
// changed more than the inside of a function body that only the function
// depends on (`inside_body`), also those that name a declaration that begins
// in a declaration such a change touched, those with a fact whose target in
// the document overlaps one, as an implicit call's does, and those with a
// diagnostic, which the change may resolve.
[[nodiscard]] auto dependent_declarations(const check_result& before, const line_change& change,
                            const translation_result& translation, const line_extents& touched) -> line_extents;

// `before`'s results moved to the text `change` made from it, outside
// `checked`, which a check of only some bodies of the new text parsed, with
// that check's results, `after`, inside it.
[[nodiscard]] auto merged(const check_result& before, const line_change& change,
            const line_extents& checked, check_result after)
    -> check_result;

}
