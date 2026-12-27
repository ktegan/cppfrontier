#include "unit.hpp"

namespace cppfrontier {

auto unit_declaration_of(const check_input& input, decl_ref declaration) -> std::optional<unit_declaration> {
    if (input.unit == nullptr) {
        const auto& node = input.types->decl(declaration).cpp2;
        if (!node) return std::nullopt;
        return unit_declaration{input.program, *input.types, *node};
    }
    auto node = input.unit->all.decl(declaration).cpp2;
    if (!node || node->file >= input.unit->files.size()) return std::nullopt;
    const auto& file = input.unit->files[node->file];
    node->file = 0;
    return unit_declaration{file.program, file.types, *node};
}

}
