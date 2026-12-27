#pragma once

// The names of what `@trait` generates for the trait `Trait`, declared beside
// it, and of what an implementation declares.

#include <cppfrontier/ir.hpp>

#include "digits.hpp"
#include "name_spelling.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace cppfrontier::trait_names {

// The function that an `@impl` declares for its trait and type.
inline constexpr auto implements = std::string_view{"__cpp2_implements"};
// The object that a trait's function is called on, and the type implementing the trait.
inline constexpr auto object = "__cpp2_self";
inline constexpr auto implementer = "__cpp2_T";
// The function that says whether the type has the trait's function `index`.
inline constexpr auto has_prefix = "__cpp2_has_";
[[nodiscard]] inline auto has(std::size_t index) -> std::string { return has_prefix + std::to_string(index); }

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
inline constexpr auto dyn_prefix = std::string_view{"dyn_"};
[[nodiscard]] inline auto dyn(std::string_view trait) -> std::string { return std::string{dyn_prefix} + std::string{trait}; }
// Of a generic trait, the tag that finds an implementation whatever its
// arguments, and the only implementation for a type.
[[nodiscard]] inline auto any(std::string_view trait) -> std::string { return std::string{trait} + "_any"; }
[[nodiscard]] inline auto only(std::string_view trait) -> std::string { return std::string{trait} + "_only"; }
// Its associated type, or the type standing for its parameter, `name`.
[[nodiscard]] inline auto member(std::string_view trait, std::string_view name) -> std::string {
    return std::string{trait} + "_" + std::string{name};
}
// A type without members, for a template parameter of a generic function.
[[nodiscard]] inline auto opaque(std::string_view trait) -> std::string { return std::string{trait} + "_opaque"; }
// The default of its associated type `name`.
[[nodiscard]] inline auto default_type(std::string_view trait, std::string_view name) -> std::string {
    return std::string{trait} + "_default_" + std::string{name};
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

// The name in an `@impl<Trait, Type>` of its operator function `name`,
// `operator+`: a static member function in Cpp1, which no operator can be.
inline constexpr auto operator_prefix = std::string_view{"__cpp2_operator"};
[[nodiscard]] inline auto implementation_operator(std::string_view name) -> std::string {
    auto result = std::string{operator_prefix};
    for (const auto symbol : name.substr(operator_name.size())) {
        result += "_" + std::to_string(static_cast<int>(symbol));
    }
    return result;
}
// The operator function that `name` is the `implementation_operator` of.
[[nodiscard]] inline auto operator_of(std::string_view name) -> std::optional<std::string> {
    if (!name.starts_with(operator_prefix)) return std::nullopt;
    auto result = std::string{operator_name};
    for (auto at = operator_prefix.size(); at < name.size();) {
        auto symbol = 0;
        for (++at; at < name.size() && name[at] != '_'; ++at) symbol = symbol * detail::decimal_base + (name[at] - '0');
        result += static_cast<char>(symbol);
    }
    return result;
}

}
