#pragma once

#include <cppfrontier/lowered.hpp>

#include <string_view>

namespace clang {
class Sema;
}

namespace cppfrontier {

inline constexpr auto move_copies_code = std::string_view{"move-copies"};

// Reports each written `move x`, outside template instantiations, that copies
// `x`, whose class has no move or which is const (`move-copies`).
auto report_move_copies(clang::Sema& sema, const lowered_unit& lowered) -> void;

}
