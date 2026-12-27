#pragma once

#include <cppfrontier/lowered.hpp>

#include <clang/Sema/Sema.h>

#include <string_view>

// Experiment `checked-noexcept`: reports, as a Clang error, each expression in
// a function declared `noexcept` (`lowered_file::declared_noexcept`) that may
// throw by the rule of C++'s `noexcept` operator, is not in a `try` block with
// a `catch (_)`, and is evaluated at run time: a call of a function that is not
// noexcept, a construction or destruction by one, and a `throw`.
//
// The runtime's functions are not judged by their declarations: each is read in
// its instantiation for what it calls. A contract's report of a violation is
// not an expression that may throw: a handler that throws there ends the
// program.

namespace cppfrontier {

// The error's code, which its message begins with as `cpp2:<code>: `.
inline constexpr auto noexcept_throws_code = std::string_view{"noexcept-throws"};

auto report_declared_noexcept(clang::Sema& sema, const lowered_unit& lowered) -> void;

}
