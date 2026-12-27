#include "line_text.hpp"

#include <algorithm>
#include <iterator>
#include <numeric>
#include <utility>

namespace cppfrontier::lowering_detail {

line_text::line_text(std::string text) {
    pieces_.front().text = std::move(text);
}

auto line_text::operator+=(std::string_view text) -> line_text& {
    pieces_.back().text += text;
    return *this;
}

auto line_text::append(line_text text) -> void {
    const auto shift = pieces_.size() - 1;
    const auto offset = pieces_.back().text.size();
    for (auto& mark : text.marks_) {
        for (auto* at : {&mark.begin, &mark.end}) {
            if (at->piece == 0) at->offset += offset;
            at->piece += shift;
        }
        marks_.push_back(mark);
    }
    auto& pieces = text.pieces_;
    pieces_.back().text += pieces.front().text;
    pieces_.insert(pieces_.end(), std::make_move_iterator(pieces.begin() + 1),
                   std::make_move_iterator(pieces.end()));
}

auto line_text::insert(std::size_t offset, line_text text) -> void {
    const auto last = pieces_.size() - 1;
    const auto& inserted = text.pieces_.front().text;
    for (auto& mark : marks_) {
        if (mark.begin.piece == last && mark.begin.offset >= offset) mark.begin.offset += inserted.size();
        if (mark.end.piece == last && mark.end.offset > offset) mark.end.offset += inserted.size();
    }
    for (auto mark : text.marks_) {
        mark.begin = {last, mark.begin.offset + offset};
        mark.end = {last, mark.end.offset + offset};
        marks_.push_back(mark);
    }
    tail().insert(offset, inserted);
}

auto line_text::begin_line(std::uint32_t line, std::uint32_t end) -> void {
    pieces_.push_back({line, end, {}});
}

auto line_text::replace_each(
    const std::function<void(const std::string&, std::vector<replacement>&)>& edit) -> void {
    // The replacements of each piece edited, by piece.
    auto edits = std::vector<std::vector<replacement>>(pieces_.size());
    auto edited = false;
    for (std::size_t index = 0; index < pieces_.size(); ++index) {
        auto& replacements = edits[index];
        auto& text = pieces_[index].text;
        edit(text, replacements);
        if (replacements.empty()) continue;
        edited = true;
        auto result = std::string{};
        auto copied = std::size_t{0};
        for (const auto& value : replacements) {
            result.append(text, copied, value.at - copied);
            result += value.text;
            copied = value.at + value.size;
        }
        result.append(text, copied);
        text = std::move(result);
    }
    if (!edited) return;
    // An offset after a replacement moves with it; one inside it moves after it.
    const auto moved = [&](position& at) {
        auto shift = std::ptrdiff_t{0};
        for (const auto& value : edits[at.piece]) {
            if (at.offset <= value.at) break;
            if (at.offset < value.at + value.size) {
                at.offset = static_cast<std::size_t>(
                    static_cast<std::ptrdiff_t>(value.at + value.text.size()) + shift);
                return;
            }
            shift += static_cast<std::ptrdiff_t>(value.text.size()) -
                static_cast<std::ptrdiff_t>(value.size);
        }
        at.offset = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(at.offset) + shift);
    };
    for (auto& mark : marks_) {
        moved(mark.begin);
        moved(mark.end);
    }
}

auto line_text::add_marks(const line_text& source, const std::vector<copied_run>& runs) -> void {
    const auto before = [](const position& left, const position& right) {
        return std::tie(left.piece, left.offset) < std::tie(right.piece, right.offset);
    };
    const auto run_end = [](const copied_run& run) {
        return position{run.from.piece, run.from.offset + run.size};
    };
    for (const auto& mark : source.marks_) {
        const auto first = std::partition_point(runs.begin(), runs.end(), [&](const auto& run) {
            return !before(mark.begin, run_end(run));
        });
        const auto last = std::partition_point(runs.begin(), runs.end(), [&](const auto& run) {
            return before(run.from, mark.end);
        });
        if (first == runs.end() || last == runs.begin()) continue;
        const auto& end_run = *std::prev(last);
        const auto begin = before(first->from, mark.begin)
            ? position{first->to.piece, first->to.offset + mark.begin.offset - first->from.offset}
            : first->to;
        const auto end = before(mark.end, run_end(end_run))
            ? position{end_run.to.piece, end_run.to.offset + mark.end.offset - end_run.from.offset}
            : position{end_run.to.piece, end_run.to.offset + end_run.size};
        if (before(begin, end)) marks_.push_back({begin, end, mark.tag});
    }
}

auto line_text::joined() const -> line_text {
    auto result = line_text{};
    auto starts = std::vector<std::size_t>{};
    for (const auto& piece : pieces_) {
        starts.push_back(result.tail().size());
        result += piece.text;
    }
    for (auto mark : marks_) {
        mark.begin = {0, starts[mark.begin.piece] + mark.begin.offset};
        mark.end = {0, starts[mark.end.piece] + mark.end.offset};
        result.marks_.push_back(mark);
    }
    return result;
}

// A piece begins after its directive's newline.
auto line_text::ends_with_newline() const -> bool {
    return pieces_.back().text.empty() ? pieces_.size() > 1 : pieces_.back().text.ends_with('\n');
}

}
