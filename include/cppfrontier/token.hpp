#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <cppfrontier/source.hpp>

namespace cppfrontier {

enum class token_kind : std::uint8_t {
    identifier,
    keyword,
    pointer_dereference,
    pointer_suffix,
    integer_literal,
    string_literal,
    character_literal,
    punctuation,
    end_of_file,
};

struct token final {
    token_kind kind = token_kind::end_of_file;
    std::string text;
    source_span span;
    bool escaped_identifier = false;
};

using token_list = std::vector<token>;

[[nodiscard]] auto is_cpp2_keyword(std::string_view value) noexcept -> bool;
// The words the lexer reads as Cpp2 keywords.
[[nodiscard]] auto cpp2_keywords() -> std::vector<std::string_view>;
[[nodiscard]] auto is_contextual_name(const token& value) noexcept -> bool;
[[nodiscard]] auto is_cpp2_name(const token& value) noexcept -> bool;
[[nodiscard]] auto is_declaration_name(const token& value) noexcept -> bool;
[[nodiscard]] auto is_type_name(const token& value) noexcept -> bool;
[[nodiscard]] auto is_cpp1_reserved_name(std::string_view value) noexcept -> bool;
[[nodiscard]] auto is_escapable_cpp1_name(std::string_view value) noexcept -> bool;
// Whether the unqualified `name` is an operator function's, `operator+`, unlike
// `operator_name`, `operators` and `operator new`.
[[nodiscard]] auto is_operator_name(std::string_view name) noexcept -> bool;
[[nodiscard]] auto cpp1_identifier(std::string_view value) -> std::string;
// `text` with each escaped name, also in a qualified name, spelled as the
// name, unless it is a Cpp1 keyword, which keeps the escape that gives its
// Cpp1 spelling: `geo::__identifier__Shape` is `geo::Shape`.
[[nodiscard]] auto unescaped_names(std::string text) -> std::string;
// The Cpp1 name of an object named `_` declared at `position`, unique by its
// position, as upstream.
[[nodiscard]] auto anonymous_object_name(source_position position) -> std::string;
// A hash of `path` as written and of the file's `text`, as eight lowercase
// hexadecimal digits.
[[nodiscard]] auto file_hash(std::string_view path, std::string_view text) -> std::string;
// The file name of `path` with each character other than a letter or digit as
// `_`, and its `file_hash`, which names
// that file's declarations that must differ from those of other files:
// `main_cpp2_1b2c3d4e` for `src/main.cpp2`, which differs from that of
// `test/main.cpp2`, and from that of another `main.cpp2` given by that path in
// another directory.
[[nodiscard]] auto file_name_tag(std::string_view path, std::string_view text) -> std::string;
}
