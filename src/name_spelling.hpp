#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

// What begins and ends a spelled name or type.
namespace cppfrontier {

// `__identifier__class` is the name `class`, whose Cpp1 spelling is `cpp2_class`.
inline constexpr auto identifier_escape = std::string_view{"__identifier__"};
inline constexpr auto escaped_cpp1_prefix = std::string_view{"cpp2_"};

inline constexpr auto global_qualifier = std::string_view{"::"};
inline constexpr auto std_qualifier = std::string_view{"std::"};
inline constexpr auto cpp2_qualifier = std::string_view{"cpp2::"};
inline constexpr auto cpp2_impl_qualifier = std::string_view{"cpp2::impl::"};
inline constexpr auto const_qualifier = std::string_view{"const "};

// `using a::_;` names every member of `a`, and `xs...` is a pack.
inline constexpr auto wildcard_suffix = std::string_view{"::_"};
inline constexpr auto pack_suffix = std::string_view{"..."};

inline constexpr auto operator_name = std::string_view{"operator"};

// The macros of a UFCS call, `CPP2_UFCS_TEMPLATE` and others, begin with it.
inline constexpr auto ufcs_macro_name = std::string_view{"CPP2_UFCS"};
// The parameter of an `inspect` expression's lambda: its subject.
inline constexpr auto inspect_subject = std::string_view{"__cpp2_expr"};

// The runtime's reference types.
inline auto is_cpp1_reference_name(std::string_view name) -> bool {
    return name == "cpp1_ref" || name == "cpp1_rvalue_ref";
}

// The struct that a function with named return values returns ends with it.
inline constexpr auto named_return_suffix = std::string_view{"_ret"};
// The Cpp1 name of an object `_` begins with it.
inline constexpr auto anonymous_object_prefix = std::string_view{"auto_"};
// A generated header guard ends with it.
inline constexpr auto header_guard_suffix = std::string_view{"_CPP2"};

// The Cpp1 name of the parameter `_` that is the `ordinal`th, from 1.
inline auto unnamed_parameter(std::size_t ordinal) -> std::string {
    return "unnamed_param_" + std::to_string(ordinal);
}
// The Cpp1 name of the template parameter at `index`, which has none in Cpp2.
inline auto unnamed_template_parameter(std::size_t index) -> std::string {
    return "UnnamedTemplateParam" + std::to_string(index + 1);
}

// Removes `prefix` from the beginning of `text`; false if it does not begin with it.
inline auto drop_prefix(std::string_view& text, std::string_view prefix) -> bool {
    if (!text.starts_with(prefix)) return false;
    text.remove_prefix(prefix.size());
    return true;
}
inline auto drop_prefix(std::string& text, std::string_view prefix) -> bool {
    if (!text.starts_with(prefix)) return false;
    text.erase(0, prefix.size());
    return true;
}

// `text` without `prefix`, or without `suffix`, where it has it.
inline auto without_prefix(std::string_view text, std::string_view prefix) -> std::string_view {
    drop_prefix(text, prefix);
    return text;
}
inline auto without_suffix(std::string_view text, std::string_view suffix) -> std::string_view {
    if (text.ends_with(suffix)) text.remove_suffix(suffix.size());
    return text;
}

// The name that `name` spells, written with the escape or not, and written with it.
inline auto without_escape(std::string_view name) -> std::string_view {
    return name.size() > identifier_escape.size() ? without_prefix(name, identifier_escape) : name;
}
inline auto escaped_name(std::string_view name) -> std::string {
    return std::string{identifier_escape} + std::string{name};
}

inline auto replace_all(std::string text, std::string_view from, std::string_view to) -> std::string {
    for (auto at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
    }
    return text;
}

// `text` with `cpp2::impl::`, which no program names, as `cpp2::`.
inline auto without_impl(std::string text) -> std::string {
    return replace_all(std::move(text), cpp2_impl_qualifier, cpp2_qualifier);
}

// Whether `text` begins with `word` as a whole identifier.
inline auto begins_with_word(std::string_view text, std::string_view word) -> bool {
    const auto continues = [](char value) {
        return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || (value >= '0' && value <= '9') ||
            value == '_';
    };
    return text.starts_with(word) && (text.size() == word.size() || !continues(text[word.size()]));
}

}
