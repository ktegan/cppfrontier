#pragma once

// The names of what `@trait` generates for the trait `Trait`, declared beside
// it, and of what an implementation declares.

#include <cppfrontier/ir.hpp>

#include <optional>
#include <string>
#include <string_view>

namespace cppfrontier::trait_names {

// The function that an `@impl` declares for its trait and type.
inline constexpr auto implements = std::string_view{"__cpp2_implements"};
// The object that a trait's function is called on.
inline constexpr auto object = std::string_view{"__cpp2_self"};

// The concept that holds for the types implementing it.
[[nodiscard]] inline auto implemented(std::string_view trait) -> std::string { return std::string{trait} + "_implemented"; }
// The aliases of the types its functions name.
[[nodiscard]] inline auto types(std::string_view trait) -> std::string { return std::string{trait} + "_types"; }
// The functions by which it is called on a type.
[[nodiscard]] inline auto calls(std::string_view trait) -> std::string { return std::string{trait} + "_calls"; }
// The bodies it provides.
[[nodiscard]] inline auto defaults(std::string_view trait) -> std::string { return std::string{trait} + "_defaults"; }
// A type with exactly its functions.
[[nodiscard]] inline auto archetype(std::string_view trait) -> std::string { return std::string{trait} + "_archetype"; }
// The type erasing which type implements it.
[[nodiscard]] inline auto dyn(std::string_view trait) -> std::string { return "dyn_" + std::string{trait}; }
// Of a generic trait, the tag that finds an implementation whatever its
// arguments, and the only implementation for a type.
[[nodiscard]] inline auto any(std::string_view trait) -> std::string { return std::string{trait} + "_any"; }
[[nodiscard]] inline auto only(std::string_view trait) -> std::string { return std::string{trait} + "_only"; }
// Its associated type, or the type standing for its parameter, `name`.
[[nodiscard]] inline auto member(std::string_view trait, std::string_view name) -> std::string {
    return std::string{trait} + "_" + std::string{name};
}
// `value` of the type `type`, `::Iterator_Item<T>`.
[[nodiscard]] inline auto member_of(const associated_type& value, const std::string& type) -> std::string {
    return value.is_self() ? type
        : template_instance(member(value.trait.name, value.name), type, value.trait.arguments);
}

// The namespace of its functions, and the trait whose namespace `name` is.
inline constexpr auto functions_suffix = std::string_view{"_functions"};
[[nodiscard]] inline auto functions(std::string_view trait) -> std::string {
    return std::string{trait} + std::string{functions_suffix};
}
[[nodiscard]] inline auto trait_of_functions(std::string_view name) -> std::optional<std::string_view> {
    if (!name.ends_with(functions_suffix)) return std::nullopt;
    return name.substr(0, name.size() - functions_suffix.size());
}

}
