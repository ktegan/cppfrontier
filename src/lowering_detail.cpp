#include "lowering_detail.hpp"
#include "cpp1_text.hpp"
#include "generated_members.hpp"
#include "ir_walk.hpp"
#include <cppfrontier/include_policy.hpp>

#include <algorithm>
#include <cctype>
#include <iterator>
#include <numeric>
#include <span>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace cppfrontier::lowering_detail {

// Text that a closed scope made, with its tags, sorted as `lowered_file::map` is.
struct tag_record final {
    std::string text;
    std::vector<text_tag> tags;
};

namespace {

// The records of the scopes closed inside each open scope with a node.
thread_local std::vector<std::vector<tag_record>> open_scopes;
thread_local std::uint64_t closed_scopes = 0;
thread_local const source_text* translated = nullptr;
thread_local const std::map<std::uint32_t, source_span>* origins = nullptr;

auto encloses_first(const text_tag& left, const text_tag& right) -> bool {
    if (left.begin != right.begin) return left.begin < right.begin;
    if (left.end != right.end) return left.end > right.end;
    return left.order > right.order;
}

auto is_word(char value) -> bool {
    return std::isalnum(static_cast<unsigned char>(value)) || value == '_';
}

// The text that a scope closed with, with what is looked for in it more than once.
class searched_text final {
public:
    explicit searched_text(std::string_view data) : data_{data} {}

    [[nodiscard]] auto data() const -> std::string_view { return data_; }

    // Calls `accept` with each offset at or after `from` where `text` is,
    // beginning and ending at token boundaries, until it accepts one.
    template <typename Accept>
    auto find(std::string_view text, std::size_t from, const Accept& accept) const
        -> std::optional<std::uint32_t> {
        const auto found = [&](std::size_t at) {
            const auto end = at + text.size();
            return (at == 0 || !is_word(text.front()) || !is_word(data_[at - 1])) &&
                (end == data_.size() || !is_word(text.back()) || !is_word(data_[end])) &&
                accept(static_cast<std::uint32_t>(at));
        };
        // Most text is near `from`, and most text searched is short.
        constexpr auto near_places = std::size_t{4096};
        const auto near = data_.substr(0, from + text.size() + near_places - 1);
        for (auto at = near.find(text, from); at != std::string_view::npos; at = near.find(text, at + 1)) {
            if (found(at)) return static_cast<std::uint32_t>(at);
        }
        if (near.size() == data_.size()) return std::nullopt;
        from += near_places;
        // The rest is searched at the places of the word of `text` that is there least.
        const std::vector<std::uint32_t>* places = nullptr;
        auto offset = std::size_t{0};
        for_each_word(text, [&](std::size_t at, std::string_view word) {
            if (places != nullptr && places->empty()) return;
            const auto& of_word = places_of(word);
            if (places != nullptr && places->size() <= of_word.size()) return;
            places = &of_word;
            offset = at;
        });
        if (places == nullptr) {
            for (auto at = data_.find(text, from); at != std::string_view::npos; at = data_.find(text, at + 1)) {
                if (found(at)) return static_cast<std::uint32_t>(at);
            }
            return std::nullopt;
        }
        for (auto place = std::ranges::lower_bound(*places, from + offset); place != places->end(); ++place) {
            const auto at = *place - offset;
            if (data_.substr(at, text.size()) == text && found(at)) return static_cast<std::uint32_t>(at);
        }
        return std::nullopt;
    }

    // Whether offset `at` is inside a string or character literal of the
    // text, after its opening quote.
    [[nodiscard]] auto in_literal(std::size_t at) const -> bool {
        if (!literals_) {
            literals_.emplace();
            for (std::size_t index = 0; index < data_.size(); ++index) {
                const auto quote = data_[index];
                if (quote != '"' && quote != '\'') continue;
                auto prefix = index;
                while (prefix > 0 && is_word(data_[prefix - 1])) --prefix;
                const auto word = data_.substr(prefix, index - prefix);
                // A digit separator, as in `1'000`.
                if (quote == '\'' && !word.empty() && word != "u8" && word != "u" && word != "U" &&
                    word != "L") {
                    continue;
                }
                auto end = index + 1;
                if (quote == '"' && word.ends_with('R')) {
                    const auto open = data_.find('(', end);
                    if (open == std::string_view::npos) break;
                    const auto close = ")" + std::string{data_.substr(end, open - end)} + "\"";
                    const auto found = data_.find(close, open);
                    end = found == std::string_view::npos ? data_.size() : found + close.size() - 1;
                }
                else {
                    while (end < data_.size() && data_[end] != quote) end += data_[end] == '\\' ? 2 : 1;
                }
                literals_->emplace(static_cast<std::uint32_t>(index + 1),
                                   static_cast<std::uint32_t>(std::min(end, data_.size())));
                index = end;
            }
        }
        const auto after = literals_->upper_bound(static_cast<std::uint32_t>(at));
        return after != literals_->begin() && at < std::prev(after)->second;
    }

private:
    template <typename Visit>
    static auto for_each_word(std::string_view text, const Visit& visit) -> void {
        for (std::size_t at = 0; at < text.size(); ++at) {
            if (!is_word(text[at])) continue;
            const auto begin = at;
            while (at < text.size() && is_word(text[at])) ++at;
            visit(begin, text.substr(begin, at - begin));
        }
    }

    auto places_of(std::string_view word) const -> const std::vector<std::uint32_t>& {
        if (!words_) {
            words_.emplace();
            for_each_word(data_, [&](std::size_t at, std::string_view value) {
                (*words_)[value].push_back(static_cast<std::uint32_t>(at));
            });
        }
        static const auto none = std::vector<std::uint32_t>{};
        const auto found = words_->find(word);
        return found == words_->end() ? none : found->second;
    }

    std::string_view data_;
    // Where each word is, once looked for.
    mutable std::optional<std::unordered_map<std::string_view, std::vector<std::uint32_t>>> words_;
    // The interiors of the literals, by begin, once looked for.
    mutable std::optional<std::map<std::uint32_t, std::uint32_t>> literals_;
};

// Finds the records made in a scope in the text it closed with, and adds
// their tags at the places found to `tags`.
class tag_placer final {
public:
    tag_placer(const searched_text& text, std::vector<text_tag>& tags) : text_{text}, tags_{tags} {}

    // Marks [begin, end) as tagged already, by a scope that closed over it.
    auto take(std::uint32_t begin, std::uint32_t end) -> void {
        auto after = taken_.upper_bound(begin);
        if (after != taken_.begin() && std::prev(after)->second >= begin) {
            --after;
            begin = after->first;
        }
        while (after != taken_.end() && after->first <= end) {
            end = std::max(end, after->second);
            after = taken_.erase(after);
        }
        taken_.emplace(begin, end);
    }

    // Where the record's text is, from the end of the last one placed or
    // else from the beginning.
    [[nodiscard]] auto locate(const tag_record& record) const -> std::optional<std::uint32_t> {
        if (record.tags.empty()) return std::nullopt;
        auto at = find(record.text, cursor_);
        if (!at && cursor_ > 0) at = find(record.text, 0);
        return at;
    }

    // Places the record at `at`, where `locate` found it, or else the tags inside it.
    auto place(const tag_record& record, std::optional<std::uint32_t> at) -> void {
        if (record.tags.empty()) return;
        if (at) put(record.text, record.tags, *at);
        else place(record.text, record.tags, false);
    }

    // Where `text` is, ignoring the places taken.
    [[nodiscard]] auto find_untaken(std::string_view text) const -> std::optional<std::uint32_t> {
        auto placer = tag_placer{text_, tags_};
        return placer.find(text, 0);
    }

    // Places the record's text, without the tags inside it when it is not found.
    auto place_whole(const tag_record& record) -> bool {
        const auto at = find(record.text, cursor_);
        if (!at) return false;
        if (!record.tags.empty()) put(record.text, record.tags, *at);
        return true;
    }

private:
    // Adds `tags`, made for `text`, at `at`.
    auto put(std::string_view text, std::span<const text_tag> tags, std::uint32_t at) -> void {
        for (const auto& tag : tags) {
            tags_.push_back(tag);
            tags_.back().begin += at;
            tags_.back().end += at;
        }
        taken_.emplace(at, at + text.size());
        cursor_ = at + text.size();
    }

    // Places `text`, whose first tag spans it, or else the tags inside that one.
    auto place(std::string_view text, std::span<const text_tag> tags, bool search) -> void {
        if (search) {
            auto at = find(text, cursor_);
            if (!at && cursor_ > 0) at = find(text, 0);
            if (at) {
                put(text, tags, *at);
                return;
            }
        }
        for (std::size_t first = 1; first < tags.size();) {
            const auto& head = tags[first];
            auto last = first + 1;
            while (last < tags.size() && tags[last].begin < head.end) ++last;
            auto inner = std::vector<text_tag>{tags.begin() + static_cast<std::ptrdiff_t>(first),
                                               tags.begin() + static_cast<std::ptrdiff_t>(last)};
            for (auto& tag : inner) {
                tag.begin -= head.begin;
                tag.end -= head.begin;
            }
            // The same text was not found.
            const auto same = head.begin == 0 && head.end == text.size();
            place(text.substr(head.begin, head.end - head.begin), inner, !same);
            first = last;
        }
    }

    // Where `text` is in the text, from `from`, beginning and ending at token
    // boundaries and outside the places taken.
    auto find(std::string_view text, std::size_t from) const -> std::optional<std::uint32_t> {
        if (text.empty()) return std::nullopt;
        return text_.find(text, from, [&](std::uint32_t at) {
            const auto after = taken_.upper_bound(at);
            return (after == taken_.end() || after->first >= at + text.size()) &&
                (after == taken_.begin() || std::prev(after)->second <= at) && !text_.in_literal(at);
        });
    }

    const searched_text& text_;
    std::vector<text_tag>& tags_;
    // The places found, by begin.
    std::map<std::uint32_t, std::uint32_t> taken_;
    std::size_t cursor_ = 0;
};

// The tags of `text`: `node`'s, if any, over all of it, and those of `made`
// found in it. With `unplaced`, a record is found whole, after the one
// before it, or else added to `unplaced`.
auto tags_of(std::string_view text, const cpp2_ref* node, piece_role role,
             const std::vector<tag_record>& made, std::vector<tag_record>* unplaced = nullptr,
             const std::vector<std::pair<std::uint32_t, std::uint32_t>>& tagged = {})
    -> std::vector<text_tag> {
    auto result = std::vector<text_tag>{};
    if (node != nullptr) {
        if (role == piece_role::verbatim && !written_at(node->span, text)) {
            role = piece_role::synthesized;
        }
        result.push_back({0, static_cast<std::uint32_t>(text.size()), *node, role, ++closed_scopes});
    }
    const auto searched = searched_text{text};
    if (unplaced != nullptr) {
        auto placer = tag_placer{searched, result};
        for (const auto& [begin, end] : tagged) placer.take(begin, end);
        for (const auto& record : made) {
            if (!placer.place_whole(record)) unplaced->push_back(record);
        }
    }
    else {
        // The records are placed in the order made. A record whose text holds
        // a copy of text made before it, as an assertion on a value does, is
        // placed before the records that took that copy, and placing begins
        // again, at most 8 times: the source positions of generated text, not
        // what it means, depend on it.
        auto order = std::vector<std::size_t>(made.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        const auto before = result.size();
        for (auto attempt = 0;; ++attempt) {
            result.resize(before);
            auto placer = tag_placer{searched, result};
            for (const auto& [begin, end] : tagged) placer.take(begin, end);
            auto found = std::vector<std::optional<std::uint32_t>>(made.size());
            auto moved = false;
            for (auto at = std::size_t{0}; at < order.size(); ++at) {
                const auto& record = made[order[at]];
                found[at] = placer.locate(record);
                const auto untaken = found[at] || record.tags.empty() || attempt >= 8
                    ? std::nullopt : placer.find_untaken(record.text);
                if (!untaken) {
                    placer.place(record, found[at]);
                    continue;
                }
                const auto end = *untaken + record.text.size();
                for (auto earlier = std::size_t{0}; earlier < at; ++earlier) {
                    const auto& other = made[order[earlier]];
                    if (!found[earlier] || other.text.size() >= record.text.size() ||
                        *found[earlier] < *untaken || end < *found[earlier] + other.text.size()) {
                        continue;
                    }
                    const auto value = order[at];
                    order.erase(order.begin() + static_cast<std::ptrdiff_t>(at));
                    order.insert(order.begin() + static_cast<std::ptrdiff_t>(earlier), value);
                    moved = true;
                    break;
                }
                if (moved) break;
                placer.place(record, std::nullopt);
            }
            if (!moved) break;
        }
    }
    std::sort(result.begin(), result.end(), encloses_first);
    return result;
}

// Tags the text of `text` from `begin` with `node`, if any, and `made`.
auto add_tags(line_text& text, line_text::position begin, const cpp2_ref* node, piece_role role,
              const std::vector<tag_record>& made, std::vector<tag_record>* unplaced = nullptr)
    -> void {
    // The text from `begin`, and where each piece from `begin` begins in it.
    const auto& pieces = text.pieces();
    if (begin.piece >= pieces.size()) return;
    begin.offset = std::min(begin.offset, pieces[begin.piece].text.size());
    auto joined = std::string{};
    auto starts = std::vector<std::size_t>{};
    for (auto index = begin.piece; index < pieces.size(); ++index) {
        starts.push_back(joined.size());
        joined.append(pieces[index].text, index == begin.piece ? begin.offset : 0);
    }
    if (joined.empty()) {
        if (unplaced != nullptr) unplaced->insert(unplaced->end(), made.begin(), made.end());
        return;
    }
    const auto position_of = [&](std::size_t offset, bool end) {
        // A tag begins after a piece's directive, and ends before the next one's.
        const auto after = end ? std::lower_bound(starts.begin(), starts.end(), offset)
                               : std::upper_bound(starts.begin(), starts.end(), offset);
        const auto index = static_cast<std::size_t>(after - starts.begin()) - 1;
        return line_text::position{begin.piece + index,
                                   offset - starts[index] + (index == 0 ? begin.offset : 0)};
    };
    // The records were made outside the scopes that tagged the text already.
    auto tagged = std::vector<std::pair<std::uint32_t, std::uint32_t>>{};
    const auto offset_of = [&](line_text::position at) -> std::optional<std::uint32_t> {
        if (at.piece < begin.piece || (at.piece == begin.piece && at.offset < begin.offset)) {
            return std::nullopt;
        }
        const auto index = at.piece - begin.piece;
        return static_cast<std::uint32_t>(starts[index] + at.offset -
                                          (index == 0 ? begin.offset : 0));
    };
    // The text from `begin` was made, and tagged, after the marks before it;
    // of those after, only the outermost are taken.
    const auto& marks = text.marks();
    auto first = marks.size();
    while (first > 0) {
        const auto& mark = marks[first - 1];
        const auto from = offset_of(mark.begin);
        if (!from) break;
        const auto to = offset_of(mark.end);
        if (to && *from < *to) tagged.emplace_back(*from, *to);
        first -= std::min(first, mark.inside + 1);
    }
    const auto inner = marks.size() - first;
    const auto tags = tags_of(joined, node, role, made, unplaced, tagged);
    // The node's tag, first, is added last, with the others inside it.
    for (std::size_t index = node != nullptr ? 1 : 0; index < tags.size(); ++index) {
        text.add_mark(position_of(tags[index].begin, false), position_of(tags[index].end, true),
                      tags[index]);
    }
    if (node != nullptr && !tags.empty()) {
        text.add_mark(position_of(tags.front().begin, false), position_of(tags.front().end, true),
                      tags.front(), inner + tags.size() - 1);
    }
}

}

auto written_at(source_span span, std::string_view text) -> bool {
    return translated == nullptr || translated->text_between(span.begin, span.end) == text;
}

tagged_source::tagged_source(const source_text& source, const ir_program& program)
    : previous_{translated}, previous_origins_{origins} {
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
        if (value.is_generated || value.span.begin.line == 0 ||
            value.span.begin.column >= generated_column || value.span.end < value.span.begin) {
            return;
        }
        const auto [at, added] = origins_.try_emplace(value.span.begin.line, value.span);
        if (!added && value.span.begin < at->second.begin) at->second = value.span;
    });
    translated = &source;
    origins = &origins_;
}

tagged_source::~tagged_source() {
    translated = previous_;
    origins = previous_origins_;
}

// The end of the first parenthesized group at or after `from` in the
// translated file, before any `;`, `{` or `}`.
auto group_end(source_position from) -> std::optional<source_position> {
    if (translated == nullptr || from.line == 0 || from.line > translated->line_starts().size()) {
        return std::nullopt;
    }
    const auto& text = translated->data();
    auto depth = 0;
    auto end = from;
    for (auto at = translated->line_starts()[from.line - 1] + from.column - 1; at < text.size();
         ++at) {
        const auto character = text[at];
        const auto advance = [&](char value) {
            if (value == '\n') end = {end.line + 1, 1};
            else ++end.column;
        };
        advance(character);
        const auto quote = character == '"' ||
            (character == '\'' && (at == 0 || std::isalnum(static_cast<unsigned char>(text[at - 1])) == 0));
        if (quote) {
            // A raw string is not looked into.
            if (at > 0 && text[at - 1] == 'R') return std::nullopt;
            for (++at; at < text.size() && text[at] != character; ++at) {
                if (text[at] == '\n') return std::nullopt;
                advance(text[at]);
                if (text[at] == '\\' && at + 1 < text.size()) advance(text[++at]);
            }
            if (at < text.size()) advance(text[at]);
            continue;
        }
        if (depth == 0 && (character == ';' || character == '{' || character == '}')) break;
        if (character == '(') ++depth;
        else if (character == ')' && --depth == 0) return end;
    }
    return std::nullopt;
}

auto parenthesized_capture(source_position open) -> std::optional<source_span> {
    if (translated == nullptr || open.line == 0 || open.line > translated->line_starts().size()) {
        return std::nullopt;
    }
    const auto& text = translated->data();
    const auto begin = translated->line_starts()[open.line - 1] + open.column - 1;
    if (begin >= text.size() || text[begin] != '(') return std::nullopt;
    const auto end = group_end(open);
    if (!end || end->line > translated->line_starts().size()) return std::nullopt;
    const auto after = translated->line_starts()[end->line - 1] + end->column - 1;
    if (after >= text.size() || text[after] != '$') return std::nullopt;
    return source_span{open, {end->line, end->column + 1}};
}

auto generated_origin(source_position position) -> std::optional<source_span> {
    if (origins == nullptr) return std::nullopt;
    const auto found = origins->find(position.line);
    if (found == origins->end()) return std::nullopt;
    return found->second;
}

auto source_node(source_span span, node_kind kind) -> std::optional<cpp2_ref> {
    if (span.begin.line == 0 || span.begin.column >= generated_column || span.end < span.begin) {
        return std::nullopt;
    }
    return cpp2_ref{0, span, kind};
}

auto name_node(source_position begin, std::string_view name) -> std::optional<cpp2_ref> {
    const auto end = source_position{begin.line, begin.column + static_cast<std::uint32_t>(name.size())};
    if (name.empty() || !written_at({begin, end}, name)) return std::nullopt;
    return source_node({begin, end}, node_kind::name);
}

auto tagged_text(std::string text, std::optional<cpp2_ref> node, piece_role role) -> line_text {
    auto result = line_text{std::move(text)};
    if (node && !result.tail().empty()) {
        result.add_mark({}, result.end_position(),
                        {0, static_cast<std::uint32_t>(result.tail().size()), *node, role, ++closed_scopes});
    }
    return result;
}

auto cpp1_line_node(std::uint32_t line, std::size_t size) -> std::optional<cpp2_ref> {
    return source_node({{line, 1}, {line, static_cast<std::uint32_t>(size) + 1}},
                       node_kind::declaration);
}

auto tag_name(source_position begin, std::string_view name, std::string text) -> std::string {
    const auto role = text == name ? piece_role::verbatim : piece_role::synthesized;
    return tag_scope{name_node(begin, name)}.close(std::move(text), role);
}

held_tags::held_tags() {
    open_scopes.emplace_back();
}

held_tags::~held_tags() {
    if (open_) open_scopes.pop_back();
}

auto held_tags::hold() -> void {
    if (!open_) return;
    records_ = std::move(open_scopes.back());
    open_scopes.pop_back();
    open_ = false;
}

auto held_tags::release() -> void {
    hold();
    if (!open_scopes.empty()) {
        auto& records = open_scopes.back();
        records.insert(records.end(), std::make_move_iterator(records_.begin()),
                       std::make_move_iterator(records_.end()));
    }
    records_.clear();
}

discarded_tags::discarded_tags() {
    open_scopes.emplace_back();
}

discarded_tags::~discarded_tags() {
    open_scopes.pop_back();
}

auto retagged(const std::string& made, std::string text, std::size_t offset) -> std::string {
    if (open_scopes.empty()) return text;
    auto& records = open_scopes.back();
    const auto found = std::find_if(records.rbegin(), records.rend(),
        [&](const tag_record& record) { return record.text == made; });
    if (found == records.rend()) return text;
    auto tags = std::vector<text_tag>{};
    for (auto tag : found->tags) {
        if (tag.begin < offset || tag.end > offset + text.size()) continue;
        // Text changed in place, as `(` made `{`, is no longer a copy, nor
        // the token it was.
        if (made.compare(tag.begin, tag.end - tag.begin, text, tag.begin - offset, tag.end - tag.begin) != 0) {
            if (tag.node.kind == node_kind::operator_) continue;
            tag.role = piece_role::synthesized;
        }
        tag.begin -= static_cast<std::uint32_t>(offset);
        tag.end -= static_cast<std::uint32_t>(offset);
        tags.push_back(tag);
    }
    *found = {text, std::move(tags)};
    return text;
}

tag_scope::tag_scope(std::optional<cpp2_ref> node) : node_{node} {
    if (!node_) return;
    depth_ = open_scopes.size();
    open_scopes.emplace_back();
}

tag_scope::tag_scope(line_text& output, std::optional<cpp2_ref> node)
    : tag_scope{node} {
    output_ = &output;
    begin_ = output.end_position();
}

tag_scope::~tag_scope() {
    if (depth_) open_scopes.pop_back();
}

auto tag_scope::close(std::string text, piece_role role) -> std::string {
    if (!depth_) return text;
    const auto made = std::move(open_scopes.back());
    open_scopes.pop_back();
    depth_.reset();
    if (text.empty() || open_scopes.empty()) return text;
    auto tags = tags_of(text, &*node_, role, made);
    open_scopes.back().push_back({text, std::move(tags)});
    return text;
}

auto tag_scope::close(line_text text, piece_role role) -> line_text {
    tag(text, {}, role);
    return text;
}

auto tag_scope::close(piece_role role) -> void {
    tag(*output_, begin_, role);
}

auto tag_scope::tag(line_text& text, line_text::position begin, piece_role role) -> void {
    if (!depth_) return;
    const auto made = std::move(open_scopes.back());
    open_scopes.pop_back();
    depth_.reset();
    add_tags(text, begin, &*node_, role, made);
}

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

auto line_counter::at_end(const line_text& text) -> std::uint32_t {
    const auto& pieces = text.pieces();
    if (pieces.size() - 1 != piece) {
        piece = pieces.size() - 1;
        line = pieces.back().line;
        counted = 0;
    }
    // A copy on its own source line, between a `line_copy_prefix` mark and
    // a `line_resume_mark`, adds no lines to the text around it.
    const auto last = std::string_view{pieces.back().text};
    while (counted < last.size()) {
        const auto copy = std::min(last.find(line_copy_prefix, counted), last.size());
        line += static_cast<std::uint32_t>(std::count(
            last.begin() + static_cast<std::ptrdiff_t>(counted),
            last.begin() + static_cast<std::ptrdiff_t>(copy), '\n'));
        const auto resume = last.find(line_resume_mark, copy);
        counted = resume == std::string_view::npos ? last.size() : resume;
    }
    return line;
}

output_builder::output_builder(std::string source_path)
    : source_path_{std::move(source_path)}, collector_{open_scopes.size()} {
    open_scopes.emplace_back();
}

output_builder::~output_builder() { open_scopes.resize(collector_); }

auto output_builder::claim_tags(line_text& text) -> void {
    if (open_scopes.size() != collector_ + 1 || open_scopes.back().empty()) return;
    // The last declarations not found wait for the texts appended next;
    // other records are strays, made by renderings not emitted.
    constexpr auto waiting = std::size_t{64};
    auto made = std::move(open_scopes.back());
    open_scopes.back().clear();
    std::erase_if(made, [](const tag_record& record) {
        const auto kind = record.tags.front().node.kind;
        return kind != node_kind::declaration && kind != node_kind::generated;
    });
    if (made.size() > waiting) made.erase(made.begin(), made.end() - waiting);
    auto joined = std::string{};
    for (const auto& piece : text.pieces()) joined += piece.text;
    if (std::ranges::none_of(made, [&](const tag_record& record) {
            return joined.find(record.text) != std::string::npos;
        })) {
        open_scopes.back() = std::move(made);
        return;
    }
    add_tags(text, {}, nullptr, piece_role::synthesized, made, &open_scopes.back());
}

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
        if (text.find(".h2") == std::string_view::npos) return std::string{text};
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
    claim_tags(text);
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
    claim_tags(text);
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
    for (const auto character : source_path_.empty() ? std::string{"input.cpp2"} : source_path_) {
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
        result.map.push_back({tag.begin, tag.end, tag.node, tag.role});
    }
    return result;
}

}
