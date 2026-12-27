#include "enums.hpp"

#include "../cpp1_text.hpp"
#include "../cpp1_type_renderer.hpp"
#include "../digits.hpp"
#include "../expression_queries.hpp"
#include "../metafunction_names.hpp"
#include "../name_spelling.hpp"
#include "generated_text.hpp"
#include "special_members.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <map>
#include <set>
#include <vector>

namespace cppfrontier::reflection_detail {

namespace {

// An enumerator value, as a sign and a magnitude that covers both i64 and u64.
struct enum_value {
    bool negative = false;
    std::uint64_t magnitude = 0;

    auto operator<=>(const enum_value& other) const -> std::strong_ordering {
        if (negative != other.negative) return other.negative <=> negative;
        return negative ? other.magnitude <=> magnitude : magnitude <=> other.magnitude;
    }
    auto operator==(const enum_value&) const -> bool = default;
};

auto to_string(const enum_value& value) -> std::string {
    return (value.negative ? "-" : "") + std::to_string(value.magnitude);
}

// The values an underlying integer type holds.
struct enum_range {
    enum_value min;
    enum_value max;
};

template <typename T>
constexpr auto range_of() -> enum_range {
    constexpr auto min = std::numeric_limits<T>::min();
    return {{min < 0, min < 0 ? static_cast<std::uint64_t>(-(min + 1)) + 1 : 0},
            {false, static_cast<std::uint64_t>(std::numeric_limits<T>::max())}};
}

// The range of a fixed-width or fundamental integer type, by its Cpp1 or
// Cpp2 name, as `ushort`, or nullopt.
auto enum_range_of(std::string_view type) -> std::optional<enum_range> {
    if (!drop_prefix(type, std_qualifier)) drop_prefix(type, cpp2_qualifier);
    if (type == "i8" || type == "int8_t" || type == "signed char" || type == "_schar") {
        return range_of<std::int8_t>();
    }
    if (type == "i16" || type == "int16_t" || type == "short") return range_of<std::int16_t>();
    if (type == "i32" || type == "int32_t" || type == "int") return range_of<std::int32_t>();
    if (type == "i64" || type == "int64_t" || type == "long long" || type == "longlong") {
        return range_of<std::int64_t>();
    }
    if (type == "u8" || type == "uint8_t" || type == "unsigned char" || type == "_uchar") {
        return range_of<std::uint8_t>();
    }
    if (type == "u16" || type == "uint16_t" || type == "unsigned short" || type == "ushort") {
        return range_of<std::uint16_t>();
    }
    if (type == "u32" || type == "uint32_t" || type == "unsigned" || type == "unsigned int" ||
        type == "uint") {
        return range_of<std::uint32_t>();
    }
    if (type == "u64" || type == "uint64_t" || type == "unsigned long long" ||
        type == "ulonglong") {
        return range_of<std::uint64_t>();
    }
    return std::nullopt;
}

// The integer literal `text`, or nullopt if it is outside the range of u64
// or, when negative, of i64.
auto parse_enum_value(std::string_view text) -> std::optional<enum_value> {
    auto value = enum_value{text.starts_with('-'), 0};
    const auto literal = integer_literal(text);
    if (!literal) return std::nullopt;
    const auto& [digits, base] = *literal;
    if (std::from_chars(digits.data(), digits.data() + digits.size(), value.magnitude, base).ec !=
        std::errc{}) {
        return std::nullopt;
    }
    if (value.magnitude == 0) value.negative = false;
    if (value.negative && value.magnitude > range_of<std::int64_t>().min.magnitude) {
        return std::nullopt;
    }
    return value;
}

// The value after `previous`: one more, or for a flag enum the next power of
// two. Nullopt on overflow.
auto next_enum_value(const std::optional<enum_value>& previous, bool flags)
    -> std::optional<enum_value> {
    if (!previous) return enum_value{false, flags ? 1u : 0u};
    if (previous->negative) {
        return flags ? enum_value{false, 1}
                     : enum_value{previous->magnitude > 1, previous->magnitude - 1};
    }
    const auto limit = std::numeric_limits<std::uint64_t>::max();
    if (!flags) {
        if (previous->magnitude == limit) return std::nullopt;
        return enum_value{false, previous->magnitude + 1};
    }
    if (previous->magnitude == 0) return enum_value{false, 1};
    if (previous->magnitude > limit / 2) return std::nullopt;
    return enum_value{false, previous->magnitude * 2};
}

struct enumerator final {
    std::string name;
    // A Cpp2 expression.
    std::string value;
    // Where the user declared it; none for a generated `none`.
    std::optional<source_span> span;
    // Where its written value begins.
    std::optional<source_position> value_begin;
};

// The members of an `@enum` or `@flag_enum` type with these enumerators, as
// upstream's `basic_enum` generates them except for the special members. The
// default value is the first enumerator, or `none` for flags, held as the
// initializer of `_value` unless it is zero.
auto enum_members(const std::string& name, const std::string& underlying,
                  const std::vector<enumerator>& enumerators, bool flags) -> std::string {
    const auto type = code_name(name);
    const auto default_value = flags ? std::string{"none"} : code_name(enumerators.front().name);
    const auto& first = enumerators.front().value;
    auto text = "_value: " + underlying +
        (flags || first == "0" ? std::string{}
                               : " = cpp2::unchecked_narrow<" + underlying + ">(" + first + ")") +
        ";\n"
        "private operator=: (implicit out this, _val: i64) == "
        "_value = cpp2::unchecked_narrow<" + underlying + ">(_val);\n";
    if (flags) {
        for (const auto* op : {"|", "&", "^"}) {
            text += "operator" + std::string{op} + "=: (inout this, that) == _value " + op +
                "= that._value;\n";
        }
        for (const auto* op : {"|", "&", "^"}) {
            text += "operator" + std::string{op} + ": (this, that) -> " + type + " == _value " +
                op + " that._value;\n";
        }
        text += "has: (this, that) -> bool == _value & that._value;\n"
            "set: (inout this, that) == { _value |= that._value; }\n"
            "clear: (inout this, that) == { _value &= that._value~; }\n";
    }
    for (const auto& value : enumerators) {
        text += code_name(value.name) + ": " + type + " == " + value.value + ";\n";
    }
    text += "get_raw_value: (this) -> " + underlying + " == _value;\n"
        "operator<=>: (this, that) -> std::strong_ordering;\n";
    text += "to_string_impl: (this, prefix: std::string_view" +
        std::string{flags ? ", separator: std::string_view) -> std::string = {\n"
                            "ret: std::string = \"(\";\nsep: std::string = ();\n"
                            "if this == none { return \"(none)\"; }\n"
                          : ") -> std::string = {\n"} +
        "pref := cpp2::to_string(prefix);\n";
    for (const auto& value : enumerators) {
        const auto qualified = type + "::" + code_name(value.name);
        if (!flags) {
            text += "if this == " + qualified + " { return pref + \"" + value.name + "\"; }\n";
        }
        else if (value.name != "none") {
            text += "if (this & " + qualified + ") == " + qualified + " { ret += sep + pref + \"" +
                value.name + "\"; sep = separator; }\n";
        }
    }
    text += flags ? "return ret + \")\";\n}\n"
                  : "return \"invalid " + name + " value\";\n}\n";
    text += flags
        ? "to_string: (this) -> std::string = to_string_impl(\"\", \", \");\n"
          "to_code: (this) -> std::string = to_string_impl(\"" + name + "::\", \" | \");\n"
        : "to_string: (this) -> std::string = to_string_impl(\"\");\n"
          "to_code: (this) -> std::string = to_string_impl(\"" + name + "::\");\n";
    const auto source = unhiding_name("s", {name});
    text += "from_string: (" + source + ": std::string_view) -> " + type + " = {\n" +
        (flags ? "ret := none;\nouter: do {\n"
                 "for cpp2::string_util::split_string_list(" + source + ") do (x) {\n"
               : "x := " + source + ";\n");
    // Separate `if`s, since each `else` of a chain nests the rest one level.
    for (const auto& value : enumerators) {
        text += "if \"" + value.name + "\" == x { " +
            (flags ? "ret |= " + type + "::" + code_name(value.name) + "; continue; }\n"
                   : "return " + type + "::" + code_name(value.name) + "; }\n");
    }
    if (flags) text += "break outer;\n}\nreturn ret;\n} while false;\n";
    text += std::string{"cpp2::type_safety.report_violation((\"can't convert string '\" + "
        "cpp2::to_string(" + source + ") + \"' to "} + (flags ? "flag_" : "") +
        "enum of type " + name + "\").c_str());\nreturn " + type + "::" + default_value +
        ";\n}\n";
    text += "from_code: (" + source + ": std::string_view) -> " + type +
        " = { str := std::string(" + source + "); "
        "return from_string(cpp2::string_util::replace_all(str, \"" + name + "::\", \"\")); }\n";
    return text;
}

// The enumerator value `value` as the `i64` the generated constructor takes; a
// `u64` value above the `i64` range wraps and converts back. The `i64` minimum
// is a difference, since its magnitude is no `i64` literal.
auto enumerator_argument(const enum_value& value) -> std::string {
    if (!value.negative && value.magnitude > range_of<std::int64_t>().max.magnitude) {
        return "cpp2::unchecked_narrow<i64>(" + to_string(value) + "u)";
    }
    if (value.negative && value.magnitude > range_of<std::int64_t>().max.magnitude) {
        return "(-" + std::to_string(range_of<std::int64_t>().max.magnitude) + " - 1)";
    }
    return to_string(value);
}

}

auto integer_literal(std::string_view text) -> std::optional<std::pair<std::string, int>> {
    if (text.starts_with('-')) text.remove_prefix(1);
    // A suffix is `u` and `l`, `ll` or `z`, in either order and either case.
    const auto strip = [&](std::initializer_list<std::string_view> suffixes) {
        for (const auto suffix : suffixes) {
            if (text.size() > suffix.size() && text.ends_with(suffix)) {
                text.remove_suffix(suffix.size());
                return;
            }
        }
    };
    const auto unsigned_first = text.ends_with('u') || text.ends_with('U');
    strip({"u", "U"});
    strip({"ll", "LL", "l", "L", "z", "Z"});
    if (!unsigned_first) strip({"u", "U"});
    const auto cpp1 = detail::cpp1_number(text);
    text = cpp1;
    auto base = detail::decimal_base;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) base = detail::hexadecimal_base;
    else if (text.size() > 2 && text[0] == '0' && (text[1] == 'b' || text[1] == 'B')) base = detail::binary_base;
    else if (text.size() > 1 && text[0] == '0') base = detail::octal_base;
    text.remove_prefix(base == detail::hexadecimal_base || base == detail::binary_base ? 2
                       : base == detail::octal_base ? 1 : 0);
    auto digits = std::string{};
    for (std::size_t index = 0; index < text.size(); ++index) {
        const auto character = text[index];
        // A digit separator is between two digits.
        if (character == '\'' && !digits.empty() && index + 1 < text.size() &&
            text[index + 1] != '\'') {
            continue;
        }
        const auto digit = detail::hex_digit_value(character);
        if (digit < 0 || digit >= base) return std::nullopt;
        digits += character;
    }
    if (digits.empty()) return std::nullopt;
    return std::pair{std::move(digits), base};
}

auto apply_enum(metafunction_context& context) -> void {
    context.lower(member_generation::initialization);
    auto& program = context.state.program;
    auto& declaration = context.type;
    const auto& experiments = context.state.experiments;
    auto& diagnostics = context.state.diagnostics;
    const auto error = [&](std::string code, source_span span, std::string message) {
        diagnostics.push_back({std::move(code), diagnostic_severity::error, span,
                               std::move(message)});
    };
    const auto flags = has_metafunction(declaration, metafunction_name::flag_enum);
    const auto metaclass = std::string{flags ? metafunction_name::flag_enum : metafunction_name::enum_type};
    // Each enumerator is a constant of the enum's type, and `x: type == v`
    // declares a type alias.
    if (declaration.name == "type") {
        error("enum-named-type", declaration.span,
              "an @" + metaclass + " cannot be named 'type': its enumerators, declared "
              "'name: type == value', would be type aliases");
        return;
    }
    const auto* use = metafunction_use_of(declaration, metaclass);
    auto underlying = std::string{};
    auto known_non_integer = false;
    if (use != nullptr && !use->arguments.empty()) {
        underlying = use->arguments.front().text;
        // A fundamental type is known, and a character type is an integer
        // type, as in Cpp1; a name other than `f32` and `f64`, or a
        // `decltype(x)`, may be one. Any other argument, as a pointer, a
        // `const` type, a function type, `_` or an expression, is none.
        const auto type = argument_type(underlying, declaration, program.grammar);
        static const auto characters = std::set<std::string_view>{
            "wchar_t", "char8_t", "char16_t", "char32_t"};
        known_non_integer = type.kind == type_kind::fundamental
            ? !is_integer_type(type) && !characters.contains(type.text)
            : (type.kind != type_kind::name || type.text == "f32" || type.text == "f64") &&
                  type.kind != type_kind::decltype_of;
        if (known_non_integer) {
            error("enum-underlying-type", use->arguments.front().span,
                  "the underlying type of an @" + metaclass + " must be an integer type, not '" +
                      underlying + "'");
        }
    }
    // Each value must fit the underlying type, or without one the largest
    // default underlying type.
    const auto declared_range = enum_range_of(underlying);
    const auto default_range =
        flags ? range_of<std::uint64_t>() : range_of<std::int64_t>();
    const auto range = declared_range.value_or(default_range);
    const auto range_name = declared_range ? underlying : flags ? "u64" : "i64";
    auto value = std::optional<enum_value>{};
    auto min_value = enum_value{};
    auto max_value = enum_value{};
    auto found_non_numeric = false;
    auto enumerators = std::vector<enumerator>{};
    // The enumerator that has each numeric value; a @flag_enum's `none` is 0.
    auto named_values = std::map<enum_value, std::string>{};
    if (flags) named_values.emplace(enum_value{}, "none");
    const auto first_diagnostic = diagnostics.size();
    std::erase_if(declaration.members, [&](const ir_declaration& member) {
        const auto special = member.special_member != ir_declaration::special_member_kind::none;
        if (special || (member.kind == declaration_kind::function &&
                        member.name == "operator<=>")) {
            member_error(diagnostics, declaration, metaclass, member, "enum-reserved-name",
                         "an enum may not have a user-defined " +
                             (special ? std::string{"operator="} : member.name));
            return false;
        }
        if (!is_instance_object(member)) return false;
        if (!member.generated_by.empty()) {
            combination_error(diagnostics, declaration, metaclass, member);
            return false;
        }
        if (is_base_member(member)) {
            error("enum-base", member.span,
                  "an @" + metaclass + " cannot have a base type, since its value is its only data");
            return false;
        }
        if (member.symbol != invalid_symbol && program.symbols[member.symbol - 1].name == "_") {
            error("enum-anonymous-enumerator", member.span,
                  "an enumerator must have a name, which its value is spelled with");
        }
        if (member.access == access_kind::private_access ||
            member.access == access_kind::protected_access) {
            error("enum-enumerator-access", member.span,
                  "an enumerator cannot be protected or private");
        }
        if (std::any_of(enumerators.begin(), enumerators.end(),
                        [&](const enumerator& other) { return other.name == member.name; })) {
            error("enum-duplicate-enumerator", member.span,
                  "'" + member.name + "' is already an enumerator of " + declaration.name);
        }
        if (!member.type.is_wildcard()) {
            error("enum-enumerator-type", member.span,
                  "an enumerator is declared without a type, since its type is the enum" +
                      (underlying.empty() ? "; an underlying type is the metafunction's "
                                            "argument, as in '@" + metaclass + "<u16>'"
                                          : std::string{}));
        }
        const auto& init = member.body.source();
        if (init.empty() || integer_literal(init)) {
            if (found_non_numeric) {
                error("enum-enumerator-order", member.span,
                      member.name + ": enumerators with non-numeric values must come after all "
                      "default and numeric values");
            }
            const auto next = init.empty() ? next_enum_value(value, flags)
                                           : parse_enum_value(init);
            if (!next || *next < range.min || range.max < *next) {
                error("enum-enumerator-range", member.span,
                      member.name + ": the value is outside the range of " + range_name);
            }
            if (next) {
                value = next;
                // One of the same name, `none` of a @flag_enum included, is
                // reported as that.
                if (const auto [named, added] = named_values.emplace(*next, member.name);
                    !added && named->second != member.name) {
                    error("enum-duplicate-value", member.span,
                          member.name + ": the value " + to_string(*next) + " is already the value of '" +
                              named->second + "'");
                }
            }
            const auto current = value.value_or(enum_value{});
            min_value = std::min(min_value, current);
            max_value = std::max(max_value, current);
            enumerators.push_back({member.name, enumerator_argument(current), member.span});
        }
        else {
            found_non_numeric = true;
            enumerators.push_back({member.name, init, member.span, member.body.position_of(0)});
        }
        return true;
    });
    if (enumerators.empty()) {
        if (diagnostics.size() == first_diagnostic) {
            error("enum-empty", declaration.span,
                  "an enumeration must contain at least one enumerator value");
        }
        return;
    }
    if (flags) enumerators.push_back({"none", "0", std::nullopt});
    if (underlying.empty()) {
        if (found_non_numeric) {
            error("enum-requires-underlying-type", declaration.span,
                  "if you write an enumerator with a non-numeric-literal value, you must "
                  "specify the enumeration's underlying type");
        }
        const auto fits = [&](const enum_range& limits) {
            return limits.min <= min_value && max_value <= limits.max;
        };
        const auto umax = max_value.magnitude > std::numeric_limits<std::uint64_t>::max() / 2
            ? std::numeric_limits<std::uint64_t>::max() : max_value.magnitude * 2;
        underlying = flags
            ? (umax <= std::numeric_limits<std::uint8_t>::max() ? "u8"
               : umax <= std::numeric_limits<std::uint16_t>::max() ? "u16"
               : umax <= std::numeric_limits<std::uint32_t>::max() ? "u32" : "u64")
            : fits(range_of<std::int8_t>()) ? "i8" : fits(range_of<std::int16_t>()) ? "i16" :
                fits(range_of<std::int32_t>()) ? "i32" : "i64";
    }
    if (known_non_integer) return;
    const auto underlying_type =
        argument_type(underlying, declaration, program.grammar);
    const auto first_generated = declaration.members.size();
    add_generated_members(program, declaration,
                          enum_members(declaration.name, template_argument_text(underlying_type),
                                       enumerators, flags),
                          experiments, diagnostics);
    // The enumerators are written where the user declared them, in order, so a
    // clash with a generated name is reported there.
    auto written = enumerators.begin();
    for (auto index = first_generated; index < declaration.members.size(); ++index) {
        auto& member = declaration.members[index];
        if (written == enumerators.end() || !written->span ||
            member.kind != declaration_kind::object || member.name != written->name) {
            continue;
        }
        member.span = *written->span;
        member.alias.move_to(written->value_begin);
        if (member.symbol != invalid_symbol) program.symbols[member.symbol - 1].span = member.span;
        ++written;
    }
    // A `@flag_enum` value may combine flags, so it is not a closed sum type.
    if (!flags) {
        for (const auto& value : enumerators) {
            add_sum_case(declaration, value.name, declaration_kind::object);
        }
    }
    // The special members are Cpp1's defaults, so the type is trivially copyable,
    // and trivial when its default value is zero. `e as U` uses the explicit
    // conversion, which Cpp2 cannot declare.
    add_member(program, declaration, make_defaulted_default_constructor(declaration));
    auto conversion = ir_declaration{};
    conversion.kind = declaration_kind::function;
    conversion.name = "operator " + underlying;
    conversion.scope = declaration_scope::type_scope;
    conversion.access = access_kind::public_access;
    conversion.span = declaration.span;
    conversion.is_generated = true;
    conversion.cpp1_text = "constexpr explicit operator " + render_cpp1_type(underlying_type,
                                                                             nullptr) +
        "() const { return _value; }";
    add_member(program, declaration, std::move(conversion));
}

}
