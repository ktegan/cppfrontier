#pragma once

#include "compile.hpp"

#include <clang/AST/ASTContext.h>

#include <cstdint>
#include <utility>
#include <vector>

// The decision round's analysis (decision 43, policy M): after a parse with
// errors, or any parse under `move-only-to-known-callees`, which definite
// last uses to keep unmoved in the next round.

namespace clang {
class Sema;
}

namespace cppfrontier {

// The decisions after a parse of `lowered`, lowered with `current`, whose
// errors are at `errors` (a file of the unit, 0 for the translated file and
// n for header n - 1, and an offset there): `current` and each last use that
// - is an argument of a call that is ill-formed with it moved and that,
//   rebuilt by Sema with every last use among its arguments unmoved, binds
//   it to an lvalue reference;
// - speculatively, is an argument of an ill-formed call whose binding is not
//   known (a runtime helper whose body failed), or has no resolved use and
//   is on a line with an error, as in an instantiation that failed, where
//   no other last use is decided;
// - with `move_only_to_known_callees`, is an argument of a well-formed call
//   or construction, or the object of a UFCS call, that in some context,
//   rebuilt by Sema with its last uses unmoved, binds it to neither a
//   parameter taken by value or rvalue reference nor the object of a
//   `move this` member function (and is not ill-formed so).
// Each site added is appended to `sites`.
[[nodiscard]] auto decide(clang::ASTContext& context, clang::Sema& sema, const lowered_unit& lowered,
                          const std::vector<std::pair<std::uint32_t, std::uint32_t>>& errors,
                          const decisions& current, bool move_only_to_known_callees,
                          std::vector<decided_site>& sites) -> decisions;

}
