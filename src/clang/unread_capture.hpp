#pragma once

#include <cppfrontier/lowered.hpp>

#include <clang/AST/ASTContext.h>

// Reports, as an error, a capture `x$` that its function expression only
// changes: each mention assigns it or applies `++` or `--` to it, in a
// statement of its own, so the change of the copy is lost. Its type is a
// fundamental, enumeration or pointer type, or a standard string or container
// of such, whose assignment does nothing else.

namespace cppfrontier {

auto report_unread_captures(clang::ASTContext& context, const lowered_unit& lowered) -> void;

}
