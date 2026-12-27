#include "lowering_detail.hpp"
#include "cpp1_text.hpp"
#include "source_nodes.hpp"
#include <cppfrontier/include_policy.hpp>

#include <algorithm>
#include <utility>

namespace cppfrontier::lowering_detail {

output_builder::output_builder(std::string source_path) : source_path_{std::move(source_path)} {}

auto output_builder::has_include(const std::string& header) const -> bool {
    return includes_.contains(header);
}

auto output_builder::add_include(const std::string& header) -> void {
    if (!includes_.insert(header).second) return;
    output_ += "#include " + header + "\n";
}

auto cpp1_include_line(const source_text& source, std::size_t index, std::string_view text)
    -> std::string {
    // The directive's first line, sought only from a line that may hold the name.
    auto first = index;
    if (continues_line(source, index)) {
        if (text.find(header_extension) == std::string_view::npos) return std::string{text};
        while (first > 0 && continues_line(source, first)) --first;
    }
    if (source.lines()[first].category != source_category::preprocessor) return std::string{text};
    const auto [header, line] = include_directive(source, first);
    const auto at = text.find(header);
    if (line != index || !is_h2_header(header) || at == std::string_view::npos) {
        return std::string{text};
    }
    return std::string{text.substr(0, at)} + header.substr(0, header.size() - 2) + header.back() +
        std::string{text.substr(at + header.size())};
}

auto output_builder::add_line(std::uint32_t line_number, line_text text,
                              std::uint32_t end_line) -> void {
    output_.begin_line(line_number, std::max(line_number, end_line));
    last_line_ = output_.pieces().size() - 1;
    tags_.claim(text);
    output_.append(std::move(text));
    output_ += "\n";
}

auto output_builder::add_verbatim_line(std::uint32_t line_number, std::string_view text) -> void {
    output_.append(tagged_text(std::string{text}, cpp1_line_node(line_number, text.size()),
                               piece_role::cpp1));
    output_ += "\n";
    if (last_line_ != 0) {
        auto& end = output_.pieces()[last_line_].end;
        end = std::max(end, line_number);
    }
}

auto output_builder::add_raw(line_text text) -> void {
    tags_.claim(text);
    output_.append(std::move(text));
}

auto output_builder::take() -> line_text {
    return std::move(output_);
}

namespace {

// `text` with each line of code past the last source line of its declaration,
// such as the `}` of a function whose statements lower to several lines, in a
// piece on that last line. No such piece begins in parentheses opened in the
// piece before it, where its `#line` could be in a macro argument; no piece of
// `text` begins in one.
auto within_declarations(const line_text& text) -> line_text {
    auto result = line_text{};
    auto runs = std::vector<line_text::copied_run>{};
    // The source line of the next output line, the declaration's last, and
    // the last that the piece's lines may have, or 0.
    auto line = std::uint32_t{0};
    auto last = std::uint32_t{0};
    auto limit = std::uint32_t{0};
    auto parentheses = std::size_t{0};
    for (std::size_t index = 0; index < text.pieces().size(); ++index) {
        const auto& piece = text.pieces()[index];
        const auto& source = piece.text;
        if (piece.line != 0) {
            result.begin_line(piece.line, piece.end);
            line = piece.line;
            parentheses = 0;
        }
        if (piece.end != 0) last = piece.end;
        limit = std::max(last, piece.line);
        auto copied = std::size_t{0};
        const auto copy_to = [&](std::size_t end) {
            if (copied == end) return;
            runs.push_back({{index, copied}, end - copied, result.end_position()});
            result += std::string_view{source}.substr(copied, end - copied);
            copied = end;
        };
        for (std::size_t position = 0; position < source.size();) {
            if (limit != 0 && line > limit && parentheses == 0 && position > 0 && source[position - 1] == '\n') {
                const auto code = std::string_view{source}.substr(
                    std::min(source.find_first_not_of(" \t", position), source.size()));
                if (!code.empty() && code.front() != '\n' && code.front() != '#' && !code.starts_with("//")) {
                    copy_to(position);
                    result.begin_line(limit);
                    line = limit;
                }
            }
            const auto end = std::max(detail::lexeme_at(source, position).end, position + 1);
            if (source[position] == '(' && !std::string_view{source}.substr(0, position).ends_with("decltype")) {
                ++parentheses;
            }
            else if (source[position] == ')' && parentheses > 0) --parentheses;
            line += static_cast<std::uint32_t>(std::count(source.begin() + static_cast<std::ptrdiff_t>(position),
                                                          source.begin() + static_cast<std::ptrdiff_t>(end), '\n'));
            position = end;
        }
        copy_to(source.size());
    }
    result.add_marks(text, runs);
    return result;
}

}

auto output_builder::finish(const line_text& written, bool line_directives) const -> lowered_file {
    const auto text = within_declarations(written);
    // The path as a string literal, as `\\` and `"` may appear in it.
    auto file = std::string{" \""};
    for (const auto character : source_path_.empty() ? default_source_name : std::string_view{source_path_}) {
        if (character == '\\' || character == '"') file += '\\';
        file += character;
    }
    file += '"';
    auto result = lowered_file{};
    // The source line of the next piece, to omit a directive without the file
    // name where the line it names is already next.
    auto line = std::uint32_t{0};
    for (const auto& piece : text.pieces()) {
        const auto begin = result.text.size();
        if (piece.line != 0) {
            const auto needed = piece.end != 0 || piece.line != line;
            if (line_directives && needed) {
                result.text += "#line " + std::to_string(piece.line) +
                    (piece.end != 0 ? file : std::string{}) + "\n";
            }
            line = piece.line;
        }
        result.lines.push_back({static_cast<std::uint32_t>(result.text.size()),
                                static_cast<std::uint32_t>(result.text.size() - begin),
                                piece.line, piece.end});
        result.text += piece.text;
        // A line break ends a line, as does the end of the text after the last.
        if (line != 0) {
            line += static_cast<std::uint32_t>(std::ranges::count(piece.text, '\n')) +
                (piece.text.empty() || piece.text.ends_with('\n') ? 0 : 1);
        }
    }
    // The tags, properly nested: one that crosses another, repeats it, or
    // whose node is not inside the declaration around it is dropped (a
    // statement's span is its first token).
    auto tags = std::vector<text_tag>{};
    for (const auto& mark : text.marks()) {
        const auto offset = [&](const line_text::position& at) {
            const auto& piece = text.pieces()[at.piece];
            return static_cast<std::uint32_t>(result.lines[at.piece].offset +
                                              std::min(at.offset, piece.text.size()));
        };
        auto tag = mark.tag;
        tag.begin = offset(mark.begin);
        tag.end = offset(mark.end);
        if (tag.begin < tag.end) tags.push_back(tag);
    }
    std::stable_sort(tags.begin(), tags.end(), encloses_first);
    auto open = std::vector<const text_tag*>{};
    for (const auto& tag : tags) {
        while (!open.empty() && open.back()->end <= tag.begin) open.pop_back();
        if (!open.empty()) {
            const auto& around = *open.back();
            if (tag.end > around.end ||
                (tag.begin == around.begin && tag.end == around.end && tag.node == around.node)) {
                continue;
            }
            const auto declaration = std::find_if(open.rbegin(), open.rend(), [](const text_tag* value) {
                return value->node.kind == node_kind::declaration;
            });
            if (declaration != open.rend() && tag.node.file == (*declaration)->node.file &&
                (tag.node.span.begin < (*declaration)->node.span.begin ||
                 (*declaration)->node.span.end < tag.node.span.end)) {
                continue;
            }
        }
        open.push_back(&tag);
        result.map.push_back({tag.begin, tag.end, tag.node, tag.role, tag.note});
    }
    return result;
}

}
