#pragma once

#include <cstdint>

namespace cppfrontier {

// What a check of a document parsed after: nothing precompiled, the
// precompiled leading directives, or the declarations, as precompiled or
// precompiled with lines that an edit since moved.
enum class check_preamble : std::uint8_t { none, directives, declarations, moved_declarations };

}
