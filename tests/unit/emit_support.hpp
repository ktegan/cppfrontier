#pragma once

#include "../../src/declaration_bindings.hpp"
#include "../../src/scope_model.hpp"

#include <cppfrontier/pipeline.hpp>

namespace test_support {

// The Cpp1 of `program`, built by hand or copied, with `plan`.
inline auto emit_cpp1(const cppfrontier::ir_program& program, const cppfrontier::source_text& source,
                      const cppfrontier::token_list& tokens,
                      const cppfrontier::translation_options& options,
                      const cppfrontier::initialization_plan& plan = {}) -> cppfrontier::emit_result {
    auto input = program;
    input.cpp1 = cppfrontier::read_cpp1_model(source);
    const auto scopes = cppfrontier::scope_model{input};
    return cppfrontier::emit_cpp1(input, scopes, cppfrontier::name_table{input, scopes, tokens, &source},
                                  source, {}, tokens, options, plan);
}

}
