#pragma once

// The construction and assignment that types.md generates from an
// `operator=: (out this, that)` and its like.

#include <cppfrontier/pipeline.hpp>

#include "metafunction.hpp"

#include <string>

namespace cppfrontier::reflection_detail {

[[nodiscard]] auto make_value_set_member(const ir_declaration& source, const ir_declaration& type,
                                         ir_declaration::special_member_kind kind)
    -> ir_declaration;

struct declared_value_set final {
    const ir_declaration* copy_constructor = nullptr;
    const ir_declaration* move_constructor = nullptr;
    const ir_declaration* copy_assignment = nullptr;
    const ir_declaration* move_assignment = nullptr;
};

[[nodiscard]] auto declared_value_set_of(const ir_declaration& type) -> declared_value_set;

[[nodiscard]] auto has_no_assignment(const ir_program& program, const alias_names& aliases,
                                     const ir_declaration& base) -> bool;

// The spelling of the base of `type`, whose enclosing declaration is `parent`,
// that is a Cpp2 type without a copy assignment.
[[nodiscard]] auto base_without_assignment(const ir_program& program, const alias_names& aliases,
                                           const ir_declaration& type, const ir_declaration* parent)
    -> std::string;

// A base without an assignment keeps the copy constructor from generating them.
auto generate_value_set(ir_program& program, const alias_names& aliases, ir_declaration& type,
                        bool assignable_bases) -> void;

}
