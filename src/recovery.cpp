#include "recovery.hpp"

#include "diagnostic_codes.hpp"
#include "ir_walk.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>

namespace cppfrontier {

namespace {

auto contains(const source_span& outer, const source_position& inner) -> bool {
    return outer.begin <= inner && inner <= outer.end;
}

// Keeps the first error reported for each statement, the tokens between two
// `;`, `{` or `}`, among the syntax diagnostics from `first` on: the later
// errors of a statement follow from its first.
auto keep_first_error_per_statement(const token_list& tokens,
                                    std::vector<diagnostic>& diagnostics, std::size_t first)
    -> void {
    const auto key = [](source_position at) { return std::pair{at.line, at.column}; };
    auto delimiters = std::vector<std::pair<std::pair<std::uint32_t, std::uint32_t>, char>>{};
    for (const auto& value : tokens) {
        if (value.text == ";" || value.text == "{" || value.text == "}") {
            delimiters.push_back({key(value.span.begin), value.text.front()});
        }
    }
    std::sort(delimiters.begin(), delimiters.end());
    const auto statement_of = [&](const diagnostic& value) {
        return static_cast<std::size_t>(std::lower_bound(
            delimiters.begin(), delimiters.end(), std::pair{key(value.span.begin), '\0'}) -
            delimiters.begin());
    };
    constexpr auto none = std::numeric_limits<std::size_t>::max();
    // The statement whose `{` opens the block of each statement.
    auto parent = std::vector<std::size_t>(delimiters.size() + 1, none);
    auto open = std::vector<std::size_t>{};
    for (auto index = std::size_t{0}; index < delimiters.size(); ++index) {
        parent[index] = open.empty() ? none : open.back();
        if (delimiters[index].second == '{') open.push_back(index);
        else if (delimiters[index].second == '}' && !open.empty()) open.pop_back();
    }
    parent.back() = open.empty() ? none : open.back();
    auto kept = std::vector<std::size_t>(delimiters.size() + 1, none);
    for (auto at = first; at < diagnostics.size(); ++at) {
        if (diagnostics[at].severity != diagnostic_severity::error) continue;
        auto& chosen = kept[statement_of(diagnostics[at])];
        if (chosen == none || (diagnostics[chosen].code == unsupported_capture_code &&
                               key(diagnostics[at].span.begin) <
                                   key(diagnostics[chosen].span.begin))) {
            chosen = at;
        }
    }
    // A `$` outside a capture context yields to an earlier error in its
    // statement or in a statement whose block holds it, which may be the
    // function expression or postcondition that failed to hold it.
    for (auto statement = std::size_t{0}; statement < kept.size(); ++statement) {
        if (kept[statement] == none || diagnostics[kept[statement]].code != unsupported_capture_code) {
            continue;
        }
        for (auto outer = parent[statement]; outer != none; outer = parent[outer]) {
            if (kept[outer] != none) {
                kept[statement] = none;
                break;
            }
        }
    }
    auto result = std::vector<diagnostic>(diagnostics.begin(),
        diagnostics.begin() + static_cast<std::ptrdiff_t>(first));
    for (auto at = first; at < diagnostics.size(); ++at) {
        if (diagnostics[at].severity != diagnostic_severity::error ||
            kept[statement_of(diagnostics[at])] == at) {
            result.push_back(std::move(diagnostics[at]));
        }
    }
    diagnostics = std::move(result);
}


// Drops an unused-name error for a loop that contains another error, which
// may hide the jump that uses the name. The loop ends at the `}` that closes
// the first `{` after its name, or at a `;` before it.
auto drop_hidden_unused_labels(const token_list& tokens, std::vector<diagnostic>& diagnostics)
    -> void {
    const auto key = [](source_position at) { return std::pair{at.line, at.column}; };
    const auto hidden = [&](const diagnostic& value) {
        if (value.code != unused_loop_label_code) return false;
        auto position = static_cast<std::size_t>(std::find_if(tokens.begin(), tokens.end(),
            [&](const token& at) { return key(at.span.begin) == key(value.span.begin); }) -
            tokens.begin());
        auto depth = 0;
        auto braced = false;
        for (; position < tokens.size(); ++position) {
            const auto& text = tokens[position].text;
            if (text == "(" || text == "[" || text == "{") {
                braced = braced || (text == "{" && depth == 0);
                ++depth;
            }
            else if (text == ")" || text == "]" || text == "}") {
                if (--depth == 0 && braced && text == "}") break;
                if (depth < 0) break;
            }
            else if (text == ";" && depth == 0) break;
        }
        if (position >= tokens.size()) return false;
        const auto end = key(tokens[position].span.end);
        return std::any_of(diagnostics.begin(), diagnostics.end(), [&](const diagnostic& other) {
            return other.severity == diagnostic_severity::error &&
                other.code != unused_loop_label_code && key(value.span.begin) <= key(other.span.begin) &&
                key(other.span.begin) <= end;
        });
    };
    auto keep = std::vector<diagnostic>{};
    for (const auto& value : diagnostics) {
        if (!hidden(value)) keep.push_back(value);
    }
    diagnostics = std::move(keep);
}

}

auto is_lexical_error(const diagnostic& value) -> bool {
    return value.code == lexer_code || value.code == directive_in_declaration_code;
}

auto is_parse_error(const diagnostic& value) -> bool {
    return value.severity == diagnostic_severity::error &&
        value.code != inspect_without_wildcard_code;
}

auto keep_first_errors(const token_list& tokens, std::vector<diagnostic>& diagnostics, std::size_t first)
    -> void {
    keep_first_error_per_statement(tokens, diagnostics, first);
    drop_hidden_unused_labels(tokens, diagnostics);
}

parse_recovery::parse_recovery(const ir_program& program, const token_list& tokens,
                               const std::vector<diagnostic>& diagnostics, std::size_t first,
                               const std::vector<source_span>& swallowed)
    : first_{first} {
    // A declaration has the tokens up to the next one, which recovery from
    // its error skips; the declarations generated for function expressions
    // follow the source, within the declarations that hold them.
    const auto& declarations = program.declarations;
    for (auto index = std::size_t{0}; index < declarations.size(); ++index) {
        auto span = declarations[index].span;
        auto next = index + 1;
        while (next < declarations.size() && is_function_expression_name(declarations[next].name)) {
            ++next;
        }
        if (next < declarations.size() && !is_function_expression_name(declarations[index].name)) {
            span.end = declarations[next].span.begin;
        }
        if (std::any_of(diagnostics.begin(), diagnostics.end(),
                        [&](const diagnostic& value) {
                            return is_parse_error(value) && contains(span, value.span.begin);
                        })) {
            recovered_.push_back(span);
        }
    }
    // An error outside every declaration's header and every function and
    // object, as in a type's member list, may have dropped a declaration that
    // other declarations use.
    auto members = std::vector<source_span>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        auto span = declaration.span;
        if (declaration.kind == declaration_kind::type ||
            declaration.kind == declaration_kind::namespace_node) {
            auto body = std::lower_bound(tokens.begin(), tokens.end(), span.begin,
                [](const token& value, const source_position& at) {
                    return std::pair{value.span.begin.line, value.span.begin.column} <
                        std::pair{at.line, at.column};
                });
            while (body != tokens.end() && body->text != "{" &&
                   contains(span, body->span.begin)) {
                ++body;
            }
            if (body != tokens.end() && body->text == "{") span.end = body->span.begin;
        }
        members.push_back(span);
    });
    dropped_declaration_ = std::any_of(
        diagnostics.begin() + static_cast<std::ptrdiff_t>(first),
        diagnostics.end(), [&](const diagnostic& value) {
            return is_parse_error(value) &&
                std::none_of(members.begin(), members.end(), [&](const source_span& span) {
                    return contains(span, value.span.begin);
                });
        });
    // The first error of the parse, which no unmatched brace after it caused;
    // a function expression's generated declaration after a brace left open
    // is not where the scopes first went wrong.
    for (const auto& value : diagnostics) {
        if (value.severity == diagnostic_severity::error &&
            std::none_of(swallowed.begin(), swallowed.end(), [&](const source_span& span) {
                return contains(span, value.span.begin);
            }) &&
            (!first_error_ || compare_by_source(value, *first_error_))) {
            first_error_ = value;
        }
    }
}

auto parse_recovery::may_cause(const diagnostic& value) const -> bool {
    return dropped_declaration_ || std::ranges::any_of(recovered_, [&](const source_span& span) {
        return contains(span, value.span.begin);
    });
}

auto parse_recovery::keep_causes(std::vector<diagnostic>& diagnostics) const -> void {
    // Text the lexer could not read, other than a directive, leaves the tokens
    // around it incomplete, so after one only the lexical errors are reported. A brace
    // without its match moves the declarations between it and the missing
    // brace into or out of the wrong scope, so after one only the unmatched
    // braces and the first error are reported: that error is where the scopes
    // may first have gone wrong.
    const auto keep_only = [&](auto&& kept) {
        if (std::none_of(diagnostics.begin(), diagnostics.end(), kept)) return;
        diagnostics.erase(
            std::remove_if(diagnostics.begin() + static_cast<std::ptrdiff_t>(first_),
                           diagnostics.end(),
                           [&](const diagnostic& value) { return !kept(value); }),
            diagnostics.end());
    };
    if (std::any_of(diagnostics.begin(), diagnostics.end(),
                    [](const diagnostic& value) { return value.code == lexer_code; })) {
        keep_only(is_lexical_error);
    }
    const auto unmatched_brace = [](const diagnostic& value) {
        return value.code == unterminated_block_code || value.code == unterminated_do_body_code ||
            value.code == unmatched_open_brace_code || value.code == unmatched_close_brace_code;
    };
    if (std::none_of(diagnostics.begin(), diagnostics.end(), unmatched_brace)) return;
    keep_only([&](const diagnostic& value) {
        return unmatched_brace(value) || (first_error_ && !compare_by_source(value, *first_error_) &&
                                          !compare_by_source(*first_error_, value));
    });
}

}
