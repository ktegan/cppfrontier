#include "line_marks.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <ranges>
#include <utility>
#include <vector>

#include "cpp1_text.hpp"

namespace cppfrontier {

using lowering_detail::line_text;

namespace {

// The spelling of each kind; those that `lines` follow end in `_`.
constexpr auto mark_names = std::array<std::string_view, 5>{
    "__cpp2_line_back_", "__cpp2_line_ahead_", "__cpp2_line_copy_", "__cpp2_line_resume",
    "__cpp2_macro_lambda"};

constexpr auto name_of(line_mark_kind kind) -> std::string_view {
    return mark_names[static_cast<std::size_t>(kind)];
}

constexpr auto has_lines(line_mark_kind kind) -> bool { return name_of(kind).ends_with('_'); }

struct line_mark_value final {
    line_mark_kind kind{};
    std::uint32_t lines = 0;
};

// The mark that the identifier `name` is, if any.
auto line_mark_of(std::string_view name) -> std::optional<line_mark_value> {
    for (auto index = std::size_t{0}; index < mark_names.size(); ++index) {
        const auto kind = static_cast<line_mark_kind>(index);
        if (has_lines(kind) ? !name.starts_with(name_of(kind)) : name != name_of(kind)) continue;
        auto result = line_mark_value{kind};
        if (has_lines(kind)) {
            std::from_chars(name.data() + name_of(kind).size(), name.data() + name.size(), result.lines);
        }
        return result;
    }
    return std::nullopt;
}

// The end of the identifier that begins at `position` of `text`; `position` if none does.
auto identifier_end(std::string_view text, std::size_t position) -> std::size_t {
    if (std::isalpha(static_cast<unsigned char>(text[position])) == 0 && text[position] != '_') {
        return position;
    }
    auto end = position + 1;
    while (end < text.size() && detail::is_identifier_continue(text[end])) ++end;
    return end;
}

auto line_breaks_in(std::string_view text) -> std::uint32_t {
    return static_cast<std::uint32_t>(std::ranges::count(text, '\n'));
}

}

auto line_mark_text(line_mark_kind kind, std::uint32_t lines) -> std::string {
    return std::string{name_of(kind)} + (has_lines(kind) ? std::to_string(lines) : "");
}

auto on_copied_line(std::uint32_t line, std::string text) -> std::string {
    if (line == 0 || text.empty()) return text;
    return " " + line_mark_text(line_mark_kind::copy, line) + " " + text + " " +
        line_mark_text(line_mark_kind::resume) + " ";
}

auto on_one_line(std::string_view marked) -> std::string {
    auto back = std::ptrdiff_t{0};
    const auto text = without_line_marks(marked, back);
    auto result = std::string{};
    for (auto position = std::size_t{0}; position < text.size();) {
        const auto found = detail::lexeme_at(text, position);
        auto end = std::max(found.end, position + 1);
        if (found.kind == detail::lexeme_kind::line_comment ||
            found.kind == detail::lexeme_kind::block_comment || text[position] == '\n') {
            if (text[position] == '\n') end = std::min(text.find_first_not_of(" \t", end), text.size());
            result += ' ';
        }
        else {
            result.append(text, position, end - position);
        }
        position = end;
    }
    return result;
}

auto lines_back(std::ptrdiff_t lines) -> std::string {
    return lines <= 0 ? std::string{}
                      : " " + line_mark_text(line_mark_kind::back, static_cast<std::uint32_t>(lines)) + " ";
}

auto lines_back(std::string_view copy) -> std::string {
    return lines_back(std::ranges::count(copy, '\n'));
}

auto lines_ahead(std::ptrdiff_t lines) -> std::string {
    return lines <= 0 ? std::string{}
                      : " " + line_mark_text(line_mark_kind::ahead, static_cast<std::uint32_t>(lines));
}

auto has_line_moves(std::string_view text) -> bool {
    return text.find(name_of(line_mark_kind::back)) != std::string_view::npos ||
        text.find(name_of(line_mark_kind::ahead)) != std::string_view::npos;
}

auto without_line_marks(std::string_view text, std::ptrdiff_t& back) -> std::string {
    auto result = std::string{};
    for (auto position = std::size_t{0}; position < text.size();) {
        auto end = std::max(detail::lexeme_at(text, position).end, position + 1);
        const auto begins_name = position == 0 || !detail::is_identifier_continue(text[position - 1]);
        const auto name_end = begins_name ? identifier_end(text, position) : position;
        const auto mark = line_mark_of(text.substr(position, name_end - position));
        if (!mark || mark->kind == line_mark_kind::macro_lambda) {
            result.append(text, position, end - position);
            position = end;
            continue;
        }
        const auto moves = mark->kind == line_mark_kind::back || mark->kind == line_mark_kind::ahead;
        if (moves) {
            const auto lines = static_cast<std::ptrdiff_t>(mark->lines);
            back += mark->kind == line_mark_kind::back ? lines : -lines;
        }
        end = name_end;
        // The space that separates the mark, or for a copy's mark the
        // spaces on each side.
        const auto popped = result.ends_with(' ');
        if (popped) result.pop_back();
        if ((!moves || !popped) && end < text.size() && text[end] == ' ') ++end;
        position = end;
    }
    return result;
}

namespace {

// The substitution of one text; see `substitute_lambdas`.
class lambda_substitution final {
public:
    // `text` begins on source line `line`, or 0 if unknown.
    lambda_substitution(const line_text& text, const lambda_renderer& render, std::uint32_t line)
        : text_{text}, render_{render}, known_{line != 0}, actual_{line}, expected_{line} {}

    auto run() -> line_text {
        for (piece_ = 0; piece_ < text_.pieces().size(); ++piece_) {
            const auto& piece = text_.pieces()[piece_];
            source_ = piece.text;
            position_ = 0;
            if (piece.line != 0) begin_piece(piece);
            while (position_ < source_.size()) step();
        }
        result_.add_marks(text_, runs_);
        return std::move(result_);
    }

private:
    auto begin_piece(const line_text::piece& piece) -> void {
        result_.begin_line(piece.line, piece.end);
        known_ = true;
        actual_ = expected_ = piece.line;
        in_macro_ = false;
        // The newline that ends the `#line` directive ends the padded line.
        for (; padding_ > 0 && position_ < source_.size() && source_[position_] == '\n'; --padding_) {
            ++position_;
        }
        padding_ = 0;
    }

    // Copies or replaces what is at `position_`.
    auto step() -> void {
        if (source_[position_] == '\n' && padding_ > 0) {
            skip_padding();
            return;
        }
        auto end = std::max(detail::lexeme_at(source_, position_).end, position_);
        if (end == position_) {
            end = identifier_end(source_, position_);
            const auto name = source_.substr(position_, end - position_);
            if (const auto mark = line_mark_of(name)) {
                position_ = end;
                apply(*mark);
                return;
            }
            if (end != position_) {
                if (const auto lambda = render_(std::string{name})) {
                    position_ = end;
                    add_lambda(*lambda);
                    return;
                }
            }
        }
        copy(source_.substr(position_, std::max(end, position_ + 1) - position_));
    }

    // Ends the line of a lambda, without the blank lines that pad it.
    auto skip_padding() -> void {
        result_ += "\n";
        ++actual_;
        ++expected_;
        ++position_;
        for (; padding_ > 0 && position_ < source_.size() && source_[position_] == '\n'; --padding_) {
            ++position_;
            ++expected_;
        }
        padding_ = 0;
        resynchronize();
    }

    auto copy(std::string_view copied) -> void {
        const auto to = result_.end_position();
        if (!runs_.empty() && runs_.back().from.piece == piece_ &&
            runs_.back().from.offset + runs_.back().size == position_ &&
            runs_.back().to.piece == to.piece &&
            runs_.back().to.offset + runs_.back().size == to.offset) {
            runs_.back().size += copied.size();
        }
        else runs_.push_back({{piece_, position_}, copied.size(), to});
        result_ += copied;
        actual_ += line_breaks_in(copied);
        expected_ += line_breaks_in(copied);
        position_ += copied.size();
        if (copied == "\n") resynchronize();
    }

    auto apply(const line_mark_value& mark) -> void {
        switch (mark.kind) {
        case line_mark_kind::macro_lambda:
            skip_space();
            in_macro_ = true;
            return;
        case line_mark_kind::copy:
        case line_mark_kind::resume:
            // The spaces that separate the mark.
            drop_space();
            skip_space();
            if (known_) place_copy(mark);
            return;
        case line_mark_kind::back:
            // The mark and the space that separates it.
            if (!drop_space()) skip_space();
            go_back(mark.lines);
            return;
        case line_mark_kind::ahead:
            if (!drop_space()) skip_space();
            if (known_) go_ahead(mark.lines);
            return;
        }
    }

    // A copy begins a line, as does text after it on its line other than
    // closing brackets, semicolons and another copy.
    auto place_copy(const line_mark_value& mark) -> void {
        const auto copy = mark.kind == line_mark_kind::copy;
        if (copy) resumed_ = std::exchange(expected_, mark.lines);
        else expected_ = resumed_;
        const auto next = text_on_line();
        const auto text_follows = next < line_end() &&
            !source_.substr(next).starts_with(name_of(line_mark_kind::copy));
        if (actual_ == expected_ || position_ >= line_end() || (!copy && !text_follows)) return;
        const auto blank = result_.tail().find_last_not_of(" \t");
        result_.tail().erase(blank == std::string::npos ? 0 : blank + 1);
        position_ = std::min(source_.find_first_not_of(" \t", position_), source_.size());
        begin_expected_line();
    }

    // A mark that goes back no lines begins a line only where the lines differ.
    auto go_back(std::uint32_t lines) -> void {
        if (known_ && lines < expected_ && (lines > 0 || actual_ != expected_)) {
            expected_ -= lines;
            begin_expected_line();
        }
        else if (lines == 0) skip_space();
        in_macro_ = false;
    }

    auto go_ahead(std::uint32_t lines) -> void {
        expected_ += lines;
        if (in_macro_ || actual_ == expected_ || text_on_line() >= line_end()) return;
        position_ = source_.find_first_not_of(" \t", position_);
        begin_expected_line();
    }

    auto add_lambda(const rendered_lambda& found) -> void {
        // `x[[]...]` would begin an attribute.
        const auto& tail = result_.tail();
        const auto previous = tail.find_last_not_of(" \t\n");
        const auto subscript = previous != std::string::npos && tail[previous] == '[';
        auto lambda = lambda_substitution{found.text, render_, known_ ? actual_ : 0}.run();
        if (in_macro_) lambda = lambda.joined();
        for (const auto& piece : lambda.pieces()) {
            if (piece.line != 0) actual_ = piece.line;
            actual_ += line_breaks_in(piece.text);
        }
        if (subscript) result_ += "(";
        result_.append(std::move(lambda));
        if (subscript) result_ += ")";
        auto covered = found.lines;
        for (; covered > 0 && position_ < source_.size() && source_[position_] == '\n'; --covered) {
            ++position_;
            ++expected_;
        }
        padding_ += covered;
        // The text after the lambda on its line keeps its line.
        if (known_ && !in_macro_ && actual_ != expected_ &&
            source_.find_first_not_of(" \t", position_) < source_.find('\n', position_)) {
            begin_expected_line();
        }
    }

    // Begins a `#line` where the line of the text differs from the one the compiler counts.
    auto resynchronize() -> void {
        if (known_ && !in_macro_ && actual_ != expected_ && position_ < source_.size()) {
            result_.begin_line(expected_);
            actual_ = expected_;
        }
    }
    auto begin_expected_line() -> void {
        result_ += "\n";
        result_.begin_line(expected_);
        actual_ = expected_;
    }

    auto skip_space() -> void {
        if (position_ < source_.size() && source_[position_] == ' ') ++position_;
    }
    // Drops the space that ends the result, if any.
    auto drop_space() -> bool {
        if (!result_.tail().ends_with(' ')) return false;
        result_.tail().pop_back();
        return true;
    }
    auto line_end() const -> std::size_t {
        return std::min(source_.find('\n', position_), source_.size());
    }
    // The text from `position_` other than closing brackets and semicolons.
    auto text_on_line() const -> std::size_t {
        return std::min(source_.find_first_not_of(" \t)]};", position_), line_end());
    }

    const line_text& text_;
    const lambda_renderer& render_;
    line_text result_;
    // The piece of `text_` being read, its text and the place in it.
    std::size_t piece_ = 0;
    std::string_view source_;
    std::size_t position_ = 0;
    std::size_t padding_ = 0;
    // The line that the compiler counts at the end of `result_`, and the one
    // it counts there in `text_`, once a line is known.
    bool known_ = false;
    std::uint32_t actual_ = 0;
    std::uint32_t expected_ = 0;
    // The line the text has without the copy being read.
    std::uint32_t resumed_ = 0;
    // Whether the text is in a macro argument that holds a lambda.
    bool in_macro_ = false;
    // Where the runs of `text_` that are copied go, for its marks.
    std::vector<line_text::copied_run> runs_;
};

}

auto substitute_lambdas(const line_text& text, const lambda_renderer& render) -> line_text {
    return lambda_substitution{text, render, 0}.run();
}

auto line_counter::at_end(const line_text& text) -> std::uint32_t {
    const auto& pieces = text.pieces();
    if (pieces.size() - 1 != piece) {
        piece = pieces.size() - 1;
        line = pieces.back().line;
        counted = 0;
    }
    const auto last = std::string_view{pieces.back().text};
    while (counted < last.size()) {
        const auto copy = std::min(last.find(name_of(line_mark_kind::copy), counted), last.size());
        line += line_breaks_in(last.substr(counted, copy - counted));
        counted = std::min(last.find(name_of(line_mark_kind::resume), copy), last.size());
    }
    return line;
}

}
