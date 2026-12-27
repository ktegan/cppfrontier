#include "source_words.hpp"
#include "../name_spelling.hpp"
#include "../unicode.hpp"

#include <algorithm>
#include <cctype>
#include <optional>

namespace cppfrontier::lsp {

auto split_lines(std::string_view text) -> std::vector<std::string> {
    auto lines = std::vector<std::string>{};
    for (;;) {
        const auto newline = text.find_first_of("\r\n");
        lines.emplace_back(text.substr(0, newline));
        if (newline == std::string_view::npos) break;
        text.remove_prefix(newline + (text.substr(newline).starts_with("\r\n") ? 2 : 1));
    }
    return lines;
}

auto header_lines_of(std::string_view text) -> std::vector<std::string> {
    auto lines = split_lines(text);
    drop_prefix(lines.front(), unicode::byte_order_mark);
    return lines;
}

auto line_at(const std::vector<std::string>& lines, std::uint32_t number) -> std::string_view {
    return number >= 1 && number <= lines.size() ? std::string_view{lines[number - 1]} : std::string_view{};
}

auto word_character(char value) -> bool {
    return std::isalnum(static_cast<unsigned char>(value)) != 0 || value == '_';
}

auto word_columns(std::string_view line, std::string_view name) -> std::vector<std::uint32_t> {
    auto result = std::vector<std::uint32_t>{};
    for (auto at = line.find(name); !name.empty() && at != std::string_view::npos; at = line.find(name, at + 1)) {
        const auto end = at + name.size();
        if ((at == 0 || !word_character(line[at - 1])) && (end == line.size() || !word_character(line[end]))) {
            result.push_back(static_cast<std::uint32_t>(at + 1));
        }
    }
    return result;
}

auto word_at(std::string_view line, std::uint32_t column) -> std::string_view {
    auto end = std::size_t{column == 0 ? 0 : column - 1};
    const auto begin = std::min(end, line.size());
    while (end < line.size() && word_character(line[end])) ++end;
    return line.substr(begin, end - begin);
}

auto spelled(const std::vector<std::string>& lines, source_span span, std::string_view name, bool last)
    -> source_span {
    const auto line = line_at(lines, span.begin.line);
    const auto end = span.end.line == span.begin.line ? span.end.column : static_cast<std::uint32_t>(line.size() + 1);
    auto found = std::optional<std::uint32_t>{};
    for (const auto column : word_columns(line, name)) {
        if (column < span.begin.column || column + name.size() > end) continue;
        found = column;
        if (!last) break;
    }
    if (!found) return span;
    return {{span.begin.line, *found}, {span.begin.line, *found + static_cast<std::uint32_t>(name.size())}};
}

auto name_place(const std::vector<std::string>& lines, source_position at, std::string_view name) -> source_position {
    const auto line = line_at(lines, at.line);
    if (word_at(line, at.column) == name) return at;
    const auto columns = word_columns(line, name);
    const auto after = std::ranges::find_if(columns, [&](std::uint32_t column) { return column > at.column; });
    return after != columns.end() ? source_position{at.line, *after} : at;
}

auto unqualified(std::string_view name) -> std::string {
    auto depth = 0;
    auto start = std::size_t{0};
    auto end = name.size();
    for (auto at = std::size_t{0}; at < name.size(); ++at) {
        if (name[at] == '<') {
            if (depth++ == 0 && at > start) end = at;
        }
        else if (name[at] == '>') --depth;
        else if (depth == 0 && name.compare(at, 2, "::") == 0) {
            start = at + 2;
            end = name.size();
            ++at;
        }
    }
    return std::string{name.substr(start, end - start)};
}

auto cpp1_use(std::string_view line, std::size_t at) -> word_use {
    auto code = line;
    code.remove_prefix(std::min(code.find_first_not_of(" \t"), code.size()));
    if (code.starts_with('#')) {
        code.remove_prefix(1);
        code.remove_prefix(std::min(code.find_first_not_of(" \t"), code.size()));
        if (code.starts_with("include") || code.starts_with("pragma") || code.starts_with("import")) {
            return word_use::text;
        }
    }
    if (code.starts_with("import ") || code.starts_with("export import ")) return word_use::text;
    auto quote = '\0';
    for (auto index = std::size_t{0}; index < at; ++index) {
        if (quote != '\0') {
            if (line[index] == '\\') ++index;
            else if (line[index] == quote) quote = '\0';
        }
        else if (line[index] == '"' || line[index] == '\'') quote = line[index];
        else if (line.substr(index, 2) == "//") return word_use::text;
    }
    return quote != '\0' ? word_use::text : word_use::cpp1;
}

}
