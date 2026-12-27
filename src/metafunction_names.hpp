#pragma once

#include <string_view>

// The metafunctions, by the name after the `@`.
namespace cppfrontier::metafunction_name {

inline constexpr auto ordered = std::string_view{"ordered"};
inline constexpr auto weakly_ordered = std::string_view{"weakly_ordered"};
inline constexpr auto partially_ordered = std::string_view{"partially_ordered"};
inline constexpr auto value = std::string_view{"value"};
inline constexpr auto weakly_ordered_value = std::string_view{"weakly_ordered_value"};
inline constexpr auto partially_ordered_value = std::string_view{"partially_ordered_value"};
inline constexpr auto basic_value = std::string_view{"basic_value"};
inline constexpr auto copyable = std::string_view{"copyable"};
inline constexpr auto copy_constructible = std::string_view{"copy_constructible"};
inline constexpr auto hashable = std::string_view{"hashable"};
inline constexpr auto interface = std::string_view{"interface"};
inline constexpr auto polymorphic_base = std::string_view{"polymorphic_base"};
inline constexpr auto singleton = std::string_view{"singleton"};
inline constexpr auto linear = std::string_view{"linear"};
inline constexpr auto noncopyable = std::string_view{"noncopyable"};
inline constexpr auto encapsulated = std::string_view{"encapsulated"};
inline constexpr auto cpp1_rule_of_zero = std::string_view{"cpp1_rule_of_zero"};
inline constexpr auto struct_type = std::string_view{"struct"};
inline constexpr auto enum_type = std::string_view{"enum"};
inline constexpr auto flag_enum = std::string_view{"flag_enum"};
inline constexpr auto union_type = std::string_view{"union"};
inline constexpr auto adt = std::string_view{"adt"};
inline constexpr auto regex = std::string_view{"regex"};
inline constexpr auto newtype = std::string_view{"newtype"};
inline constexpr auto quantity = std::string_view{"quantity"};
inline constexpr auto unit = std::string_view{"unit"};
inline constexpr auto sample_traverser = std::string_view{"sample_traverser"};
inline constexpr auto trait = std::string_view{"trait"};
inline constexpr auto impl = std::string_view{"impl"};
inline constexpr auto delegate = std::string_view{"delegate"};
inline constexpr auto sealed = std::string_view{"sealed"};
inline constexpr auto autodiff = std::string_view{"autodiff"};
inline constexpr auto print = std::string_view{"print"};

}
