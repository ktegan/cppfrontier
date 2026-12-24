#pragma once

// Cpp2 text that a metafunction generates its members as.

#include <cppfrontier/pipeline.hpp>

#include <initializer_list>
#include <string>
#include <string_view>

namespace cppfrontier::reflection_detail {

// The name `name` in generated Cpp2 code: escaped where Cpp2 or Cpp1 reads
// the word as other than a name, as `__identifier__in` for a type `in`.
[[nodiscard]] auto code_name(std::string_view name) -> std::string;

// Adds a generated member with its own symbol.
auto add_member(ir_program& program, ir_declaration& type, ir_declaration member) -> void;

// A dependent name, `T::x`, which a template argument names as a type only
// when marked `type`.
[[nodiscard]] auto is_dependent_name(const type_id& type) -> bool;

// `type` written as a template argument in generated code.
[[nodiscard]] auto template_argument_text(const type_id& type) -> std::string;

// The type a metafunction argument names, `@enum<T::x>`, whose names are
// dependent as in the templates around `type`.
[[nodiscard]] auto argument_type(std::string_view text, const ir_declaration& type, expression_grammar grammar)
    -> type_id;

// The name `preferred` for a parameter of generated code, followed by `_`
// until it is none of `hidden`, the types the function names after it.
[[nodiscard]] auto unhiding_name(std::string preferred, std::initializer_list<std::string_view> hidden)
    -> std::string;

// Records the generated member `name` of `kind` as a case of the sum type `declaration`.
auto add_sum_case(ir_declaration& declaration, std::string_view name, declaration_kind kind)
    -> void;

}
