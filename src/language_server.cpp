#include <cppfrontier/language_server.hpp>
#include <cppfrontier/translator.hpp>

#include <algorithm>
#include <cctype>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "check/runner.hpp"
#include "clang/binder.hpp"
#include "clang/preamble.hpp"
#include "declaration_bindings.hpp"
#include "scope_model.hpp"

namespace cppfrontier {

auto uri_path(std::string_view uri) -> std::string {
    constexpr auto scheme = std::string_view{"file://"};
    if (!uri.starts_with(scheme)) return {};
    uri.remove_prefix(scheme.size());
    // `file://host/path` names `/path`.
    uri.remove_prefix(std::min(uri.find('/'), uri.size()));
    const auto hex = [](char value) -> int {
        if (value >= '0' && value <= '9') return value - '0';
        if (value >= 'a' && value <= 'f') return value - 'a' + 10;
        if (value >= 'A' && value <= 'F') return value - 'A' + 10;
        return -1;
    };
    auto result = std::string{};
    for (auto index = std::size_t{0}; index < uri.size(); ++index) {
        if (uri[index] == '%' && index + 2 < uri.size() && hex(uri[index + 1]) >= 0 &&
            hex(uri[index + 2]) >= 0) {
            result += static_cast<char>(hex(uri[index + 1]) * 16 + hex(uri[index + 2]));
            index += 2;
        }
        else {
            result += uri[index];
        }
    }
    return result;
}

namespace {

auto internal_error(std::string_view what) -> translation_result {
    auto result = translation_result{};
    result.diagnostics.push_back({"internal-error", diagnostic_severity::error, {},
                                  "internal error: " + std::string{what}});
    return result;
}

// The translation of `source`, or an `internal-error` diagnostic for an exception.
auto translate(const std::string& source, const translation_options& options)
    -> translation_result {
    try {
        return translator{}.translate_source(source, options);
    }
    catch (const std::exception& error) {
        return internal_error(error.what());
    }
    catch (...) {
        return internal_error("unknown exception");
    }
}

// Where the source declares `value`: for a generated symbol, the source
// declaration of the same name in the same scope that it replaces, such as an
// `@enum` enumerator or a `@union` alternative, else the nearest enclosing
// source declaration, such as the type a metafunction generated it in.
auto source_declaration(const ir_program& program, const symbol& value) -> const symbol& {
    if (!value.generated) return value;
    for (const auto& candidate : program.symbols) {
        if (!candidate.generated && candidate.parent == value.parent &&
            candidate.name == value.name) {
            return candidate;
        }
    }
    for (const auto* scope = find_symbol(program, value.parent); scope != nullptr;
         scope = find_symbol(program, scope->parent)) {
        if (!scope->generated) return *scope;
    }
    return value;
}

// The key of the file at `path`, the same for each spelling of its path.
auto canonical_path(const std::string& path) -> std::string {
    auto error = std::error_code{};
    const auto absolute = std::filesystem::absolute(path, error);
    auto canonical = std::filesystem::weakly_canonical(absolute, error);
    if (error) canonical = absolute;
    return canonical.lexically_normal().string();
}

// A `file:` URI of the absolute `path`, with the bytes other than letters,
// digits, `/` and `-._~` percent-encoded.
auto file_uri(std::string_view path) -> std::string {
    constexpr auto digits = std::string_view{"0123456789ABCDEF"};
    auto result = std::string{"file://"};
    for (const auto value : path) {
        const auto byte = static_cast<unsigned char>(value);
        if (std::isalnum(byte) != 0 || std::string_view{"/-._~"}.find(value) != std::string_view::npos) {
            result += value;
        }
        else {
            ((result += '%') += digits[byte >> 4]) += digits[byte & 15];
        }
    }
    return result;
}

// Where the source declares `value`, in this document or in an included header.
auto definition_of(const ir_program& program, const symbol& value) -> definition_response {
    const auto& declared = source_declaration(program, value);
    if (!declared.included) return {true, declared.span, {}, {}};
    return {true, declared.header_span, canonical_path(program.header_paths[declared.header]), {}};
}

// What a Cpp2 name or call that Clang bound declares or refers to.
struct fact_target final {
    // The canonical path of the file; empty for the document itself.
    std::string path;
    // Column 0 when only the line is known: the name's column on it.
    source_span span;
    // The declaration's own name, unqualified.
    std::string name;
};

// A Cpp2 name, type or call that Clang bound, in the document.
struct fact_entry final {
    source_span span;
    // The name it spells: the last component of a qualified name, or the
    // callee's name in a call.
    source_span name;
    // A call, which a name inside it is more specific than.
    bool call = false;
    // The name of a declaration, which refers to nothing else.
    bool declares = false;
    std::optional<fact_target> target;
    std::string hover;
};

// What a check found, for the text it checked.
struct check_result final {
    std::vector<std::string> lines;
    // Clang's and the typed checks' diagnostics on the document.
    std::vector<diagnostic> diagnostics;
    // Clang's diagnostics on each lowered header, by its canonical path.
    std::map<std::string, std::vector<diagnostic>> headers;
    std::vector<fact_entry> facts;
    // The lowered headers it read.
    std::vector<clang_file> files;
};

// The lines of `text` as the translator counts them: ended by an LF, a CRLF or a CR.
auto split_lines(std::string_view text) -> std::vector<std::string> {
    auto lines = std::vector<std::string>{};
    for (;;) {
        const auto newline = text.find_first_of("\r\n");
        lines.emplace_back(text.substr(0, newline));
        if (newline == std::string_view::npos) break;
        text.remove_prefix(newline + (text.substr(newline).starts_with("\r\n") ? 2 : 1));
    }
    return lines;
}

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
    const auto old_size = static_cast<line_index>(before.size() - prefix - suffix);
    const auto new_size = static_cast<line_index>(after.size() - prefix - suffix);
    // The source line of the middle's line at `at`.
    const auto line = [&](line_index at) {
        return static_cast<std::uint32_t>(static_cast<line_index>(prefix) + at + 1);
    };
    auto result = line_change{};
    if (old_size == 0 && new_size == 0) return result;
    const auto limit = std::min<line_index>(old_size + new_size, 256);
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

// Source lines [first, last] of declarations.
using line_extents = std::vector<std::pair<std::uint32_t, std::uint32_t>>;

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

// Adds the smallest declaration around each line `hunk` changed in the
// translation's lowered text to `extents`. A deletion touches the lines
// around it.
auto add_touched(const lowered_file& lowered, const line_change::hunk& hunk, line_extents& extents) -> void {
    const auto first = hunk.new_last < hunk.new_first ? std::max<std::uint32_t>(hunk.new_first, 2) - 1 : hunk.new_first;
    const auto last = std::max(hunk.new_first, hunk.new_last);
    for (auto line = first; line <= last; ++line) add_declaration_at(lowered, line, extents);
}

auto within(const line_extents& extents, std::uint32_t line) -> bool {
    return std::ranges::any_of(extents, [&](const auto& extent) {
        return extent.first <= line && line <= extent.second;
    });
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

// `span` moved as `change` moves its lines, or nothing when it touches a changed line.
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

auto moved(fact_entry value, const line_change& change) -> std::optional<fact_entry> {
    const auto span = moved(value.span, change);
    const auto name = moved(value.name, change);
    if (!span || !name) return std::nullopt;
    value.span = *span;
    value.name = *name;
    if (value.target && value.target->path.empty()) {
        const auto target = moved(value.target->span, change);
        if (!target) return std::nullopt;
        value.target->span = *target;
    }
    return value;
}

// The declarations outside `touched` whose results in `before` `change` may
// have made stale: those with a fact whose target in the document begins or
// ends on a changed line, or a diagnostic whose note is on one. When it
// changed more than the inside of a function body that only the function
// depends on (`inside_body`), also those that name a declaration that begins
// in a declaration such a change touched, those with a fact whose target in
// the document overlaps one, as an implicit call's does, and those with a
// diagnostic, which the change may resolve.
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

// `before`'s results moved to the text `change` made from it, outside
// `checked`, which a check of only some bodies of the new text parsed, with
// that check's results, `after`, inside it.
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
    return after;
}

auto passing_name(passing value) -> std::string_view {
    switch (value) {
    case passing::in: return "in";
    case passing::inout: return "inout";
    case passing::out: return "out";
    case passing::move: return "move";
    case passing::forward: return "forward";
    case passing::copy: return "copy";
    }
    return "";
}

// The last component of a qualified name, without template arguments.
auto unqualified(std::string_view name) -> std::string {
    auto depth = 0;
    auto start = std::size_t{0};
    auto end = name.size();
    for (auto at = std::size_t{0}; at < name.size(); ++at) {
        if (name[at] == '<') {
            if (depth++ == 0 && at > start) end = at;
        }
        else if (name[at] == '>') --depth;
        else if (depth == 0 && name.compare(at, 2, "::") == 0) {
            start = at + 2;
            end = name.size();
            ++at;
        }
    }
    return std::string{name.substr(start, end - start)};
}

auto word_character(char value) -> bool {
    return std::isalnum(static_cast<unsigned char>(value)) != 0 || value == '_';
}

// The columns at which `name` is a word in `line`.
auto word_columns(std::string_view line, std::string_view name) -> std::vector<std::uint32_t> {
    auto result = std::vector<std::uint32_t>{};
    for (auto at = line.find(name); !name.empty() && at != std::string_view::npos; at = line.find(name, at + 1)) {
        const auto end = at + name.size();
        if ((at == 0 || !word_character(line[at - 1])) && (end == line.size() || !word_character(line[end]))) {
            result.push_back(static_cast<std::uint32_t>(at + 1));
        }
    }
    return result;
}

// The word at 1-based `column` of `line`.
auto word_at(std::string_view line, std::uint32_t column) -> std::string_view {
    auto end = std::size_t{column == 0 ? 0 : column - 1};
    const auto begin = std::min(end, line.size());
    while (end < line.size() && word_character(line[end])) ++end;
    return line.substr(begin, end - begin);
}

auto line_at(const std::vector<std::string>& lines, std::uint32_t number) -> std::string_view {
    return number >= 1 && number <= lines.size() ? std::string_view{lines[number - 1]} : std::string_view{};
}

// Where `span`, on its first line, spells `name`: the last time for a
// qualified name, else the first; `span` when it does not.
auto spelled(const std::vector<std::string>& lines, source_span span, std::string_view name, bool last)
    -> source_span {
    const auto line = line_at(lines, span.begin.line);
    const auto end = span.end.line == span.begin.line ? span.end.column : static_cast<std::uint32_t>(line.size() + 1);
    auto found = std::optional<std::uint32_t>{};
    for (const auto column : word_columns(line, name)) {
        if (column < span.begin.column || column + name.size() > end) continue;
        found = column;
        if (!last) break;
    }
    if (!found) return span;
    return {{span.begin.line, *found}, {span.begin.line, *found + static_cast<std::uint32_t>(name.size())}};
}

// The facts of the Cpp2 names, types and calls of a document that Clang bound.
class fact_reader final {
public:
    fact_reader(const clang_facts& known, const std::vector<std::string>& lines, std::string document,
                std::vector<std::string> headers)
        : known_{known}, lines_{lines}, document_{std::move(document)}, headers_{std::move(headers)} {}

    auto entries() const -> std::vector<fact_entry> {
        auto result = std::vector<fact_entry>{};
        for (const auto& node : known_.nodes()) {
            if (node.file != 0) continue;
            if (auto entry = entry_of(node)) result.push_back(std::move(*entry));
        }
        return result;
    }

private:
    // The text of `node` in `context`, and what it refers to.
    auto describe(const cpp2_ref& node, context_id context) const -> std::pair<std::string, std::optional<decl_ref>> {
        const auto type = known_.type_of(node, context);
        if (node.kind == node_kind::call) {
            const auto callee = known_.callee(node, context);
            if (!callee) return {};
            auto text = known_.decl(callee->function).qualified_name + ": (";
            for (auto index = std::size_t{0}; index < callee->parameters.size(); ++index) {
                if (index > 0) text += ", ";
                text += std::string{passing_name(callee->parameters[index])} + " " +
                        known_.type(callee->parameter_types[index]).cpp2;
            }
            text += ")";
            if (type) text += " -> " + known_.type(*type).cpp2;
            return {text, callee->function};
        }
        const auto declaration = known_.declaration(node, context);
        if (declaration) {
            auto text = known_.decl(*declaration).qualified_name;
            // Not a placeholder such as a member function's `<bound member function type>`.
            // Nor a type's own name.
            if (type && !known_.type(*type).cpp2.starts_with('<') && known_.type(*type).cpp2 != text) {
                text += ": " + known_.type(*type).cpp2;
            }
            return {text, declaration};
        }
        // A written type, such as `int`; a member's `.` has no text.
        const auto& bindings = known_.bindings(node);
        const auto written = std::ranges::all_of(bindings, [](const binding& value) {
            return value.source == binding_source::type;
        });
        if (type && written && node.kind != node_kind::member) return {known_.type(*type).cpp2, std::nullopt};
        return {};
    }

    auto entry_of(const cpp2_ref& node) const -> std::optional<fact_entry> {
        switch (node.kind) {
        case node_kind::name:
        case node_kind::member:
        case node_kind::type:
        case node_kind::capture:
        case node_kind::call: break;
        default: return std::nullopt;
        }
        const auto& bindings = known_.bindings(node);
        auto entry = fact_entry{.span = node.span, .call = node.kind == node_kind::call};
        const auto declaration = std::ranges::any_of(bindings, [](const binding& value) {
            return value.source == binding_source::declaration;
        });
        auto [text, referred] = describe(node, pattern_context);
        // A dependent name of a template's pattern: what each instantiation says.
        if (text.empty() || !known_.type_of(node, pattern_context)) {
            auto contexts = std::vector<context_id>{};
            for (const auto& value : bindings) {
                if (value.context != pattern_context && std::ranges::find(contexts, value.context) == contexts.end()) {
                    contexts.push_back(value.context);
                }
            }
            std::ranges::sort(contexts);
            for (const auto context : contexts) {
                auto [instantiated, found] = describe(node, context);
                if (instantiated.empty()) continue;
                if (!referred) referred = found;
                if (!text.empty()) text += "\n";
                text += "in " + known_.context_name(context) + ": " + instantiated;
            }
        }
        if (text.empty()) return std::nullopt;
        entry.hover = std::move(text);
        if (referred) entry.target = target_of(known_.decl(*referred));
        // A name declares what it binds when it is within the declaration.
        entry.declares = declaration && (!entry.target || (entry.target->path.empty() &&
            entry.target->span.begin <= entry.span.begin && entry.span.begin <= entry.target->span.end));
        entry.name = entry.target ? spelled(lines_, entry.span, entry.target->name, !entry.call) : entry.span;
        return entry;
    }

    auto target_of(const decl_info& declaration) const -> std::optional<fact_target> {
        auto result = fact_target{.name = unqualified(declaration.qualified_name)};
        if (declaration.cpp2) {
            const auto file = declaration.cpp2->file;
            if (file > headers_.size()) return std::nullopt;
            result.path = file == 0 ? std::string{} : headers_[file - 1];
            result.span = declaration.cpp2->span;
            return result;
        }
        if (declaration.file.empty() || declaration.line == 0) return std::nullopt;
        result.path = canonical_path(declaration.file);
        if (result.path == document_) result.path.clear();
        result.span = {{declaration.line, 0}, {declaration.line, 0}};
        return result;
    }

    const clang_facts& known_;
    const std::vector<std::string>& lines_;
    std::string document_;
    // The canonical path of each lowered header.
    std::vector<std::string> headers_;
};

// A key that each mention of one declaration shares, in every document.
auto target_key(const fact_target& target, const std::string& document) -> std::string {
    return (target.path.empty() ? document : target.path) + ":" + std::to_string(target.span.begin.line) + ":" +
           target.name;
}

// The innermost entry at `position`: a name before a call around it.
auto entry_at(const std::vector<fact_entry>& entries, source_position position) -> const fact_entry* {
    const fact_entry* result = nullptr;
    for (const auto& entry : entries) {
        if (position < entry.span.begin || entry.span.end < position) continue;
        if (result == nullptr || (result->call && !entry.call) ||
            (result->call == entry.call && result->span.begin <= entry.span.begin && entry.span.end <= result->span.end)) {
            result = &entry;
        }
    }
    // A qualifier of a qualified name, which Clang binds only as part of it.
    if (result != nullptr && !result->call && std::ranges::any_of(entries, [&](const fact_entry& other) {
            return &other != result && !other.call && result->span.begin <= other.span.begin &&
                   other.span.end <= result->span.end && other.span != result->span &&
                   (position < other.span.begin || other.span.end < position);
        })) {
        return nullptr;
    }
    return result;
}

// A guard for a lowered header that each of its paths spells the same.
auto lowered_header_guard(const std::string& path) -> std::string {
    constexpr auto digits = std::string_view{"0123456789ABCDEF"};
    auto value = std::hash<std::string>{}(path);
    auto result = std::string{"CPPFRONTIER_LSP_"};
    for (auto index = 0; index < 16; ++index, value >>= 4) result += digits[value & 15];
    return result + "_CPP2";
}

auto session_options(const translation_options& options) -> clang_session_options {
    auto result = clang_session_options{.standard = options.standard,
                                        .standard_library = options.standard_library};
    // The precompiled runtime has exceptions and RTTI.
    result.precompiled_runtime = options.exceptions && options.rtti;
    if (!options.exceptions) result.extra_arguments.emplace_back("-fno-exceptions");
    if (!options.rtti) result.extra_arguments.emplace_back("-fno-rtti");
    for (const auto& directory : options.include_directories) {
        result.extra_arguments.push_back("-I" + std::filesystem::absolute(directory).string());
    }
    return result;
}

}
using definitions = std::vector<std::pair<source_span, std::optional<definition_response>>>;

// What the translator's name table finds that its references do not give: a
// name that an inspect alternative or a for-comprehension binds, which has no
// symbol. Such a name defines itself.
auto bound_definitions(const translation_result& translated, const std::string& source) -> definitions {
    const auto& program = translated.program;
    const auto text = source_text::from_bytes(source, translated.options.experiments);
    const auto scopes = scope_model{program};
    const auto names = name_table{program, scopes, translated.tokens, &text};
    auto result = definitions{};
    for (const auto& name : names.all()) {
        if (name.found != nullptr && name.found->is_expression_binding) {
            const auto declares = name.found->span.begin == name.span.begin;
            result.emplace_back(name.span, declares ? std::nullopt
                                : std::optional{definition_response{true, name.found->span, {}, {}}});
        }
    }
    return result;
}

// What the translator's name lookup finds that the name at `position`
// refers to. A member's name, after a `.`, needs its object's type, which
// Clang alone knows.
auto name_lookup(const ir_program& program, const std::vector<std::string>& lines, source_position position)
    -> definition_response {
    const auto key = [](source_position at) { return std::pair{at.line, at.column}; };
    const auto contains = [&](const source_span& span) {
        return !(key(position) < key(span.begin) || key(span.end) < key(position));
    };
    // The innermost reference at `position`, such as `a` in `a::b`.
    const symbol_reference* innermost = nullptr;
    for (const auto& reference : program.references) {
        if (!contains(reference.span)) continue;
        if (innermost == nullptr || key(innermost->span.begin) < key(reference.span.begin) ||
            key(reference.span.end) < key(innermost->span.end)) {
            innermost = &reference;
        }
    }
    if (innermost == nullptr) return {};
    const auto line = line_at(lines, innermost->span.begin.line);
    const auto before = line.substr(0, std::min<std::size_t>(innermost->span.begin.column - 1, line.size()));
    const auto last = before.find_last_not_of(" \t");
    if (last != std::string_view::npos && before[last] == '.') return {};
    const auto* symbol = find_symbol(program, innermost->symbol);
    return symbol != nullptr ? definition_of(program, *symbol) : definition_response{};
}

// The source declaration of `target`'s name within its declaration, or,
// when only its line is known, in a declaration beginning on that line: the
// last before `position`, else the first.
auto written_declaration(const ir_program& program, const fact_target& target, source_position position)
    -> const symbol* {
    const auto line_only = target.span.begin.column == 0;
    const auto within = [&](const symbol& value) {
        if (!line_only) return target.span.begin <= value.span.begin && value.span.begin <= target.span.end;
        for (const auto* scope = &value; scope != nullptr; scope = find_symbol(program, scope->parent)) {
            if (scope->span.begin.line == target.span.begin.line) return true;
        }
        return false;
    };
    const symbol* result = nullptr;
    for (const auto& value : program.symbols) {
        if (value.name != target.name || value.included || !within(value)) continue;
        if (result == nullptr ||
            (value.span.begin <= position && (position < result->span.begin || result->span.begin < value.span.begin))) {
            result = &value;
        }
    }
    return result;
}

struct language_server::state final {
    struct document final {
        std::uint64_t version = 0;
        std::string source;
        std::vector<std::string> lines;
        // The path of a `file:` URI's document, and the paths its
        // translation looked for headers at, each as `canonical_path` gives it.
        std::string path;
        std::vector<std::string> headers;
        translation_result translation;
        document_symbols symbols;
        definitions bound;
        // The lowered `.h2` headers the translation includes, which Clang
        // reads in place of their `.h` files, and their canonical paths.
        std::vector<lowered_file> lowered_headers;
        std::vector<clang_file> files;
        std::vector<std::string> header_paths;
        // Whether the translation, and those of its headers, have no errors.
        bool checkable = false;
        // Whether the translation is not checked yet, and whether its last
        // check parsed only the bodies it changed.
        bool unchecked = false;
        bool partial = false;
        // The pending check: how the text changed since the last check, and
        // the declarations whose bodies it parses, unless `whole`.
        line_change change;
        line_extents touched;
        bool whole = true;
        // What the last check found, for the text it checked.
        std::optional<check_result> checked;
        // Clang's diagnostics and facts on the current text: the last
        // check's, outside what changed since.
        std::vector<diagnostic> clang_diagnostics;
        std::vector<fact_entry> facts;
        std::unique_ptr<document_checker> checker;
    };
    // The translation of a header with the text it was translated from.
    struct header final {
        std::string text;
        translation_result translated;
    };

    translation_options options;
    std::unique_ptr<clang_session> session;
    std::map<std::string, document> documents;
    std::map<std::string, header> headers;

    // The URI of the open document at `path`, else its `file:` URI.
    auto uri_of(const std::string& path) const -> std::string {
        const auto open = std::ranges::find(documents, path,
            [](const auto& value) -> const std::string& { return value.second.path; });
        return open != documents.end() ? open->first : file_uri(path);
    }

    // The text of the header at canonical `path`: an open document's, else the file's.
    auto header_text(const std::string& path) const -> std::optional<std::string> {
        for (const auto& [uri, open] : documents) {
            if (open.path == path) return open.source;
        }
        auto input = std::ifstream{path, std::ios::binary};
        if (!input) return std::nullopt;
        auto text = std::ostringstream{};
        text << input.rdbuf();
        return text.str();
    }

    // Translates the headers `value` includes for Clang, as the command line does.
    auto lower_headers(document& value) -> bool {
        value.lowered_headers.clear();
        value.files.clear();
        value.header_paths.clear();
        for (const auto& included : value.translation.headers) {
            const auto path = canonical_path(included);
            auto text = header_text(path);
            if (!text) return false;
            auto& cached = headers[path];
            if (cached.text != *text || cached.translated.lowered.main.text.empty()) {
                auto header_options = options;
                header_options.source_path = path;
                header_options.header_guard = lowered_header_guard(path);
                cached = {*text, translate(*text, header_options)};
            }
            if (cached.translated.has_errors()) return false;
            auto& file = value.lowered_headers.emplace_back(cached.translated.lowered.main);
            const auto absolute = std::filesystem::absolute(included).string();
            file.path = absolute.substr(0, absolute.size() - 1);
            for (auto& range : file.map) range.node.file = static_cast<std::uint32_t>(value.lowered_headers.size());
            value.files.push_back({file.path, cached.translated.cpp1});
            value.header_paths.push_back(path);
        }
        return true;
    }

    // Diagnostics Clang reported with no place in the translation.
    static auto placed(const clang_diagnostic& value, const std::string& path) -> diagnostic {
        const auto error = value.severity >= clang_severity::error;
        auto result = diagnostic{.code = error ? "compiler-error" : "compiler-warning",
                                 .severity = error ? diagnostic_severity::error : diagnostic_severity::warning,
                                 .message = value.message};
        if (!value.file.empty() && value.line > 0 && canonical_path(value.file) == path) {
            result.span.begin = result.span.end = {value.line, std::max<std::uint32_t>(value.column, 1)};
        }
        else if (!value.file.empty()) {
            result.message = value.file + ":" + std::to_string(value.line) + ":" + std::to_string(value.column) +
                             ": " + result.message;
        }
        return result;
    }

    static auto lowered_unit_of(const document& value) -> lowered_unit {
        const auto& lowered = value.translation.lowered;
        return {.main = lowered.main, .headers = value.lowered_headers, .runtime_headers = lowered.runtime_headers,
                .rules = lowered.rules};
    }

    // The translation of `dir/x.cpp2` is `dir/x.cpp`, which includes the headers beside it.
    static auto main_path(const document& value) -> std::string {
        return value.path.ends_with('2') ? value.path.substr(0, value.path.size() - 1)
            : value.path.empty()         ? (std::filesystem::current_path() / "untitled.cpp").string()
                                         : value.path + ".cpp";
    }

    // Checks `value` with Clang: every body when `whole`, else those of the
    // declarations its pending change touched, until `stop`. Returns the
    // URIs whose diagnostics it may change.
    auto check(const std::string& uri, document& value, bool whole, const std::function<bool()>& stop = {})
        -> std::vector<std::string> {
        if (!session) session = std::make_unique<clang_session>(session_options(options));
        if (!value.checker) value.checker = std::make_unique<document_checker>(*session);
        const auto& translation = value.translation;
        const auto unit = lowered_unit_of(value);
        auto result = check_result{.lines = value.lines, .files = value.files};
        auto typed = std::vector<diagnostic>{};
        auto header_typed = std::vector<std::vector<diagnostic>>(value.header_paths.size());
        // The typed checks of the document, and of its headers when every
        // body is parsed.
        const auto analyze = [&](const clang_facts& known) {
            result.facts = fact_reader{known, value.lines, value.path, value.header_paths}.entries();
            auto results = std::vector<const translation_result*>{&translation};
            for (const auto& path : value.header_paths) results.push_back(&headers.at(path).translated);
            auto facts = std::vector<file_facts>{};
            facts.reserve(results.size());
            auto unit = unit_files{.all = known, .files = {}};
            for (std::uint32_t file = 0; file < results.size(); ++file) {
                unit.files.push_back({results[file]->program, facts.emplace_back(known, file)});
            }
            for (std::uint32_t file = 0; file < (whole ? results.size() : 1); ++file) {
                const auto& checked = *results[file];
                if (!has_checks(check_phase::typed, checked.options)) continue;
                const auto scopes = scope_model{checked.program};
                run_checks(check_phase::typed,
                           {checked.program, scopes, checked.tokens, checked.options, &facts[file], &unit},
                           file == 0 ? typed : header_typed[file - 1]);
            }
        };
        const auto main = main_path(value);
        // No body at all is { 0, 0 }.
        auto bodies = whole ? line_extents{} : value.touched;
        if (!whole && bodies.empty()) bodies.emplace_back(0, 0);
        auto checked = value.checker->check(unit, main, value.files,
                                            {.bodies = bodies, .analyze = analyze, .stop = stop});
        if (!checked) return {};
        auto& compiled = *checked;
        result.diagnostics = std::move(compiled.diagnostics);
        drop_restated(result.diagnostics, typed);
        result.diagnostics.insert(result.diagnostics.end(), typed.begin(), typed.end());
        for (const auto& other : compiled.elsewhere) result.diagnostics.push_back(placed(other, value.path));
        std::stable_sort(result.diagnostics.begin(), result.diagnostics.end(), compare_by_source);
        compiled.headers.resize(value.header_paths.size());
        for (auto index = std::size_t{0}; index < value.header_paths.size(); ++index) {
            auto& list = compiled.headers[index];
            drop_restated(list, header_typed[index]);
            list.insert(list.end(), header_typed[index].begin(), header_typed[index].end());
            std::stable_sort(list.begin(), list.end(), compare_by_source);
            if (!list.empty()) result.headers[value.header_paths[index]] = std::move(list);
        }
        if (!whole && value.checked) result = merged(*value.checked, value.change, bodies, std::move(result));
        auto changed = std::vector<std::string>{uri};
        const auto add_headers = [&](const check_result& checked) {
            for (const auto& [path, list] : checked.headers) {
                if (auto header = uri_of(path); std::ranges::find(changed, header) == changed.end()) {
                    changed.push_back(std::move(header));
                }
            }
        };
        if (value.checked) add_headers(*value.checked);
        add_headers(result);
        value.clang_diagnostics = result.diagnostics;
        value.facts = result.facts;
        value.checked = std::move(result);
        value.unchecked = false;
        value.partial = !whole;
        return changed;
    }
};

language_server::language_server() : language_server(translation_options{}) {}

language_server::language_server(translation_options options) : state_{std::make_unique<state>()} {
    state_->options = std::move(options);
}

language_server::language_server(language_server&&) noexcept = default;
auto language_server::operator=(language_server&&) noexcept -> language_server& = default;
language_server::~language_server() = default;

auto language_server::open_document(const document_request& request) -> document_symbols {
    auto symbols = translate_document(request);
    check_document(request.uri);
    recheck_document(request.uri);
    return symbols;
}

auto language_server::translate_document(const document_request& request) -> document_symbols {
    auto& documents = state_->documents;
    auto options = state_->options;
    const auto path = uri_path(request.uri);
    if (!path.empty()) options.source_path = canonical_path(path);
    // A header that is open is read from its text. Each path looked at is
    // kept, so that opening a header there translates this document again.
    auto searched = std::vector<std::string>{};
    options.read_file = [&documents, uri = request.uri, &searched](const std::string& header)
        -> std::optional<std::string> {
        const auto key = canonical_path(header);
        searched.push_back(key);
        for (const auto& [other, open] : documents) {
            if (other != uri && !open.path.empty() && open.path == key) return open.source;
        }
        return std::nullopt;
    };
    auto translated = translate(request.source, options);
    auto& document = documents[request.uri];
    document.version = request.version;
    document.source = request.source;
    document.lines = split_lines(request.source);
    document.path = path.empty() ? std::string{} : canonical_path(path);
    document.headers = std::move(searched);
    document.translation = std::move(translated);
    document.symbols = document_symbols{.version = request.version, .symbols = {}};
    // The names the source declares: not block scopes, function expressions,
    // or what a metafunction or the translator generates.
    for (const auto& value : document.translation.program.symbols) {
        if (value.id != invalid_symbol && !value.generated && !value.included &&
            !value.name.empty() &&
            !value.name.starts_with(generated_name_prefix)) {
            document.symbols.symbols.push_back({value.name, value.id, value.kind, value.span});
        }
    }
    // In source order, which a function expression's parameters, declared
    // after the declarations that enclose it, would not follow.
    std::ranges::stable_sort(document.symbols.symbols, {}, [](const auto& value) {
        return std::pair{value.span.begin.line, value.span.begin.column};
    });
    try {
        document.bound = bound_definitions(document.translation, request.source);
    }
    catch (...) {
        document.bound.clear();
    }
    document.checkable = !document.translation.has_errors() && state_->lower_headers(document);
    document.clang_diagnostics.clear();
    document.facts.clear();
    document.unchecked = document.checkable;
    if (!document.checkable) return document.symbols;
    // Clang's results that the change leaves in place stand until the check.
    const auto& checked = document.checked;
    const auto same_files = checked && std::ranges::equal(checked->files, document.files,
        [](const clang_file& a, const clang_file& b) { return a.path == b.path && a.text == b.text; });
    document.change = checked ? changed_lines(checked->lines, document.lines) : line_change{};
    // A large edit is checked whole, as other declarations refer into it.
    document.whole = !same_files || document.change.large;
    document.touched.clear();
    if (checked) {
        auto edited = line_extents{};
        if (!document.whole) {
            const auto& translation = document.translation;
            for (const auto& hunk : document.change.hunks) add_touched(translation.lowered.main, hunk, edited);
            const auto dependents = dependent_declarations(*checked, document.change, translation, edited);
            document.touched = edited;
            document.touched.insert(document.touched.end(), dependents.begin(), dependents.end());
            // After an edit of a declaration, which mostly leaves the
            // declarations' preamble out of date, a check of the bodies of more
            // than a quarter of the lines takes more than half as long as a
            // whole check, which is then made instead.
            const auto covered = std::ranges::count_if(std::views::iota(std::size_t{1}, document.lines.size() + 1),
                [&](std::size_t line) { return within(document.touched, static_cast<std::uint32_t>(line)); });
            if (!dependents.empty() && static_cast<std::size_t>(covered) * 4 > document.lines.size()) {
                document.whole = true;
                document.touched.clear();
            }
        }
        // The declarations that depend on the edit keep their results until the check.
        auto carried = merged(*checked, document.change, edited, {});
        document.clang_diagnostics = std::move(carried.diagnostics);
        document.facts = std::move(carried.facts);
    }
    // The same text with the same headers needs no check.
    if (!document.whole && document.change.hunks.empty()) {
        document.unchecked = false;
        document.clang_diagnostics = checked->diagnostics;
        document.facts = checked->facts;
    }
    return document.symbols;
}

auto language_server::check_document(const std::string& uri) -> std::vector<std::string> {
    const auto found = state_->documents.find(uri);
    if (found == state_->documents.end() || !found->second.unchecked) return {};
    return state_->check(uri, found->second, found->second.whole);
}

auto language_server::check_pending(const std::string& uri) const -> bool {
    const auto found = state_->documents.find(uri);
    return found != state_->documents.end() && found->second.unchecked;
}

auto language_server::recheck_document(const std::string& uri, const std::function<bool()>& stop)
    -> std::vector<std::string> {
    if (!recheck_pending(uri)) return {};
    return state_->check(uri, state_->documents.at(uri), true, stop);
}

auto language_server::prepare_document(const std::string& uri, std::function<void()> before) -> void {
    if (!prepare_pending(uri)) return;
    auto& value = state_->documents.at(uri);
    value.checker->prepare(state::lowered_unit_of(value), state::main_path(value), value.files, std::move(before));
}

auto language_server::preparing(const std::string& uri) const -> bool {
    const auto found = state_->documents.find(uri);
    return found != state_->documents.end() && found->second.checker && found->second.checker->preparing();
}

auto language_server::last_preamble(const std::string& uri) const -> check_preamble {
    const auto found = state_->documents.find(uri);
    return found != state_->documents.end() && found->second.checker ? found->second.checker->last_preamble()
                                                                      : check_preamble::none;
}

auto language_server::finish_preparing(const std::string& uri) -> void {
    const auto found = state_->documents.find(uri);
    if (found != state_->documents.end() && found->second.checker) found->second.checker->finish_preparing();
}

auto language_server::prepare_pending(const std::string& uri) const -> bool {
    const auto found = state_->documents.find(uri);
    return found != state_->documents.end() && found->second.checkable && !found->second.unchecked &&
           found->second.checker && found->second.checker->prepare_pending();
}

auto language_server::recheck_pending(const std::string& uri) const -> bool {
    const auto found = state_->documents.find(uri);
    return found != state_->documents.end() && found->second.checkable && !found->second.unchecked &&
           found->second.partial;
}

auto language_server::dependents(const std::string& uri) const -> std::vector<std::string> {
    auto result = std::vector<std::string>{};
    const auto& documents = state_->documents;
    const auto found = documents.find(uri);
    const auto file = uri_path(uri);
    const auto path = found != documents.end() ? found->second.path
        : file.empty() ? std::string{} : canonical_path(file);
    if (path.empty()) return result;
    for (const auto& [other, open] : documents) {
        if (other != uri && std::ranges::find(open.headers, path) != open.headers.end()) {
            result.push_back(other);
        }
    }
    return result;
}

auto language_server::document_text(const std::string& uri) const
    -> std::optional<std::pair<std::uint64_t, std::string>> {
    const auto found = state_->documents.find(uri);
    if (found == state_->documents.end()) return std::nullopt;
    return std::pair{found->second.version, found->second.source};
}

auto language_server::close_document(const std::string& uri) -> std::vector<std::string> {
    auto result = std::vector<std::string>{};
    const auto found = state_->documents.find(uri);
    if (found == state_->documents.end()) return result;
    auto paths = std::vector<std::string>{};
    if (found->second.checked) {
        for (const auto& [path, list] : found->second.checked->headers) paths.push_back(path);
    }
    state_->documents.erase(found);
    for (const auto& path : paths) result.push_back(state_->uri_of(path));
    return result;
}

auto language_server::symbols(const std::string& uri) const -> const document_symbols& {
    static const auto empty = document_symbols{};
    const auto found = state_->documents.find(uri);
    return found != state_->documents.end() ? found->second.symbols : empty;
}

auto language_server::diagnostics(const std::string& uri, std::uint64_t version) const
    -> std::vector<diagnostic> {
    auto result = std::vector<diagnostic>{};
    const auto found = state_->documents.find(uri);
    auto path = std::string{};
    if (found != state_->documents.end()) {
        if (found->second.version != version) return {};
        result = found->second.translation.diagnostics;
        result.insert(result.end(), found->second.clang_diagnostics.begin(), found->second.clang_diagnostics.end());
        path = found->second.path;
    }
    else if (const auto file = uri_path(uri); !file.empty()) {
        path = canonical_path(file);
    }
    // What Clang reported in it as a header of the open documents.
    if (!path.empty()) {
        for (const auto& [other, open] : state_->documents) {
            if (other == uri || !open.checked) continue;
            const auto header = open.checked->headers.find(path);
            if (header == open.checked->headers.end()) continue;
            for (const auto& value : header->second) {
                const auto same = [&](const diagnostic& known) {
                    return known.span == value.span && known.code == value.code && known.message == value.message;
                };
                if (std::ranges::none_of(result, same)) result.push_back(value);
            }
        }
    }
    std::stable_sort(result.begin(), result.end(), compare_by_source);
    return result;
}

auto language_server::goto_definition(const std::string& uri, std::uint64_t version,
                                      source_position position) const -> definition_response {
    const auto found = state_->documents.find(uri);
    if (found == state_->documents.end() || found->second.version != version) return {};
    const auto& document = found->second;
    // A definition in another file is in the first open document at its path, if one is.
    const auto located = [&](definition_response definition) {
        if (!definition.path.empty()) definition.uri = state_->uri_of(definition.path);
        return definition;
    };
    const auto& program = document.translation.program;
    for (const auto& [use, definition] : document.bound) {
        if (use.begin <= position && position <= use.end) return definition ? located(*definition) : definition_response{};
    }
    // What Clang found that the name refers to.
    if (const auto* entry = entry_at(document.facts, position)) {
        if (entry->declares) return {};
        if (entry->target) {
            auto target = *entry->target;
            auto header = target.path.empty() ? std::vector<std::string>{}
                : split_lines(state_->header_text(target.path).value_or(""));
            // Columns do not count a byte order mark.
            if (!header.empty() && header.front().starts_with("\xEF\xBB\xBF")) header.front().erase(0, 3);
            const auto& lines = target.path.empty() ? document.lines : header;
            const auto line = line_at(lines, target.span.begin.line);
            // A declaration whose node does not begin with its name, as a
            // member's after `public`, is the source declaration of its name.
            if (target.path.empty() &&
                (target.span.begin.column == 0 || word_at(line, target.span.begin.column) != target.name)) {
                if (const auto* written = written_declaration(program, target, position)) {
                    return located(definition_of(program, *written));
                }
            }
            // Else it is its name on its first line.
            const auto columns = word_columns(line, target.name);
            const auto after = std::ranges::find_if(columns, [&](std::uint32_t column) {
                return column >= target.span.begin.column;
            });
            if (target.span.begin.column == 0) target.span.begin.column = columns.empty() ? 1 : columns.front();
            else if (word_at(line, target.span.begin.column) != target.name && after != columns.end()) {
                target.span.begin.column = *after;
            }
            auto end = target.span.begin;
            if (word_at(line, end.column) == target.name) end.column += static_cast<std::uint32_t>(target.name.size());
            return located({true, {target.span.begin, end}, target.path, {}});
        }
    }
    return located(name_lookup(program, document.lines, position));
}

auto language_server::hover(const std::string& uri, std::uint64_t version, source_position position) const
    -> hover_response {
    const auto found = state_->documents.find(uri);
    if (found == state_->documents.end() || found->second.version != version) return {};
    const auto& facts = found->second.facts;
    const auto* entry = entry_at(facts, position);
    if (entry == nullptr) return {};
    // A function's name says what its call does.
    if (!entry->call && entry->target) {
        const auto call = std::ranges::find_if(facts, [&](const fact_entry& other) {
            return other.call && other.target && other.span.begin <= entry->span.begin &&
                   entry->span.end <= other.span.end && other.name == entry->name &&
                   target_key(*other.target, {}) == target_key(*entry->target, {});
        });
        if (call != facts.end()) return {true, entry->span, call->hover};
    }
    return {true, entry->span, entry->hover};
}

auto language_server::references(const std::string& uri, std::uint64_t version, source_position position,
                                 bool declaration) const -> std::vector<location_response> {
    auto result = std::vector<location_response>{};
    const auto found = state_->documents.find(uri);
    if (found == state_->documents.end() || found->second.version != version) return result;
    const auto* entry = entry_at(found->second.facts, position);
    if (entry == nullptr || !entry->target) return result;
    const auto self = [](const std::string& other, const state::document& open) {
        return open.path.empty() ? other : open.path;
    };
    const auto wanted = target_key(*entry->target, self(uri, found->second));
    for (const auto& [other, open] : state_->documents) {
        for (const auto& value : open.facts) {
            if (!value.target || (value.declares && !declaration) ||
                target_key(*value.target, self(other, open)) != wanted) {
                continue;
            }
            const auto same = [&](const location_response& known) {
                return known.uri == other && known.span == value.name;
            };
            if (std::ranges::none_of(result, same)) result.push_back({other, {}, value.name});
        }
    }
    if (declaration) {
        const auto definition = entry->declares ? definition_response{} : goto_definition(uri, version, position);
        if (definition.found) {
            const auto at = definition.uri.empty() ? uri : definition.uri;
            const auto overlaps = std::ranges::any_of(result, [&](const location_response& known) {
                return known.uri == at && known.span.begin <= definition.span.begin &&
                       definition.span.begin <= known.span.end;
            });
            if (!overlaps) result.push_back({at, definition.path, definition.span});
        }
    }
    std::ranges::sort(result, {}, [](const location_response& value) {
        return std::tuple{value.uri, value.span.begin, value.span.end};
    });
    return result;
}

auto language_server::memory(const std::string& uri) const -> std::size_t {
    const auto found = state_->documents.find(uri);
    if (found == state_->documents.end()) return 0;
    const auto& document = found->second;
    auto bytes = document.checker ? document.checker->preamble_size() : std::size_t{0};
    const auto diagnostics = [](const std::vector<diagnostic>& values) {
        auto total = std::size_t{0};
        for (const auto& value : values) {
            total += sizeof(value) + value.code.size() + value.message.size();
            for (const auto& note : value.notes) total += sizeof(note) + note.message.size();
        }
        return total;
    };
    const auto facts = [](const std::vector<fact_entry>& values) {
        auto total = std::size_t{0};
        for (const auto& value : values) {
            total += sizeof(value) + value.hover.size();
            if (value.target) total += value.target->path.size() + value.target->name.size();
        }
        return total;
    };
    bytes += facts(document.facts) + diagnostics(document.clang_diagnostics);
    if (document.checked) {
        bytes += facts(document.checked->facts) + diagnostics(document.checked->diagnostics);
        for (const auto& line : document.checked->lines) bytes += sizeof(line) + line.size();
        for (const auto& [path, values] : document.checked->headers) bytes += diagnostics(values);
    }
    // The lowered text a later check reads.
    const auto& lowered = document.translation.lowered.main;
    bytes += lowered.text.size() + lowered.map.size() * sizeof(lowered_range) +
             lowered.lines.size() * sizeof(line_mark);
    for (const auto& header : document.lowered_headers) {
        bytes += header.text.size() + header.map.size() * sizeof(lowered_range);
    }
    return bytes;
}
}
