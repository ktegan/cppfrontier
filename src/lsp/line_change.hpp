#pragma once

// What an edit changed, by lines, and where the rest of the text went.

#include <cppfrontier/diagnostic.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace cppfrontier::lsp {

// The lines an edit changed, as hunks in order: [old_first, old_last] of the
// old text became [new_first, new_last] of the new one, where an empty range
// is the place before its first line. The lines between hunks are the same,
// moved by the hunks before them.
struct line_change final {
    struct hunk final {
        std::uint32_t old_first = 1;
        std::uint32_t old_last = 0;
        std::uint32_t new_first = 1;
        std::uint32_t new_last = 0;
    };
    std::vector<hunk> hunks;
    // Whether the edit changed too many lines to diff, so that one hunk holds
    // them all.
    bool large = false;

    // Where an old line is now, or nothing for a changed line.
    [[nodiscard]] auto map(std::uint32_t line) const -> std::optional<std::uint32_t> {
        auto now = line;
        for (const auto& value : hunks) {
            if (line < value.old_first) break;
            if (line <= value.old_last) return std::nullopt;
            now = line + value.new_last - value.old_last;
        }
        return now;
    }
};

// The changes that make `after` from `before`: the fewest lines inserted and
// deleted between their common prefix and suffix (Myers' diff), or a
// `large` change of those lines when that takes more than 256.
[[nodiscard]] auto changed_lines(const std::vector<std::string>& before, const std::vector<std::string>& after)
    -> line_change;

// `span` moved as `change` moves its lines, or nothing when it touches a changed line.
[[nodiscard]] auto moved(source_span span, const line_change& change) -> std::optional<source_span>;

[[nodiscard]] auto moved(diagnostic value, const line_change& change) -> std::optional<diagnostic>;

// Where line `line` of the text after `change` was before it: an unchanged
// line's place, else the line of its hunk at the same offset, or the line
// before lines it inserted, whose end is the place.
[[nodiscard]] auto line_before(const line_change& change, std::uint32_t line) -> std::pair<std::uint32_t, bool>;

}
