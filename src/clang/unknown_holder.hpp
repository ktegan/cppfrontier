#pragma once

#include <cppfrontier/lowered.hpp>

#include <clang/AST/ASTContext.h>

#include <string_view>

// Reports, as an error, each definite last use in the translated files that
// the runtime's `cpp2::impl::last_use` (`last_use_forward`,
// `last_use_argument`, `last_use_move_only`) moves while a holder of it may
// still point into it: the holder's `cpp2::impl::owner` holds only by the
// default for a class the trait does not know (`owner<H>`, but not
// `owner<known_owner<H>>`), and one such class may refer to an object it does
// not own (`type_info::refers`). Holders through others,
// `any_owner<decltype(g), decltype(h)>`, are reported when none of them owns
// its data otherwise.

namespace cppfrontier {

// The error's code, which its message begins with as `cpp2:<code>: `. Its
// message holds `$LATER`, which the translator replaces with the line of the
// holder's later use.
inline constexpr auto unknown_holder_code = std::string_view{"unknown-holder-last-use"};

auto report_unknown_holders(clang::ASTContext& context, const lowered_unit& lowered) -> void;

}
