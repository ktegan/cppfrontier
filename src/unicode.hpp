#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

// UTF-8 text and Unicode code points.
namespace cppfrontier::unicode {

inline constexpr auto byte_order_mark = std::string_view{"\xEF\xBB\xBF"};

inline constexpr auto max_code_point = std::uint32_t{0x10FFFF};
inline constexpr auto replacement_character = std::uint32_t{0xFFFD};
// UTF-16 writes a code point from this one as a high and a low surrogate.
inline constexpr auto first_supplementary = std::uint32_t{0x10000};
inline constexpr auto first_high_surrogate = std::uint32_t{0xD800};
inline constexpr auto first_low_surrogate = std::uint32_t{0xDC00};
inline constexpr auto after_surrogates = std::uint32_t{0xE000};
inline constexpr auto surrogate_payload_bits = 10;

inline constexpr auto first_printable = std::uint32_t{0x20};
inline constexpr auto delete_character = std::uint32_t{0x7F};
// The first code point that UTF-8 writes in two, and in three, bytes; it
// writes one from `first_supplementary` in four.
inline constexpr auto first_non_ascii = std::uint32_t{0x80};
inline constexpr auto first_three_byte = std::uint32_t{0x800};

// A byte after a sequence's first is `continuation_mark` and six bits.
inline constexpr auto continuation_mask = std::uint32_t{0xC0};
inline constexpr auto continuation_mark = std::uint32_t{0x80};
inline constexpr auto payload_mask = std::uint32_t{0x3F};
inline constexpr auto payload_bits = 6;
// The first byte of a sequence of two, three or four bytes, less its bits.
inline constexpr auto two_byte_lead = std::uint32_t{0xC0};
inline constexpr auto three_byte_lead = std::uint32_t{0xE0};
inline constexpr auto four_byte_lead = std::uint32_t{0xF0};
inline constexpr auto after_leads = std::uint32_t{0xF8};
// `0xC0` and `0xC1` would lead a code point that one byte writes.
inline constexpr auto first_valid_lead = std::uint32_t{0xC2};

constexpr auto is_surrogate(std::uint32_t code_point) -> bool {
    return code_point >= first_high_surrogate && code_point < after_surrogates;
}
constexpr auto is_high_surrogate(std::uint32_t code_point) -> bool {
    return code_point >= first_high_surrogate && code_point < first_low_surrogate;
}
constexpr auto is_low_surrogate(std::uint32_t code_point) -> bool {
    return code_point >= first_low_surrogate && code_point < after_surrogates;
}
constexpr auto from_surrogates(std::uint32_t high, std::uint32_t low) -> std::uint32_t {
    return first_supplementary + ((high - first_high_surrogate) << surrogate_payload_bits) + (low - first_low_surrogate);
}
constexpr auto is_code_point(std::uint32_t value) -> bool { return value <= max_code_point && !is_surrogate(value); }
constexpr auto is_ascii(char value) -> bool { return static_cast<unsigned char>(value) < first_non_ascii; }
constexpr auto is_control(unsigned char value) -> bool { return value < first_printable || value == delete_character; }
constexpr auto is_continuation(char value) -> bool {
    return (static_cast<unsigned char>(value) & continuation_mask) == continuation_mark;
}

// The bytes of the sequence that the byte `lead` begins, or 0 if it begins none.
constexpr auto sequence_length(unsigned char lead) -> std::size_t {
    return lead < first_non_ascii ? 1 : lead < two_byte_lead ? 0 : lead < three_byte_lead ? 2
        : lead < four_byte_lead ? 3 : lead < after_leads ? 4 : 0;
}

// The end of the character at `at` of `text`: after its first byte and the
// continuation bytes that follow it.
constexpr auto character_end(std::string_view text, std::size_t at) -> std::size_t {
    ++at;
    while (at < text.size() && is_continuation(text[at])) ++at;
    return at;
}

struct character final {
    std::uint32_t code_point = 0;
    // 0 where the text begins with no valid sequence.
    std::size_t length = 0;
};

// The character that begins `text`, which is not empty.
constexpr auto first_character(std::string_view text) -> character {
    const auto lead = static_cast<unsigned char>(text.front());
    const auto length = sequence_length(lead);
    if (length == 0 || length > text.size()) return {};
    if (length == 1) return {lead, length};
    auto code_point = std::uint32_t{lead} & (delete_character >> length);
    for (const auto next : text.substr(1, length - 1)) {
        if (!is_continuation(next)) return {};
        code_point = (code_point << payload_bits) | (static_cast<unsigned char>(next) & payload_mask);
    }
    const auto least = length == 2 ? first_non_ascii : length == 3 ? first_three_byte : first_supplementary;
    if (code_point < least || !is_code_point(code_point)) return {};
    return {code_point, length};
}

// Appends `code_point` in UTF-8.
inline auto append(std::string& output, std::uint32_t code_point) -> void {
    const auto lead = [&](std::uint32_t mark, int continuations) {
        output += static_cast<char>(mark | (code_point >> (continuations * payload_bits)));
        while (continuations-- > 0) {
            output += static_cast<char>(continuation_mark | ((code_point >> (continuations * payload_bits)) & payload_mask));
        }
    };
    if (code_point < first_non_ascii) lead(0, 0);
    else if (code_point < first_three_byte) lead(two_byte_lead, 1);
    else if (code_point < first_supplementary) lead(three_byte_lead, 2);
    else lead(four_byte_lead, 3);
}

}
