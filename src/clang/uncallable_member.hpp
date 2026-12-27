#pragma once

#include <cppfrontier/lowered.hpp>

#include <string_view>

namespace clang {
class ASTContext;
}

namespace cppfrontier {

inline constexpr auto uncallable_member_code = std::string_view{"uncallable-member"};

// Reports each `x.f(args)` that calls a function `f(x, args)` although the type
// of `x` has a member `f`, which cannot be called so (`uncallable-member`).
auto report_uncallable_members(clang::ASTContext& context, const lowered_unit& lowered) -> void;

}
