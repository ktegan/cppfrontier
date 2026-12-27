#pragma once

// What a name of a file refers to.

#include <cppfrontier/language_server.hpp>
#include <cppfrontier/translator.hpp>

#include "fact_entries.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cppfrontier::lsp {

// A `file:` URI of the absolute `path`, with the bytes other than letters,
// digits, `/` and `-._~` percent-encoded.
[[nodiscard]] auto file_uri(std::string_view path) -> std::string;

// Names of a file, each with its definition; none for one that defines itself.
using definitions = std::vector<std::pair<source_span, std::optional<definition_response>>>;

// What the translator's name table finds that its references do not give: a
// name that an inspect alternative or a for-comprehension binds, which has no
// symbol. Such a name defines itself.
[[nodiscard]] auto bound_definitions(const translation_result& translated, const std::string& source) -> definitions;

// The text of the header at a canonical path, if there is one.
using header_reader = std::function<std::optional<std::string>(const std::string& path)>;

// What the name at `position` of a file refers to: the file's `bound`
// definitions, then what Clang found, then the translator's name lookup.
// A path is empty for the file itself.
[[nodiscard]] auto definition(const std::vector<std::string>& lines, const ir_program& program,
                              const definitions& bound, const std::vector<fact_entry>& facts,
                              source_position position, const header_reader& header_text) -> definition_response;

// The declaration of `id` among `declarations` and their members, or null.
[[nodiscard]] auto find_declaration(const std::vector<ir_declaration>& declarations, symbol_id id)
    -> const ir_declaration*;

}
