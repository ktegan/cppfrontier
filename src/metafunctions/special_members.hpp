#pragma once

// The constructors, assignments and destructor of a type: which of them it
// declares, and those generated for it.

#include <cppfrontier/pipeline.hpp>

#include "../trait_metafunction.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace cppfrontier::reflection_detail {

[[nodiscard]] auto is_base_member(const ir_declaration& member) -> bool;

// An object member that each value holds, a base or a data member: not a
// `==` constant or a `lazy` object, which are static.
[[nodiscard]] auto is_instance_object(const ir_declaration& member) -> bool;

[[nodiscard]] auto is_data_member(const ir_declaration& member) -> bool;

// A base or a data member held in a helper base: what a constructor initializes
// as a base, and its name in a leading `name = value;` statement.
[[nodiscard]] auto base_type(const ir_declaration& member) -> const std::string&;

[[nodiscard]] auto is_value_type(const ir_declaration& declaration) -> bool;

auto classify_special_members(const ir_program& program, const ir_declaration* parent,
                              ir_declaration& type, std::vector<diagnostic>& diagnostics)
    -> void;

// Reports that the metafunction `metafunction` cannot apply to `member` of
// `type`, which an earlier metafunction generated, at the type, once for the
// two metafunctions.
auto combination_error(std::vector<diagnostic>& diagnostics, const ir_declaration& type,
                       std::string_view metafunction, const ir_declaration& member) -> void;

// Reports the error `message` of the metafunction `metafunction` about
// `member` of `type`; a member an earlier metafunction generated was not
// written, so it is a `combination_error`.
auto member_error(std::vector<diagnostic>& diagnostics, const ir_declaration& type,
                  std::string_view metafunction, const ir_declaration& member, std::string code,
                  std::string message) -> void;

[[nodiscard]] auto is_copy_or_move(const ir_declaration& member) -> bool;

[[nodiscard]] auto is_assignment_with_that(const ir_declaration& declaration) -> bool;

[[nodiscard]] auto is_copy_constructor(const ir_declaration& declaration) -> bool;

[[nodiscard]] auto is_move_constructor(const ir_declaration& declaration) -> bool;

// A function with a `virtual`, `override` or `final` this parameter.
[[nodiscard]] auto is_virtual_function(const ir_declaration& member) -> bool;

// A type with a base or a virtual function.
[[nodiscard]] auto is_polymorphic(const ir_declaration& type) -> bool;

// Whether `type` declares the copy or move function `special` from `that`: as
// classified, or by shape for a type declared later. A converting assignment
// generated from a converting constructor is classified as a copy assignment,
// but takes no `that`.
[[nodiscard]] auto declares_from_that(const ir_declaration& type, ir_declaration::special_member_kind special,
                                      passing_style receiver, passing_style from) -> bool;

[[nodiscard]] auto has_assignment(const ir_declaration& declaration) -> bool;

[[nodiscard]] auto make_copy_assignment(const ir_declaration& declaration) -> ir_declaration;

[[nodiscard]] auto is_cpp2_constructor(const ir_declaration& declaration) -> bool;

[[nodiscard]] auto has_constructor_with_that(const ir_declaration& declaration) -> bool;

[[nodiscard]] auto make_default_constructor(const ir_declaration& type) -> ir_declaration;

[[nodiscard]] auto make_defaulted_default_constructor(const ir_declaration& type) -> ir_declaration;

[[nodiscard]] auto make_copy_constructor(const ir_declaration& type) -> ir_declaration;

[[nodiscard]] auto make_move_constructor(const ir_declaration& type) -> ir_declaration;

// Deletes the copy constructor and assignment of `type`, unless they are deleted.
auto add_deleted_copy_members(ir_program& program, ir_declaration& type) -> void;

auto apply_implicit_special_members(ir_program& program, ir_declaration& declaration) -> void;

// As upstream, the postfix form of `++` and `--` returns a copy, so a type
// that cannot be copied does not get one.
auto mark_postfix_counterparts(ir_declaration& type) -> void;

// A constructor callable without arguments, as one whose parameters all have
// defaults or are a pack.
[[nodiscard]] auto is_default_constructor(const ir_declaration& member) -> bool;

[[nodiscard]] auto has_default_constructor(const ir_declaration& declaration) -> bool;

// Beside another constructor callable without arguments, such a call is
// ambiguous, so it stays so.
auto mark_zero_argument_constructors(ir_declaration& type) -> void;

// The `@struct` constructor `(out this, forward m_: T, ...)` that sets each
// data member, and a defaulted default constructor when every member has an
// initializer and the type has none.
auto add_memberwise_constructor(ir_program& program, ir_declaration& declaration) -> void;

// Reports that the metafunction `name`, which makes `type` copyable, cannot
// apply to it when it deletes its copy functions, as only a metafunction does.
[[nodiscard]] auto deletes_copy(const ir_declaration& type, std::string_view name,
                                std::vector<diagnostic>& diagnostics) -> bool;

// Adds the Cpp2 members `text` that a metafunction generates to `type`.
auto add_generated_members(ir_program& program, ir_declaration& type, const std::string& text,
                           const experiment_set& experiments,
                           std::vector<diagnostic>& diagnostics) -> void;

[[nodiscard]] auto make_virtual_destructor(const ir_declaration& type) -> ir_declaration;

// A type with a virtual function and no written destructor gets a public
// virtual one, or makes the one a metafunction generates, as `@union`'s,
// virtual, unless it is final, so no object is destroyed through it as a base. Where Cpp1 writes the copy and move functions, which a declared
// destructor drops or deprecates, they are defaulted, as is the default
// constructor of a type without a constructor, which the defaulted copy
// constructor drops.
auto add_virtual_destructor(ir_program& program, ir_declaration& declaration,
                            bool cpp1_copies) -> void;

// As `mark_postfix_counterparts` for a non-member `++` or `--` whose operand is a type declared here
// that cannot be copied, or an alias of one; one whose operand is a type not
// declared here gets a postfix form only for a copyable operand.
auto mark_free_postfix_counterparts(ir_program& program) -> void;

}
