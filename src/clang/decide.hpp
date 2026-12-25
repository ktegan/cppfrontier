#pragma once

#include "compile.hpp"

#include <clang/AST/ASTContext.h>

#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

// The decision round's analysis (decision 43, policy M): after a parse with
// errors, which definite last uses to keep unmoved in the next round.

namespace clang {
class Sema;
}

namespace cppfrontier {

inline constexpr auto last_use_copied_code = std::string_view{"last-use-copied"};
inline constexpr auto move_copies_code = std::string_view{"move-copies"};

// The decisions after a parse of `lowered`, lowered with `current`, whose
// errors are at `errors` (a file of the unit, 0 for the translated file and
// n for header n - 1, and an offset there): `current` and each last use that
// - is an argument of a call that is ill-formed with it moved and that,
//   rebuilt by Sema with every last use among its arguments unmoved, binds
//   it to an lvalue reference;
// - speculatively, is an argument of an ill-formed call whose binding is not
//   known (a runtime helper whose body failed), or has no resolved use and
//   is on a line with an error, as in an instantiation that failed, where
//   no other last use is decided.
// Each site added is appended to `sites`.
[[nodiscard]] auto decide(clang::ASTContext& context, clang::Sema& sema, const lowered_unit& lowered,
                          const std::vector<std::pair<std::uint32_t, std::uint32_t>>& errors,
                          const decisions& current, std::vector<decided_site>& sites) -> decisions;

// After a parse without errors of `lowered`, lowered with `current`, unless
// null: the decisions of another round, which moves again each last use kept
// unmoved that the program copies, since another last use of its call may be
// why it failed. One that failed so again is an error (`last-use-copied`), and
// each `move x` that copies `x`, outside template instantiations, a warning
// (`move-copies`).
[[nodiscard]] auto report_copies(clang::ASTContext& context, clang::Sema& sema, const lowered_unit& lowered,
                                 const decisions* current) -> std::optional<decisions>;

}
