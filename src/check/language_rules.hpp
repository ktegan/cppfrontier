#pragma once

#include <cppfrontier/pipeline.hpp>

#include "known_callees.hpp"
#include "../declaration_bindings.hpp"
#include "../scope_model.hpp"

#include <vector>

namespace cppfrontier::safety_detail {

auto check_marked_arguments(const ir_program& program, const known_types& types,
                             std::vector<diagnostic>& diagnostics) -> void;
auto check_member_reads(const ir_program& program, const scope_model& scopes,
                        std::vector<diagnostic>& diagnostics) -> void;
auto check_implicitly_set_members(const ir_program& program, const scope_model& scopes,
                                  std::vector<diagnostic>& diagnostics) -> void;
auto check_namespace_object_reads(const ir_program& program, const scope_model& scopes,
                                  std::vector<diagnostic>& diagnostics) -> void;
auto check_namespace_names(const ir_program& program, const scope_model& scopes,
                           std::vector<diagnostic>& diagnostics) -> void;
auto check_own_initializers(const ir_program& program, const scope_model& scopes,
                            std::vector<diagnostic>& diagnostics) -> void;
auto check_template_signature_lambdas(const ir_program& program, const scope_model& scopes,
                                      std::vector<diagnostic>& diagnostics) -> void;
auto check_unmarked_out_arguments(const ir_program& program, const known_types& types,
                                  std::vector<diagnostic>& diagnostics) -> void;
auto check_pattern_name_writes(const ir_program& program, const scope_model& scopes,
                               std::vector<diagnostic>& diagnostics) -> void;
auto check_increment_values(const ir_program& program, const scope_model& scopes,
                            std::vector<diagnostic>& diagnostics) -> void;
auto check_uncaptured_names(const ir_program& program, const scope_model& scopes,
                            const name_table& names, std::vector<diagnostic>& diagnostics)
    -> void;
auto check_constant_captures(const ir_program& program, std::vector<diagnostic>& diagnostics)
    -> void;
auto check_capture_scopes(const ir_program& program, const scope_model& scopes,
                          const known_types& types, std::vector<diagnostic>& diagnostics)
    -> void;
auto check_deduced_lists(const ir_program& program, std::vector<diagnostic>& diagnostics)
    -> void;
auto check_deferred_references(const ir_program& program, const scope_model& scopes,
                               std::vector<diagnostic>& diagnostics) -> void;

}  // namespace cppfrontier::safety_detail
