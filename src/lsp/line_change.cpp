#include "line_change.hpp"

#include <algorithm>
#include <cstddef>
#include <ranges>

namespace cppfrontier::lsp {

auto changed_lines(const std::vector<std::string>& before, const std::vector<std::string>& after)
    -> line_change {
    const auto shorter = std::min(before.size(), after.size());
    auto prefix = std::size_t{0};
    while (prefix < shorter && before[prefix] == after[prefix]) ++prefix;
    auto suffix = std::size_t{0};
    while (suffix < shorter - prefix &&
           before[before.size() - 1 - suffix] == after[after.size() - 1 - suffix]) {
        ++suffix;
    }
    using line_index = std::ptrdiff_t;
    // The search takes time and space in the square of the edits.
    constexpr auto max_edits = line_index{256};
    const auto old_size = static_cast<line_index>(before.size() - prefix - suffix);
    const auto new_size = static_cast<line_index>(after.size() - prefix - suffix);
    // The source line of the middle's line at `at`.
    const auto line = [&](line_index at) {
        return static_cast<std::uint32_t>(static_cast<line_index>(prefix) + at + 1);
    };
    auto result = line_change{};
    if (old_size == 0 && new_size == 0) return result;
    const auto limit = std::min(old_size + new_size, max_edits);
    // The furthest old line each diagonal k = x - y reaches, at k + limit + 1,
    // after each number of edits.
    auto furthest = std::vector<line_index>(static_cast<std::size_t>(2 * limit + 3), 0);
    auto trace = std::vector<std::vector<line_index>>{};
    const auto at = [&](auto& reached, line_index k) -> auto& {
        return reached[static_cast<std::size_t>(k + limit + 1)];
    };
    // Whether the path to diagonal k after `edits` comes from k + 1, by an insertion.
    const auto inserts = [&](const std::vector<line_index>& reached, line_index edits, line_index k) {
        return k == -edits || (k != edits && at(reached, k - 1) < at(reached, k + 1));
    };
    for (line_index edits = 0; edits <= limit; ++edits) {
        trace.push_back(furthest);
        for (line_index k = -edits; k <= edits; k += 2) {
            auto x = inserts(furthest, edits, k) ? at(furthest, k + 1) : at(furthest, k - 1) + 1;
            auto y = x - k;
            while (x < old_size && y < new_size && before[prefix + static_cast<std::size_t>(x)] ==
                                                       after[prefix + static_cast<std::size_t>(y)]) {
                ++x;
                ++y;
            }
            at(furthest, k) = x;
            if (x < old_size || y < new_size) continue;
            // The lines that stay, from the end back.
            auto kept = std::vector<std::pair<line_index, line_index>>{{old_size, new_size}};
            for (auto step = edits; step >= 0; --step) {
                const auto& reached = trace[static_cast<std::size_t>(step)];
                const auto from = inserts(reached, step, x - y) ? x - y + 1 : x - y - 1;
                const auto from_x = at(reached, from);
                const auto from_y = from_x - from;
                while (x > from_x && y > from_y) kept.emplace_back(--x, --y);
                x = from_x;
                y = from_y;
            }
            auto last_x = line_index{-1};
            auto last_y = line_index{-1};
            for (const auto& [kept_x, kept_y] : std::views::reverse(kept)) {
                if (kept_x > last_x + 1 || kept_y > last_y + 1) {
                    result.hunks.push_back({line(last_x + 1), line(kept_x - 1), line(last_y + 1), line(kept_y - 1)});
                }
                last_x = kept_x;
                last_y = kept_y;
            }
            return result;
        }
    }
    result.hunks.push_back({line(0), line(old_size - 1), line(0), line(new_size - 1)});
    result.large = true;
    return result;
}

auto moved(source_span span, const line_change& change) -> std::optional<source_span> {
    const auto begin = change.map(span.begin.line);
    const auto end = change.map(span.end.line);
    if (!begin || !end) return std::nullopt;
    span.begin.line = *begin;
    span.end.line = *end;
    return span;
}

auto moved(diagnostic value, const line_change& change) -> std::optional<diagnostic> {
    const auto span = moved(value.span, change);
    if (!span) return std::nullopt;
    value.span = *span;
    std::erase_if(value.notes, [&](diagnostic_note& note) {
        const auto at = moved(note.span, change);
        if (at) note.span = *at;
        return !at;
    });
    return value;
}

auto line_before(const line_change& change, std::uint32_t line) -> std::pair<std::uint32_t, bool> {
    auto shift = std::int64_t{0};
    for (const auto& value : change.hunks) {
        if (line < value.new_first) break;
        if (line <= value.new_last) {
            if (value.old_last < value.old_first) return {value.old_first - 1, true};
            return {std::min(value.old_first + (line - value.new_first), value.old_last), false};
        }
        shift = static_cast<std::int64_t>(value.old_last) - static_cast<std::int64_t>(value.new_last);
    }
    return {static_cast<std::uint32_t>(line + shift), false};
}

}
