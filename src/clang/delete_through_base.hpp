#pragma once

#include <cppfrontier/lowered.hpp>

#include <clang/AST/ASTContext.h>

#include <string_view>

// Reports, as a Clang warning that a Cpp2 line makes an error (`undefined_behavior`),
// each conversion of an owner of a D to `std::unique_ptr<B>` with the default
// deleter, where B is a base of D whose destructor is not virtual: deleting the
// D as a B is undefined behavior. The owner is a `std::unique_ptr<D>` or a `D*`
// that a `std::unique_ptr<B>` constructor, assignment or `reset` takes, in the
// translated file or a lowered `.h2` header, or in a function defined
// outside them that such a file calls, directly or through other such
// functions, as `emplace_back` does: that conversion is reported at the call.

namespace cppfrontier {

// The warning's code, which its message begins with as `cpp2:<code>: `.
inline constexpr auto delete_through_base_code = std::string_view{"delete-through-base"};

auto report_delete_through_base(clang::ASTContext& context, const lowered_unit& lowered) -> void;

}
