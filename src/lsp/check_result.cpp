#include "check_result.hpp"

#include <algorithm>
#include <iterator>
#include <optional>
#include <set>

namespace cppfrontier::lsp {

namespace {

// Adds the smallest declaration around source `line` to `extents`, as
// lowering marks where each declaration's pieces begin and end.
auto add_declaration_at(const lowered_file& lowered, std::uint32_t line, line_extents& extents) -> void {
    auto smallest = std::optional<std::pair<std::uint32_t, std::uint32_t>>{};
    for (const auto& mark : lowered.lines) {
        if (mark.line == 0 || mark.line > line || mark.last < line) continue;
        if (!smallest || mark.last - mark.line < smallest->second - smallest->first) smallest = {mark.line, mark.last};
    }
    if (smallest && std::ranges::find(extents, *smallest) == extents.end()) extents.push_back(*smallest);
}

// Whether `hunk` changed only lines inside the block body of a function whose
// body no other declaration depends on: one that is not a template or a
// member of one, not declared with `==`, and does not deduce its return type.
auto inside_body(const std::vector<ir_declaration>& declarations, const line_change::hunk& hunk,
                 bool templated = false) -> bool {
    for (const auto& value : declarations) {
        const auto generic = templated || !value.template_parameters.empty() ||
            std::ranges::any_of(value.parameters, [](const parameter& each) {
                return each.name != "this" && each.name != "that" && each.type.is_wildcard();
            });
        if (const auto& body = value.function_statements;
            body && body->span.begin.line < hunk.new_first && hunk.new_last < body->span.end.line) {
            return !generic && !value.is_constexpr && value.deduction == return_deduction::none;
        }
        if (inside_body(value.members, hunk, generic)) return true;
    }
    return false;
}

// Adds the names of `declarations`, and of their members, that begin within `extents`.
auto add_names(const std::vector<ir_declaration>& declarations, const line_extents& extents,
               std::set<std::string, std::less<>>& names) -> void {
    for (const auto& value : declarations) {
        if (within(extents, value.span.begin.line)) names.insert(value.name);
        add_names(value.members, extents, names);
    }
}

}

auto within(const line_extents& extents, std::uint32_t line) -> bool {
    return std::ranges::any_of(extents, [&](const auto& extent) {
        return extent.first <= line && line <= extent.second;
    });
}

auto add_touched(const lowered_file& lowered, const line_change::hunk& hunk, line_extents& extents) -> void {
    const auto first = hunk.new_last < hunk.new_first ? std::max<std::uint32_t>(hunk.new_first, 2) - 1 : hunk.new_first;
    const auto last = std::max(hunk.new_first, hunk.new_last);
    for (auto line = first; line <= last; ++line) add_declaration_at(lowered, line, extents);
}

auto dependent_declarations(const check_result& before, const line_change& change,
                            const translation_result& translation, const line_extents& touched) -> line_extents {
    const auto& lowered = translation.lowered.main;
    auto outward = line_extents{};
    for (const auto& hunk : change.hunks) {
        if (!inside_body(translation.program.declarations, hunk)) add_touched(lowered, hunk, outward);
    }
    auto result = line_extents{};
    const auto hold_line = [&](std::uint32_t line) {
        if (!within(touched, line)) add_declaration_at(lowered, line, result);
    };
    const auto hold = [&](source_span span) {
        if (const auto at = moved(span, change)) hold_line(at->begin.line);
    };
    auto names = std::set<std::string, std::less<>>{};
    add_names(translation.program.declarations, outward, names);
    for (const auto& value : translation.tokens) {
        if (value.kind == token_kind::identifier && names.contains(value.text)) hold_line(value.span.begin.line);
    }
    const auto overlaps_outward = [&](source_span span) {
        return std::ranges::any_of(outward, [&](const auto& extent) {
            return span.begin.line <= extent.second && extent.first <= span.end.line;
        });
    };
    for (const auto& value : before.facts) {
        if (!value.target || !value.target->path.empty()) continue;
        if (const auto at = moved(value.target->span, change); !at || overlaps_outward(*at)) hold(value.span);
    }
    for (const auto& value : before.diagnostics) {
        if (!outward.empty() || std::ranges::any_of(value.notes, [&](const diagnostic_note& note) {
                return !moved(note.span, change);
            })) {
            hold(value.span);
        }
    }
    return result;
}

auto merged(const check_result& before, const line_change& change,
            const line_extents& checked, check_result after)
    -> check_result {
    std::erase_if(after.diagnostics, [&](const diagnostic& value) { return !within(checked, value.span.begin.line); });
    for (const auto& value : before.diagnostics) {
        if (auto at = moved(value, change); at && !within(checked, at->span.begin.line)) {
            after.diagnostics.push_back(std::move(*at));
        }
    }
    std::stable_sort(after.diagnostics.begin(), after.diagnostics.end(), compare_by_source);
    std::erase_if(after.facts, [&](const fact_entry& value) { return !within(checked, value.span.begin.line); });
    for (const auto& value : before.facts) {
        if (auto at = moved(value, change); at && !within(checked, at->span.begin.line)) {
            after.facts.push_back(std::move(*at));
        }
    }
    // A header's diagnostics come from the bodies that instantiate its
    // templates, which a check of some bodies does not all parse.
    for (const auto& [path, values] : before.headers) {
        auto& list = after.headers[path];
        for (const auto& value : values) {
            const auto same = [&](const diagnostic& other) {
                return other.span == value.span && other.code == value.code && other.message == value.message;
            };
            if (std::ranges::none_of(list, same)) list.push_back(value);
        }
        std::stable_sort(list.begin(), list.end(), compare_by_source);
    }
    after.header_facts = before.header_facts;
    for (const auto& [key, members] : before.members) after.members.try_emplace(key, members);
    return after;
}

}
