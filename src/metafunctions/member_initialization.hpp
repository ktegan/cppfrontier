#pragma once

// The initialization of the bases and data members in a constructor or
// assignment, from the statements that begin its body.

#include <cppfrontier/pipeline.hpp>

#include "metafunction.hpp"

#include <string>
#include <vector>

namespace cppfrontier::reflection_detail {

// The Cpp2 signature of an `operator=`, as `operator=: (inout this, x: int)`.
[[nodiscard]] auto assignment_signature(const ir_declaration& function) -> std::string;

// The function a generated function is generated from: a metafunction's, or
// the constructor or assignment with its span.
[[nodiscard]] auto generated_from(const ir_declaration& type, const ir_declaration& function)
    -> std::vector<ir_declaration>::const_iterator;

// As upstream, each constructor and `operator=` assignment sets the bases and
// data members in declaration order: from a leading `name = value;` (or
// `Base = value;`) statement, else from `that` in a copy or move, else from the
// declared initializer, which an assignment sets explicitly and a constructor
// leaves to Cpp1. A member set by none of these is diagnosed.
auto apply_member_initialization(const ir_program& program, const alias_names& aliases,
                                 ir_declaration& type, std::vector<diagnostic>& diagnostics)
    -> void;

// A move function's generated `member = that.member` and `Base = that` move
// from `that`, as a Cpp1 defaulted move does, unless the function also reads
// that part of `that`: a mention of `that.member` keeps that member's copy, and
// any other use of `that` keeps all of them. In the move version generated from
// `(out this, that)`, so does a body statement `x = that.member;` that has the
// only mention of `that.member` (`ir_declaration::that_moves`), and `Base = that;`.
auto apply_moves_from_that(const ir_program& program, ir_declaration& type) -> void;

}
