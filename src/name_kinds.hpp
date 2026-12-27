#pragma once

#include <cppfrontier/ir.hpp>

#include <string>
#include <string_view>

// The kinds of declaration that Cpp1 lets share a name in one scope, where a
// function or object hides a type.
namespace cppfrontier::name_kinds {

inline constexpr auto type = 1u;
inline constexpr auto function = 2u;
inline constexpr auto object = 4u;

// Whether the union `kinds` holds a type and what hides it.
constexpr auto hides_type(unsigned kinds) -> bool {
    return (kinds & type) != 0 && (kinds & (function | object)) != 0;
}

// The error at `span`, where the declarations of `name` have the union `kinds`.
inline auto hidden_type(source_span span, std::string_view name, unsigned kinds) -> diagnostic {
    return {"type-and-function", diagnostic_severity::error, span,
            "'" + std::string{name} + "' names both a type and " + ((kinds & function) != 0 ? "a function" : "an object") +
                " in one scope, where Cpp1 would hide the type behind it"};
}

}
