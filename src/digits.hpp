#pragma once

#include <cstddef>
#include <string>
#include <string_view>

// Numbers written in digits.
namespace cppfrontier::detail {

inline constexpr auto binary_base = 2;
inline constexpr auto octal_base = 8;
inline constexpr auto decimal_base = 10;
inline constexpr auto hexadecimal_base = 16;

inline constexpr auto lower_hex_digits = std::string_view{"0123456789abcdef"};
inline constexpr auto upper_hex_digits = std::string_view{"0123456789ABCDEF"};
inline constexpr auto bits_per_hex_digit = 4;
inline constexpr auto hex_digit_mask = 0xFu;

// An octal escape sequence `\ooo` has at most three digits.
inline constexpr auto max_octal_escape_digits = std::size_t{3};
// The digits of the universal character name `\uXXXX` or `\UXXXXXXXX`.
constexpr auto universal_name_digits(char kind) -> std::size_t { return kind == 'u' ? 4 : 8; }

constexpr auto is_octal_digit(char value) -> bool { return value >= '0' && value <= '7'; }

// The value of the hexadecimal digit `value`, or -1 for another character.
constexpr auto hex_digit_value(char value) -> int {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + decimal_base;
    if (value >= 'A' && value <= 'F') return value - 'A' + decimal_base;
    return -1;
}

// The two hexadecimal digits of `byte`.
inline auto hex_byte(unsigned char byte, std::string_view digits) -> std::string {
    return {digits[byte >> bits_per_hex_digit], digits[byte & hex_digit_mask]};
}

}
