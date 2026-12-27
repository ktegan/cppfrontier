#include "interpolation.hpp"

#include <cppfrontier/token.hpp>

#include <algorithm>
#include <numeric>

#include "cpp1_text.hpp"
#include "source_nodes.hpp"

namespace cppfrontier {

auto unescape_interpolation(std::string_view literal, std::size_t begin, std::size_t end)
    -> std::string {
    auto chunk = std::string{};
    detail::read_interpolation(literal, begin, end, false, [&](char value, std::size_t, bool) {
        chunk += value;
        return false;
    });
    return chunk;
}

auto read_interpolations(std::string_view literal) -> std::vector<interpolation> {
    auto result = std::vector<interpolation>{};
    const auto raw = literal.starts_with(detail::raw_interpolated_prefix);
    for (const auto& [open, close] : detail::scan_interpolations(literal).parts) {
        const auto text = raw ? std::string{literal.substr(open + 1, close - open - 1)}
                              : unescape_interpolation(literal, open + 1, close);
        const auto [expression, format] = detail::split_interpolation(text);
        result.push_back({std::string{expression},
                          format ? std::optional<std::string>{*format} : std::nullopt});
    }
    return result;
}

auto interpolated_expressions(std::string_view literal) -> std::vector<std::string> {
    auto result = std::vector<std::string>{};
    for (auto& part : read_interpolations(literal)) result.push_back(std::move(part.expression));
    return result;
}

namespace {

// `parsed`, an interpolation of a literal whose captures `x$` are written as
// their names, located where `place`, the interpolation as written, is: each
// capture's name stands for the capture. Unlocated when they differ otherwise.
auto located_captures(expression_text parsed, const expression_text& place) -> expression_text {
    const auto spelled = [](const expression_token& value) -> const std::string& {
        return value.spelling.empty() ? value.text : value.spelling;
    };
    auto rewritten = std::vector<rewritten_token>{};
    // The columns the names make the text shorter by, on the line it reads.
    auto shift = std::int64_t{0};
    auto shift_line = std::uint32_t{0};
    auto at = std::size_t{0};
    for (auto index = std::size_t{0}; index < parsed.tokens.size(); ++index, ++at) {
        if (!place.begin || at >= place.tokens.size()) return parsed;
        auto& value = parsed.tokens[index];
        const auto& first = place.tokens[at];
        if (first.line != shift_line) {
            shift = 0;
            shift_line = first.line;
        }
        value.line = first.line;
        value.column = static_cast<std::uint32_t>(first.column - shift);
        if (value.text == first.text) continue;
        auto last = at;
        while (last < place.tokens.size() && !place.tokens[last].text.ends_with('$')) ++last;
        if (value.kind != expression_token_kind::identifier || last == place.tokens.size() ||
            place.tokens[last].line != first.line) {
            return parsed;
        }
        const auto begin = place.position_of(at);
        auto end = place.position_of(last);
        if (!begin || !end) return parsed;
        end->column += static_cast<std::uint32_t>(spelled(place.tokens[last]).size());
        auto written = std::string{};
        for (auto part = at; part <= last; ++part) {
            written += (part == at ? "" : place.tokens[part].leading) + spelled(place.tokens[part]);
        }
        shift += static_cast<std::int64_t>(end->column - begin->column) -
            static_cast<std::int64_t>(value.text.size());
        rewritten.push_back({index, {*begin, *end}, std::move(written)});
        at = last;
    }
    if (at != place.tokens.size()) return parsed;
    parsed.begin = place.begin;
    parsed.rewritten = std::move(rewritten);
    return parsed;
}

}

auto interpolated_texts(const expression_text& text, std::size_t token)
    -> std::vector<expression_text> {
    // A literal written otherwise, whose interpolations name captures.
    if (const auto* rewritten = text.rewritten_at(token)) {
        auto written = expression_text{.grammar = text.grammar};
        written.tokens.push_back(text.tokens[token]);
        auto& literal = written.tokens.back();
        literal.text = rewritten->written;
        literal.spelling.clear();
        literal.leading.clear();
        literal.line = 0;
        literal.column = 0;
        written.begin = rewritten->span.begin;
        const auto places = interpolated_texts(written, 0);
        auto result = std::vector<expression_text>{};
        for (const auto& expression : interpolated_expressions(text.tokens[token].text)) {
            auto parsed = parse_expression_text(expression, text.grammar);
            const auto ordinal = result.size();
            result.push_back(ordinal < places.size() ? located_captures(std::move(parsed), places[ordinal])
                                                     : std::move(parsed));
        }
        return result;
    }
    const auto& value = text.tokens[token];
    const auto& literal = value.text;
    const auto begin = text.position_of(token);
    auto result = std::vector<expression_text>{};
    const auto parts = detail::scan_interpolations(literal).parts;
    const auto expressions = interpolated_expressions(literal);
    // A literal in an interpolation is written with a backslash before each
    // character that an enclosing literal escapes, once for each such literal:
    // `written_at` maps each offset of `literal` to where it is written.
    const auto& written = value.spelling.empty() ? literal : value.spelling;
    auto written_at = std::vector<std::size_t>(written.size() + 1);
    std::iota(written_at.begin(), written_at.end(), std::size_t{0});
    for (auto spelled = written; spelled.size() > literal.size();) {
        auto unescaped = std::string{};
        auto at = std::vector<std::size_t>{};
        for (auto index = std::size_t{0}; index < spelled.size(); ++index) {
            if (spelled[index] == '\\' && index + 1 < spelled.size()) ++index;
            unescaped += spelled[index];
            at.push_back(written_at[index]);
        }
        at.push_back(written.size());
        if (unescaped.size() == spelled.size()) break;
        spelled = std::move(unescaped);
        written_at = std::move(at);
    }
    // The source position of offset `offset` of `literal`, read in order.
    auto position = begin.value_or(source_position{});
    auto read = std::size_t{0};
    const auto position_at = [&](std::size_t offset) {
        const auto to = written_at[std::min(offset, written_at.size() - 1)];
        for (; read < to; ++read) {
            if (written[read] == '\n') position = {position.line + 1, 1};
            else ++position.column;
        }
        return position;
    };
    const auto raw = literal.starts_with(detail::raw_interpolated_prefix);
    for (auto ordinal = std::size_t{0}; ordinal < parts.size(); ++ordinal) {
        auto& parsed = result.emplace_back(parse_expression_text(expressions[ordinal], text.grammar));
        if (!begin) continue;
        const auto [open, close] = parts[ordinal];
        const auto start = position_at(open + 1);
        parsed.begin = start;
        // Each token begins where its first character is written, and a
        // string literal written otherwise than its text keeps that spelling.
        auto origin = std::vector<std::size_t>{};
        detail::read_interpolation(literal, open + 1, close, raw,
            [&](char, std::size_t offset, bool) {
                origin.push_back(offset);
                return false;
            });
        origin.push_back(close);
        auto offset = std::size_t{0};
        for (auto& part : parsed.tokens) {
            offset += part.leading.size();
            const auto at = position_at(origin[std::min(offset, origin.size() - 1)]);
            part.line = at.line - start.line;
            part.column = part.line == 0 ? at.column - start.column : at.column - 1;
            const auto from = read;
            offset += (part.spelling.empty() ? part.text : part.spelling).size();
            position_at(origin[std::min(offset, origin.size() - 1)]);
            if (part.kind == expression_token_kind::string && part.spelling.empty() &&
                written.compare(from, read - from, part.text) != 0) {
                part.spelling = written.substr(from, read - from);
            }
        }
    }
    return result;
}

auto interpolated_offset(std::string_view literal, std::size_t ordinal, std::size_t offset)
    -> std::size_t {
    const auto [open, close] = detail::scan_interpolations(literal).parts.at(ordinal);
    if (literal.starts_with(detail::raw_interpolated_prefix)) return open + 1 + offset;
    auto read = std::size_t{0};
    const auto at = detail::read_interpolation(literal, open + 1, close, false,
        [&](char, std::size_t, bool) { return read++ == offset; });
    return at == std::string_view::npos ? close : at;
}

auto interpolated_token_offset(std::string_view literal, std::size_t ordinal,
                               const expression_text& parsed, std::size_t token,
                               std::size_t extra) -> std::size_t {
    auto at = extra;
    for (auto index = std::size_t{0}; index <= token && index < parsed.tokens.size(); ++index) {
        const auto& value = parsed.tokens[index];
        at += value.leading.size();
        if (index < token) at += (value.spelling.empty() ? value.text : value.spelling).size();
    }
    return interpolated_offset(literal, ordinal, at);
}

auto interpolated_path_offset(std::string_view literal, std::span<const std::size_t> path)
    -> std::optional<std::pair<std::size_t, std::size_t>> {
    if (path.size() < 2) return std::nullopt;
    const auto nested = interpolated_expressions(literal);
    if (path[0] >= nested.size()) return std::nullopt;
    const auto parsed = expression_text{.tokens = expression_tokens(nested[path[0]])};
    if (path[1] >= parsed.tokens.size()) return std::nullopt;
    const auto& value = parsed.tokens[path[1]];
    auto inner = std::pair{std::size_t{0}, value.text.size()};
    if (path.size() > 2) {
        const auto found = interpolated_path_offset(value.text, path.subspan(2));
        if (!found) return std::nullopt;
        inner = *found;
    }
    return std::pair{interpolated_token_offset(literal, path[0], parsed, path[1], inner.first),
                     inner.second};
}

}
