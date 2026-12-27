#include "text_tags.hpp"
#include "source_nodes.hpp"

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

auto encloses_first(const text_tag& left, const text_tag& right) -> bool {
    if (left.begin != right.begin) return left.begin < right.begin;
    if (left.end != right.end) return left.end > right.end;
    return left.order > right.order;
}

namespace {

// The records of the scopes closed inside each open scope with a node.
thread_local std::vector<std::vector<tag_record>> open_scopes;
thread_local std::uint64_t closed_scopes = 0;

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

// The tags of `text`: `own`, if any, over all of it, and those of `made`
// found in it. With `unplaced`, a record is found whole, after the one
// before it, or else added to `unplaced`.
auto tags_of(std::string_view text, const text_tag* own,
             const std::vector<tag_record>& made, std::vector<tag_record>* unplaced = nullptr,
             const std::vector<std::pair<std::uint32_t, std::uint32_t>>& tagged = {})
    -> std::vector<text_tag> {
    auto result = std::vector<text_tag>{};
    if (own != nullptr) {
        auto& tag = result.emplace_back(*own);
        tag.end = static_cast<std::uint32_t>(text.size());
        tag.order = ++closed_scopes;
        if (tag.role == piece_role::verbatim && !written_at(tag.node.span, text)) tag.role = piece_role::synthesized;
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
        // again, at most `max_attempts` times: the source positions of generated text, not
        // what it means, depend on it.
        auto order = std::vector<std::size_t>(made.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        const auto before = result.size();
        constexpr auto max_attempts = 8;
        for (auto attempt = 0;; ++attempt) {
            result.resize(before);
            auto placer = tag_placer{searched, result};
            for (const auto& [begin, end] : tagged) placer.take(begin, end);
            auto found = std::vector<std::optional<std::uint32_t>>(made.size());
            auto moved = false;
            for (auto at = std::size_t{0}; at < order.size(); ++at) {
                const auto& record = made[order[at]];
                found[at] = placer.locate(record);
                const auto untaken = found[at] || record.tags.empty() || attempt >= max_attempts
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

// Tags the text of `text` from `begin` with `own`, if any, and `made`.
auto add_tags(line_text& text, line_text::position begin, const text_tag* own,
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
    const auto tags = tags_of(joined, own, made, unplaced, tagged);
    // `own`, first, is added last, with the others inside it.
    for (std::size_t index = own != nullptr ? 1 : 0; index < tags.size(); ++index) {
        text.add_mark(position_of(tags[index].begin, false), position_of(tags[index].end, true),
                      tags[index]);
    }
    if (own != nullptr && !tags.empty()) {
        text.add_mark(position_of(tags.front().begin, false), position_of(tags.front().end, true),
                      tags.front(), inner + tags.size() - 1);
    }
}

}

auto tagged_text(std::string text, std::optional<cpp2_ref> node, piece_role role) -> line_text {
    auto result = line_text{std::move(text)};
    if (node && !result.tail().empty()) {
        result.add_mark({}, result.end_position(),
                        {0, static_cast<std::uint32_t>(result.tail().size()), *node, role, ++closed_scopes});
    }
    return result;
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

tag_scope::tag_scope(std::optional<cpp2_ref> node, std::optional<lowered_note> note) : node_{node} {
    if (!node_) return;
    if (note) note_ = std::make_shared<const lowered_note>(std::move(*note));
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
    const auto own = text_tag{.node = *node_, .role = role, .note = std::move(note_)};
    auto tags = tags_of(text, &own, made);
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
    const auto own = text_tag{.node = *node_, .role = role, .note = std::move(note_)};
    add_tags(text, begin, &own, made);
}

tag_collector::tag_collector() : depth_{open_scopes.size()} { open_scopes.emplace_back(); }

tag_collector::~tag_collector() { open_scopes.resize(depth_); }

auto tag_collector::claim(line_text& text) -> void {
    if (open_scopes.size() != depth_ + 1 || open_scopes.back().empty()) return;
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
    add_tags(text, {}, nullptr, made, &open_scopes.back());
}

}
