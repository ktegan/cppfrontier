#pragma once

// The Cpp2 wording of what Clang reports about the code that `@trait` and
// `@impl` generate (experiment `trait`).

#include "phrasing.hpp"

#include <optional>
#include <string>

namespace clang {
class ASTContext;
}

namespace cppfrontier::trait_phrasing {

// For the failed static assertion `text` of an `@impl`, that another
// implementation matches as well.
[[nodiscard]] auto repeated_implementation(const clang_report_group& group, const std::string& text)
    -> std::optional<phrased>;

// For a redefinition, that of `@impl<Into<int>>` by `@impl<Into<Num>>`, `Num`
// being an alias of `int`.
[[nodiscard]] auto redefined_implementation(const clang_report_group& group) -> std::optional<phrased>;

// For a constraint that depends on itself, as with `@impl<Show, T> <T: Print>`
// and `@impl<Print, T> <T: Show>`.
[[nodiscard]] auto recursive_implementation(const clang_report_group& group) -> std::optional<phrased>;

// For the text `note` of a note of `group`, that a type does not implement a trait.
[[nodiscard]] auto unimplemented(const clang_report_group& group, const std::string& note)
    -> std::optional<std::string>;

// What to add to a report that no `written`, `f` or `f<int>`, can be called on
// an object, and that a type has no member `name`, where a trait has such a
// function; empty if none has.
[[nodiscard]] auto call_suggestion(const clang::ASTContext& context, const std::string& written) -> std::string;
[[nodiscard]] auto member_suggestion(const clang::ASTContext& context, const std::string& name) -> std::string;

}
