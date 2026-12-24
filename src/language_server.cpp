#include <cppfrontier/language_server.hpp>
#include <cppfrontier/pipeline.hpp>
#include <cppfrontier/token.hpp>
#include <cppfrontier/translator.hpp>

#include <algorithm>
#include <cctype>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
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
#include "parser_context.hpp"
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
                                  internal_error_message(what)});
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

// The type of a fact: in Cpp2, and the class whose objects values of it
// are, by `clang_facts::class_key`, if any.
struct fact_type final {
    std::string name;
    std::string class_key;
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
    // Whether the instantiations of a template's dependent name refer to
    // different declarations, of which `target` is the first's.
    bool several = false;
    // Whether its type is a class that Cpp2 code does not declare, whose
    // members are not known here, or is not known.
    bool foreign_type = false;
    std::optional<fact_target> target;
    std::string hover;
    // Its type, shared by the entries of a check with the type; null when
    // it is not known.
    std::shared_ptr<const fact_type> type;
    // The signature of a call's function, when it is known in the pattern.
    std::shared_ptr<const signature> called;
};

// The members of a class, for completion and signature help.
using member_list = std::vector<class_member>;

// What a check found, for the text it checked.
struct check_result final {
    std::vector<std::string> lines;
    // Clang's and the typed checks' diagnostics on the document.
    std::vector<diagnostic> diagnostics;
    // Clang's diagnostics on each lowered header, by its canonical path.
    std::map<std::string, std::vector<diagnostic>> headers;
    std::vector<fact_entry> facts;
    // The facts of each lowered header, by its canonical path, from the last
    // check that parsed every body.
    std::map<std::string, std::vector<fact_entry>> header_facts;
    // The members of each class that a fact's `class_key` names.
    std::map<std::string, std::shared_ptr<const member_list>> members;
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

// The lines of a header's `text`, whose columns do not count a byte order mark.
auto header_lines_of(std::string_view text) -> std::vector<std::string> {
    auto lines = split_lines(text);
    if (lines.front().starts_with("\xEF\xBB\xBF")) lines.front().erase(0, 3);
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
    after.header_facts = before.header_facts;
    for (const auto& [key, members] : before.members) after.members.try_emplace(key, members);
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

// The facts of the Cpp2 names, types and calls of a document, and of its
// lowered headers, that Clang bound.
// The signature of `name` with `parameters`, the first `skipped` of which the
// call's parentheses do not give.
auto signature_with(const std::string& name, const std::vector<std::string>& parameters, const std::string& result,
                    std::size_t skipped) -> signature {
    auto value = signature{.label = name + ": ("};
    for (auto index = std::size_t{0}; index < parameters.size(); ++index) {
        if (index > 0) value.label += ", ";
        const auto begin = value.label.size();
        value.label += parameters[index];
        if (index >= skipped) value.parameters.emplace_back(begin, value.label.size());
    }
    value.variadic = !value.parameters.empty() && parameters.back().find("...:") != std::string::npos;
    value.label += ")";
    if (!result.empty()) value.label += " -> " + result;
    return value;
}

class fact_reader final {
public:
    // `lines` holds the lines of each file: the document's, then each header's.
    fact_reader(const clang_facts& known, std::vector<const std::vector<std::string>*> lines, std::string document,
                std::vector<std::string> headers)
        : known_{known}, lines_{std::move(lines)}, document_{std::move(document)}, headers_{std::move(headers)} {}

    // The entries of each file whose lines it holds: the document's, then
    // each header's. A target in the file itself has an empty path.
    auto entries() const -> std::vector<std::vector<fact_entry>> {
        auto result = std::vector<std::vector<fact_entry>>(lines_.size());
        for (const auto& node : known_.nodes()) {
            if (node.file >= lines_.size()) continue;
            if (auto entry = entry_of(node)) result[node.file].push_back(std::move(*entry));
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

    auto called(const cpp2_ref& node, const callee_info& callee) const -> std::shared_ptr<const signature> {
        const auto& function = known_.decl(callee.function);
        const auto at = spelled(*lines_[node.file], node.span, unqualified(function.qualified_name), false).begin;
        // A function not a member called as one takes the object first.
        const auto ufcs = !function.parent && at.column > 1 && line_at(*lines_[node.file], at.line)[at.column - 2] == '.';
        auto& shared = called_[{callee.function, ufcs}];
        if (shared) return shared;
        auto parameters = std::vector<std::string>{};
        for (auto index = std::size_t{0}; index < callee.parameters.size(); ++index) {
            parameters.push_back(std::string{passing_name(callee.parameters[index])} + " " +
                                 known_.type(callee.parameter_types[index]).cpp2);
        }
        const auto type = callee.constructor ? std::nullopt : known_.type_of(node, pattern_context);
        const auto result = type ? known_.type(*type).cpp2 : std::string{};
        shared = std::make_shared<const signature>(signature_with(function.qualified_name, parameters,
                                                                  result != "void" ? result : std::string{}, ufcs ? 1 : 0));
        return shared;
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
        const auto file = node.file;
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
                else if (found && *found != *referred) entry.several = true;
                if (!text.empty()) text += "\n";
                text += "in " + known_.context_name(context) + ": " + instantiated;
            }
        }
        if (text.empty()) return std::nullopt;
        entry.hover = std::move(text);
        if (referred) entry.target = target_of(known_.decl(*referred), file);
        const auto type = known_.type_of(node, pattern_context);
        const auto named = type ? known_.type(*type).declaration : std::optional<decl_ref>{};
        entry.foreign_type = !type || (named && !known_.decl(*named).cpp2);
        if (entry.call) {
            if (const auto callee = known_.callee(node, pattern_context)) entry.called = called(node, *callee);
        }
        if (type && !known_.type(*type).dependent) {
            auto& shared = types_[*type];
            if (!shared) shared = std::make_shared<const fact_type>(known_.type(*type).cpp2, known_.class_key(*type));
            entry.type = shared;
            if (!shared->class_key.empty() && file == 0) {
                classes_.try_emplace(shared->class_key, *type, entry.foreign_type);
            }
        }
        // A name declares what it binds when it is within the declaration.
        entry.declares = declaration && (!entry.target || (entry.target->path.empty() &&
            entry.target->span.begin <= entry.span.begin && entry.span.begin <= entry.target->span.end));
        entry.name = entry.target ? spelled(*lines_[file], entry.span, entry.target->name, !entry.call) : entry.span;
        return entry;
    }

public:
    // The class of each document entry's type, by its key, and whether Cpp2
    // code does not declare it.
    [[nodiscard]] auto classes() const -> const std::map<std::string, std::pair<type_ref, bool>>& {
        return classes_;
    }

private:
    // The path of file `file`, as `entries` numbers them.
    auto path_of(std::uint32_t file) const -> const std::string& {
        return file == 0 ? document_ : headers_[file - 1];
    }

    // What `declaration` is to file `from`.
    auto target_of(const decl_info& declaration, std::uint32_t from) const -> std::optional<fact_target> {
        auto result = fact_target{.name = unqualified(declaration.qualified_name)};
        if (declaration.cpp2) {
            const auto file = declaration.cpp2->file;
            if (file > headers_.size() || (file == 0 && from != 0 && document_.empty())) return std::nullopt;
            if (file != from) result.path = path_of(file);
            result.span = declaration.cpp2->span;
            return result;
        }
        if (declaration.file.empty() || declaration.line == 0) return std::nullopt;
        result.path = canonical_path(declaration.file);
        if (result.path == path_of(from)) result.path.clear();
        result.span = {{declaration.line, 0}, {declaration.line, 0}};
        return result;
    }

    const clang_facts& known_;
    std::vector<const std::vector<std::string>*> lines_;
    std::string document_;
    // The canonical path of each lowered header.
    std::vector<std::string> headers_;
    mutable std::map<std::string, std::pair<type_ref, bool>> classes_;
    mutable std::map<type_ref, std::shared_ptr<const fact_type>> types_;
    mutable std::map<std::pair<decl_ref, bool>, std::shared_ptr<const signature>> called_;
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

// Where a declaration's name is: the file that declares it, by its canonical
// path (an untitled document's URI), and the name's first character.
struct declaration_place final {
    std::string file;
    source_position at;
    auto operator==(const declaration_place&) const -> bool = default;
};

// Where a declaration that begins at `at` spells `name`: `at`, or the first
// `name` after it on its line, as a member's after `public`.
auto name_place(const std::vector<std::string>& lines, source_position at, std::string_view name) -> source_position {
    const auto line = line_at(lines, at.line);
    if (word_at(line, at.column) == name) return at;
    const auto columns = word_columns(line, name);
    const auto after = std::ranges::find_if(columns, [&](std::uint32_t column) { return column > at.column; });
    return after != columns.end() ? source_position{at.line, *after} : at;
}

// A file that rename searches: an open document, or a header one includes.
struct searched_file final {
    std::string uri;
    // The canonical path; empty for a document that is not a file.
    std::string path;
    std::vector<std::string> lines;
    const translation_result* translation = nullptr;
    // Clang's facts of its names; null when none are current, as `unbound` says.
    const std::vector<fact_entry>* facts = nullptr;
    std::string unbound;
    definitions bound;
    std::vector<source_line> categories;

    [[nodiscard]] auto key() const -> const std::string& { return path.empty() ? uri : path; }
    // `name` at `at`, for a message.
    [[nodiscard]] auto place(std::string_view name, source_position at) const -> std::string {
        return "'" + std::string{name} + "' at " + std::filesystem::path{key()}.filename().string() + ":" +
               std::to_string(at.line) + ":" + std::to_string(at.column);
    }
};

// How a word of a file is written: in Cpp2 code, as a name or within an
// interpolation `(...)$`; as a Cpp2 keyword; on a Cpp1 line or in a directive
// other than an include; or in a comment or a string.
enum class word_use : std::uint8_t { code, keyword, cpp1, text };

// Whether offset `at` of a string literal's `text` is inside an interpolation `(...)$`.
auto interpolated(std::string_view text, std::size_t at) -> bool {
    for (auto close = text.find(")$"); close != std::string_view::npos; close = text.find(")$", close + 2)) {
        auto depth = 0;
        for (auto open = close; open-- > 0;) {
            if (text[open] == ')') ++depth;
            else if (text[open] == '(' && depth-- == 0) {
                if (open < at && at < close) return true;
                break;
            }
        }
    }
    return false;
}

// How `line`, a Cpp1 line or a directive, writes the word at 0-based `at`:
// in a comment or a literal, or else as Cpp1 code. An `#include`, `#pragma`
// or `import` names no declaration.
auto cpp1_use(std::string_view line, std::size_t at) -> word_use {
    auto code = line;
    code.remove_prefix(std::min(code.find_first_not_of(" \t"), code.size()));
    if (code.starts_with('#')) {
        code.remove_prefix(1);
        code.remove_prefix(std::min(code.find_first_not_of(" \t"), code.size()));
        if (code.starts_with("include") || code.starts_with("pragma") || code.starts_with("import")) {
            return word_use::text;
        }
    }
    if (code.starts_with("import ") || code.starts_with("export import ")) return word_use::text;
    auto quote = '\0';
    for (auto index = std::size_t{0}; index < at; ++index) {
        if (quote != '\0') {
            if (line[index] == '\\') ++index;
            else if (line[index] == quote) quote = '\0';
        }
        else if (line[index] == '"' || line[index] == '\'') quote = line[index];
        else if (line.substr(index, 2) == "//") return word_use::text;
    }
    return quote != '\0' ? word_use::text : word_use::cpp1;
}

auto use_of(const searched_file& file, source_position position) -> word_use {
    const auto index = static_cast<std::size_t>(position.line) - 1;
    if (index >= file.categories.size()) return word_use::text;
    const auto category = file.categories[index].category;
    if (category == source_category::cpp1 || category == source_category::preprocessor) {
        return cpp1_use(line_at(file.lines, position.line), position.column - 1);
    }
    if (category != source_category::cpp2) return word_use::text;
    // The innermost token: a function expression's follow the token that names it.
    const token* inner = nullptr;
    for (const auto& value : file.translation->tokens) {
        if (value.span.begin <= position && position < value.span.end &&
            (inner == nullptr || inner->span.begin < value.span.begin || value.span.end < inner->span.end)) {
            inner = &value;
        }
    }
    if (inner == nullptr) return word_use::text;
    const auto& found = *inner;
    switch (found.kind) {
    case token_kind::identifier:
    case token_kind::pointer_dereference: return word_use::code;
    case token_kind::keyword: return word_use::keyword;
    case token_kind::string_literal:
        return found.span.begin.line == position.line &&
                       interpolated(found.text, position.column - found.span.begin.column)
                   ? word_use::code
                   : word_use::text;
    default: return word_use::text;
    }
}

// The columns [begin, end) of the word around 1-based `column` of `line`, or
// of the word that ends there.
auto word_around(std::string_view line, std::uint32_t column)
    -> std::optional<std::pair<std::uint32_t, std::uint32_t>> {
    auto at = std::min<std::size_t>(column == 0 ? 0 : column - 1, line.size());
    if ((at == line.size() || !word_character(line[at])) && at > 0 && word_character(line[at - 1])) --at;
    if (at == line.size() || !word_character(line[at])) return std::nullopt;
    auto begin = at;
    while (begin > 0 && word_character(line[begin - 1])) --begin;
    auto end = at;
    while (end < line.size() && word_character(line[end])) ++end;
    return std::pair{static_cast<std::uint32_t>(begin + 1), static_cast<std::uint32_t>(end + 1)};
}

// The words other than keywords that Cpp2's grammar gives a meaning in some
// place, as `in` and `is`.
constexpr std::string_view cpp2_contextual_words[] = {"copy", "inout", "out", "in_ref", "forward_ref", "is", "as",
                                                      "inspect", "final", "override", "virtual", "implicit", "throws",
                                                      "pre", "post", "assert", "finally"};

// Why `name` cannot name a declaration, or empty when it can.
auto new_name_error(std::string_view name) -> std::string {
    const auto quoted = "'" + std::string{name} + "'";
    if (name.empty() || std::isdigit(static_cast<unsigned char>(name.front())) != 0 ||
        !std::ranges::all_of(name, word_character)) {
        return quoted + " is not an identifier";
    }
    if (is_cpp2_keyword(name) || is_cpp1_reserved_name(name) ||
        std::ranges::find(cpp2_contextual_words, name) != std::end(cpp2_contextual_words)) {
        return quoted + " is a keyword";
    }
    if (name == "_") return "'_' declares no name";
    // Reserved for the implementation, and for the translator's own names.
    if (name.find("__") != std::string_view::npos ||
        (name.size() > 1 && name[0] == '_' && std::isupper(static_cast<unsigned char>(name[1])) != 0)) {
        return quoted + " is reserved for the implementation";
    }
    return {};
}

// The file a line `#include "path"` or `#include <path>` names, by its file name.
auto included_name(std::string_view line) -> std::optional<std::string> {
    line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
    if (!line.starts_with('#')) return std::nullopt;
    line.remove_prefix(1);
    line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
    if (!line.starts_with("include")) return std::nullopt;
    line.remove_prefix(7);
    line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
    if (line.empty() || (line.front() != '"' && line.front() != '<')) return std::nullopt;
    const auto close = line.find(line.front() == '"' ? '"' : '>', 1);
    if (close == std::string_view::npos) return std::nullopt;
    return std::filesystem::path{std::string{line.substr(1, close - 1)}}.filename().string();
}

// The `.cpp2` and `.h2` files under `root`, but in a directory whose name
// begins with `.`, that include the header at canonical `header`, directly or
// through other headers, as the file names they include say; but those in
// `searched`.
auto including_files(const std::string& root, const std::string& header, const std::set<std::string>& searched)
    -> std::vector<std::string> {
    namespace fs = std::filesystem;
    struct file final {
        std::string path;
        std::vector<std::string> includes;
        bool includes_header = false;
    };
    auto files = std::vector<file>{};
    auto error = std::error_code{};
    for (auto at = fs::recursive_directory_iterator{root, fs::directory_options::skip_permission_denied, error};
         !error && at != fs::recursive_directory_iterator{}; at.increment(error)) {
        if (at->is_directory(error)) {
            if (at->path().filename().string().starts_with('.')) at.disable_recursion_pending();
            continue;
        }
        if (at->path().extension() != ".cpp2" && at->path().extension() != ".h2") continue;
        auto value = file{.path = canonical_path(at->path().string()), .includes = {}};
        auto input = std::ifstream{at->path(), std::ios::binary};
        for (auto line = std::string{}; std::getline(input, line);) {
            if (auto name = included_name(line)) value.includes.push_back(std::move(*name));
        }
        files.push_back(std::move(value));
    }
    auto names = std::set<std::string>{fs::path{header}.filename().string()};
    for (auto changed = true; changed;) {
        changed = false;
        for (auto& value : files) {
            if (value.includes_header || value.path == header ||
                std::ranges::none_of(value.includes, [&](const std::string& name) { return names.contains(name); })) {
                continue;
            }
            value.includes_header = changed = true;
            if (value.path.ends_with(".h2")) names.insert(fs::path{value.path}.filename().string());
        }
    }
    auto result = std::vector<std::string>{};
    for (const auto& value : files) {
        if (value.includes_header && !searched.contains(value.path)) result.push_back(value.path);
    }
    std::ranges::sort(result);
    return result;
}

// The declaration of `id` among `declarations` and their members, and the
// declaration whose member it is.
auto find_declaration(const std::vector<ir_declaration>& declarations, symbol_id id,
                      const ir_declaration* owner = nullptr)
    -> std::pair<const ir_declaration*, const ir_declaration*> {
    for (const auto& value : declarations) {
        if (value.symbol == id) return {&value, owner};
        if (const auto found = find_declaration(value.members, id, &value); found.first != nullptr) return found;
    }
    return {nullptr, nullptr};
}

// The innermost declaration among `declarations` and their members whose span holds `position`.
auto declaration_around(const std::vector<ir_declaration>& declarations, source_position position)
    -> const ir_declaration* {
    for (const auto& value : declarations) {
        if (value.is_generated || position < value.span.begin || value.span.end < position) continue;
        const auto* inner = declaration_around(value.members, position);
        return inner != nullptr ? inner : &value;
    }
    return nullptr;
}

// Whether a member function `virtual`, `override` or `final` named `name` is among `declarations`.
auto declares_virtual(const std::vector<ir_declaration>& declarations, std::string_view name) -> bool {
    return std::ranges::any_of(declarations, [&](const ir_declaration& value) {
        const auto specified = value.kind == declaration_kind::function && value.name == name &&
                               !value.parameters.empty() &&
                               value.parameters.front().this_specifier != virtual_specifier::none;
        return specified || declares_virtual(value.members, name);
    });
}

// The metafunctions whose members a rename keeps: they neither make members
// of names derived from a member's nor match members by name.
constexpr std::string_view renamable_metafunctions[] = {
    "value", "weakly_ordered_value", "partially_ordered_value", "ordered", "weakly_ordered", "partially_ordered",
    "basic_value", "copyable", "copy_constructible", "hashable", "struct", "noncopyable", "cpp1_rule_of_zero",
    "print", "enum", "flag_enum"};

// Whether the name at `place` of `file`, whose line is `text`, is called by
// UFCS, `x.name(...)`, on an object whose type is not known, or is a class
// that Cpp2 code does not declare.
auto ufcs_object_unknown(const searched_file& file, std::string_view text, source_position place) -> bool {
    auto before = text.substr(0, place.column - 1);
    while (!before.empty() && (before.back() == ' ' || before.back() == '\t')) before.remove_suffix(1);
    if (!before.ends_with('.') || before.ends_with("..")) return false;
    const auto dot = static_cast<std::uint32_t>(before.size());
    // The object: the outermost entry that ends at the `.`.
    const fact_entry* object = nullptr;
    for (const auto& value : *file.facts) {
        if (value.span.end.line == place.line && value.span.end.column == dot &&
            (object == nullptr || value.span.begin < object->span.begin)) {
            object = &value;
        }
    }
    return object == nullptr || object->foreign_type;
}


// Where line `line` of the text after `change` was before it: an unchanged
// line's place, else the line of its hunk at the same offset, or the line
// before lines it inserted, whose end is the place.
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

// The column where the expression that ends at 0-based `end` of `line`
// begins: names joined by `.` and `::`, calls and subscripts, a pointer's
// `*` and a capture's `$`.
auto expression_start(std::string_view line, std::size_t end) -> std::size_t {
    auto at = end;
    while (at > 0) {
        const auto last = line[at - 1];
        if (word_character(last) || last == '$' || last == '*') {
            --at;
            continue;
        }
        if (last == ')' || last == ']') {
            const auto open = last == ')' ? '(' : '[';
            auto depth = 0;
            auto index = at;
            while (index > 0) {
                --index;
                if (line[index] == last) ++depth;
                else if (line[index] == open && --depth == 0) break;
            }
            if (depth != 0) break;
            at = index;
            continue;
        }
        if (last == '.' && at >= 2 && line[at - 2] != '.') {
            --at;
            continue;
        }
        if (last == ':' && at >= 2 && line[at - 2] == ':') {
            at -= 2;
            continue;
        }
        break;
    }
    // Not a `*` that multiplies, nor a leading `.`.
    while (at < end && (line[at] == '*' || line[at] == '.' || line[at] == '$')) ++at;
    return at;
}

// A written type's name without qualifiers, template arguments, `const` and
// its namespaces, by which UFCS completion compares types: `string` for
// `const std::string&`.
auto plain_type_name(std::string_view type) -> std::string {
    auto text = std::string{type};
    for (const auto* word : {"const ", " const"}) {
        for (auto at = text.find(word); at != std::string::npos; at = text.find(word)) text.erase(at, 6);
    }
    while (!text.empty() && (text.back() == '&' || text.back() == ' ')) text.pop_back();
    if (const auto open = text.find('<'); open != std::string::npos) text.erase(open);
    if (const auto colon = text.rfind("::"); colon != std::string::npos) text.erase(0, colon + 2);
    return text;
}

auto passing_text(const parameter& value) -> std::string {
    constexpr std::string_view passings[] = {"in", "in_ref", "copy", "inout", "out", "move", "forward"};
    return std::string{passings[static_cast<std::size_t>(value.passing)]} + " ";
}

auto result_text(const ir_declaration& function) -> std::string {
    return function.type.text != "void" ? function.type.text : std::string{};
}

// A Cpp2 function's `(passing type, ...) -> result`, without `this`, as
// completion shows it.
auto signature_of(const ir_declaration& function) -> std::string {
    auto text = std::string{"("};
    for (const auto& value : function.parameters) {
        if (value.name == "this") continue;
        if (text.size() > 1) text += ", ";
        text += passing_text(value) + (value.type.text.empty() ? std::string{"_"} : value.type.text);
    }
    text += ")";
    if (const auto result = result_text(function); !result.empty()) text += " -> " + result;
    return text;
}

// A name found at a position, and the function it is, for signature help.
struct named_item final {
    completion_item item;
    const class_member* member = nullptr;
    const ir_declaration* function = nullptr;
};

// The signature of `value`, called as `name`; `ufcs` when its first
// parameter is the object of the call.
auto signature_of(const named_item& value, const std::string& name, bool ufcs) -> signature {
    if (value.member != nullptr) return signature_with(name, value.member->parameters, value.member->result, 0);
    auto parameters = std::vector<std::string>{};
    for (const auto& parameter : value.function->parameters) {
        if (parameter.name == "this") continue;
        parameters.push_back(passing_text(parameter) + parameter.name + (parameter.is_variadic ? "..." : "") +
                             (parameter.type.text.empty() ? std::string{} : ": " + parameter.type.text));
    }
    return signature_with(name, parameters, result_text(*value.function), ufcs ? 1 : 0);
}

// A call open at a position: its callee's name, or a declaration's type
// `T` in `x: T = (`, and the arguments before the position.
struct open_call final {
    token name;
    // The end of the callee, with its template arguments.
    source_position end;
    std::size_t argument = 0;
};

// The innermost call open at `position` in `source`, read from its tokens,
// since the text need not parse.
auto open_call_at(const source_text& source, source_position position) -> std::optional<open_call> {
    const auto sections = source.cpp2_sections();
    const auto section = std::ranges::find_if(sections, [&](const auto& value) {
        return value.begin_line <= position.line && position.line < value.end_line_exclusive;
    });
    if (section == sections.end()) return std::nullopt;
    auto tokens = tokenize(source, section->begin_line, position.line + 1);
    while (!tokens.empty() && !(tokens.back().span.begin < position)) tokens.pop_back();
    const auto closes = parser_detail::template_argument_closes(tokens);
    struct bracket final {
        std::size_t open = 0;
        std::size_t commas = 0;
    };
    auto open = std::vector<bracket>{};
    for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
        const auto& text = tokens[index].text;
        if (tokens[index].kind != token_kind::punctuation) continue;
        if (text == "<" && closes[index] && *closes[index] < tokens.size()) index = *closes[index];
        else if (detail::is_open_bracket(text)) open.push_back({index});
        else if (detail::is_close_bracket(text)) {
            // A bracket left open ends with the one it is in.
            const auto matching = std::ranges::find_if(open.rbegin(), open.rend(), [&](const bracket& value) {
                return detail::closes(tokens[value.open].text, text);
            });
            if (matching != open.rend()) open.erase(std::prev(matching.base()), open.end());
        }
        else if (text == "," && !open.empty()) ++open.back().commas;
        else if (text == ";") {
            while (!open.empty() && tokens[open.back().open].text != "{") open.pop_back();
        }
    }
    // The name before `end`, past its template arguments.
    const auto name_before = [&](std::size_t end) -> std::optional<std::size_t> {
        if (end == 0) return std::nullopt;
        const auto list = std::ranges::find(closes, std::optional{end - 1});
        if (list != closes.end()) end = static_cast<std::size_t>(list - closes.begin());
        if (end == 0 || !is_cpp2_name(tokens[end - 1])) return std::nullopt;
        return end - 1;
    };
    for (; !open.empty() && tokens[open.back().open].text != "{"; open.pop_back()) {
        const auto [at, commas] = open.back();
        if (tokens[at].text != "(" || at == 0) continue;
        const auto constructs = tokens[at - 1].text == "=";
        const auto end = constructs ? at - 1 : at;
        const auto name = name_before(end);
        if (!name) continue;
        if (constructs) {
            // The type of a declaration: `x: const N::T<U> = (`.
            auto begin = *name;
            while (begin > 1 && tokens[begin - 1].text == "::" && is_cpp2_name(tokens[begin - 2])) begin -= 2;
            if (begin > 0 && tokens[begin - 1].text == "const") --begin;
            if (begin == 0 || tokens[begin - 1].text != ":") continue;
        }
        return open_call{tokens[*name], tokens[end - 1].span.end, commas};
    }
    return std::nullopt;
}

// Whether `name` is one a program does not write: reserved, or the translator's.
auto hidden_name(std::string_view name) -> bool {
    return name.empty() || name.find("__") != std::string_view::npos ||
           (name.size() > 1 && name[0] == '_' && std::isupper(static_cast<unsigned char>(name[1])) != 0) ||
           (name.size() > 1 && name[0] == '_' && std::isdigit(static_cast<unsigned char>(name[1])) != 0) ||
           name.starts_with("operator");
}

struct language_server::state final {
    // The files that a translation looked for as headers, by canonical path,
    // each with its text, if there was one.
    using header_texts = std::map<std::string, std::optional<std::string>>;

    // A translation with the texts it was made from.
    struct translated_text final {
        std::string text;
        header_texts read;
        translation_result translated;
    };

    struct document final {
        std::uint64_t version = 0;
        std::string source;
        std::vector<std::string> lines;
        // The path of a `file:` URI's document, as `canonical_path` gives it.
        std::string path;
        header_texts read;
        translation_result translation;
        document_symbols symbols;
        definitions bound;
        // The lowered `.h2` headers the translation includes, which Clang
        // reads in place of their `.h` files, and their canonical paths.
        std::vector<lowered_file> lowered_headers;
        std::vector<clang_file> files;
        std::vector<std::string> header_paths;
        // The headers, by canonical path, that the last whole check lowered
        // with the decisions of a round, which a check of some bodies starts from.
        std::map<std::string, translated_text> decided_headers;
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
        // The translation of that text, while the document's is of another.
        std::optional<translation_result> checked_translation;
        // Clang's diagnostics and facts on the current text: the last
        // check's, outside what changed since.
        std::vector<diagnostic> clang_diagnostics;
        std::vector<fact_entry> facts;
        std::unique_ptr<document_checker> checker;
    };
    translation_options options;
    // The workspace folder, where the files that may include a header are.
    std::string workspace;
    std::unique_ptr<clang_session> session;
    std::map<std::string, document> documents;
    std::map<std::string, translated_text> headers;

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
        auto error = std::error_code{};
        if (!std::filesystem::is_regular_file(path, error)) return std::nullopt;
        auto input = std::ifstream{path, std::ios::binary};
        if (!input) return std::nullopt;
        auto text = std::ostringstream{};
        text << input.rdbuf();
        return text.str();
    }

    // What the name at `position` of a file refers to: the file's `bound`
    // definitions, then what Clang found, then the translator's name lookup.
    // A path is empty for the file itself.
    auto definition(const std::vector<std::string>& lines, const ir_program& program, const definitions& bound,
                    const std::vector<fact_entry>& facts, source_position position) const -> definition_response {
        for (const auto& [use, defined] : bound) {
            if (use.begin <= position && position <= use.end) return defined.value_or(definition_response{});
        }
        if (const auto* entry = entry_at(facts, position)) {
            if (entry->declares) return {};
            if (entry->target) {
                auto target = *entry->target;
                auto header = target.path.empty() ? std::vector<std::string>{}
                                                  : header_lines_of(header_text(target.path).value_or(""));
                const auto& in = target.path.empty() ? lines : header;
                const auto line = line_at(in, target.span.begin.line);
                // A declaration whose node does not begin with its name, as a
                // member's after `public`, is the source declaration of its name.
                if (target.path.empty() &&
                    (target.span.begin.column == 0 || word_at(line, target.span.begin.column) != target.name)) {
                    if (const auto* written = written_declaration(program, target, position)) {
                        return definition_of(program, *written);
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
                return {true, {target.span.begin, end}, target.path, {}};
            }
        }
        return name_lookup(program, lines, position);
    }

    // The files rename searches: the open documents, then the lowered
    // headers they include that are not open, with the facts of the first
    // current check of an including document that parsed every body.
    auto searched_files() const -> std::vector<searched_file> {
        auto result = std::vector<searched_file>{};
        const auto categories = [&](const std::string& text) {
            return source_text::from_bytes(text, options.experiments).lines();
        };
        for (const auto& [uri, open] : documents) {
            const auto current = open.checkable && !open.unchecked;
            result.push_back({.uri = uri, .path = open.path, .lines = open.lines, .translation = &open.translation,
                              .facts = current ? &open.facts : nullptr,
                              .unbound = open.checkable ? "is not checked yet" : "has errors",
                              .bound = open.bound, .categories = categories(open.source)});
        }
        for (const auto& [uri, open] : documents) {
            if (!open.checkable || open.unchecked || !open.checked) continue;
            for (const auto& path : open.header_paths) {
                const auto known = std::ranges::find(result, path, &searched_file::path);
                const auto facts = open.checked->header_facts.find(path);
                const auto* found = facts != open.checked->header_facts.end() ? &facts->second : nullptr;
                if (known != result.end()) {
                    if (known->facts == nullptr && found != nullptr && !documents.contains(known->uri)) {
                        known->facts = found;
                    }
                    continue;
                }
                const auto& header = headers.at(path);
                auto bound = definitions{};
                try {
                    bound = bound_definitions(header.translated, header.text);
                }
                catch (...) {
                    bound.clear();
                }
                result.push_back({.uri = uri_of(path), .path = path, .lines = header_lines_of(header.text),
                                  .translation = &header.translated, .facts = found,
                                  .unbound = "is not checked whole yet", .bound = std::move(bound),
                                  .categories = categories(header.text)});
            }
        }
        return result;
    }

    // The declaration the name at `position` of `file` declares or refers to.
    auto declaration_of(const searched_file& file, source_position position) const -> std::optional<declaration_place> {
        const auto& facts = *file.facts;
        const auto* entry = entry_at(facts, position);
        // A template's name whose instantiations refer to different declarations.
        if (entry != nullptr && entry->several) return std::nullopt;
        const auto& program = file.translation->program;
        const auto found = definition(file.lines, program, file.bound, facts, position);
        if (found.found) {
            if (!found.path.empty()) return declaration_place{found.path, found.span.begin};
            const auto name = word_at(line_at(file.lines, position.line), position.column);
            return declaration_place{file.key(), name_place(file.lines, found.span.begin, name)};
        }
        const auto declares =
            std::ranges::any_of(file.bound, [&](const auto& value) {
                return value.first.begin == position && !value.second;
            }) ||
            (entry != nullptr && entry->declares && entry->name.begin == position) ||
            std::ranges::any_of(program.symbols, [&](const symbol& value) {
                return !value.generated && !value.included &&
                       name_place(file.lines, value.span.begin, value.name) == position;
            });
        if (declares) return declaration_place{file.key(), position};
        return std::nullopt;
    }

    // What renaming the name at `position` of `uri` renames, or why it cannot be renamed; to `new_name`, when given.
    auto rename(const std::string& uri, std::uint64_t version, source_position position,
                std::optional<std::string_view> new_name) const -> rename_response {
        auto result = rename_response{};
        const auto failed = [&](std::string message) {
            return rename_response{.error = std::move(message), .span = result.span, .name = result.name, .edits = {},
                                   .note = {}};
        };
        const auto open = documents.find(uri);
        if (open == documents.end() || open->second.version != version) {
            return failed("The document is not open at this version");
        }
        const auto files = searched_files();
        const auto& here = *std::ranges::find(files, uri, &searched_file::uri);
        const auto line = line_at(here.lines, position.line);
        const auto word = word_around(line, position.column);
        if (!word) return failed("No name is at this position");
        const auto at = source_position{position.line, word->first};
        const auto name = std::string{line.substr(word->first - 1, word->second - word->first)};
        result.span = {at, {position.line, word->second}};
        result.name = name;
        const auto quoted = "'" + name + "'";
        switch (use_of(here, at)) {
        case word_use::keyword: return failed(quoted + " is a keyword");
        case word_use::cpp1: return failed(quoted + " is on a Cpp1 line, whose names rename does not resolve");
        case word_use::text: return failed(quoted + " is in a comment or a string, not a name");
        case word_use::code: break;
        }
        if (here.facts == nullptr) {
            return failed("The document " + here.unbound + ", so what its names refer to is not known");
        }
        const auto target = declaration_of(here, at);
        if (!target) return failed("What " + quoted + " declares or refers to is not known");
        const auto declaring = std::ranges::find_if(files, [&](const searched_file& file) {
            return file.key() == target->file;
        });
        if (declaring == files.end()) {
            return failed(quoted + " is declared in " + target->file +
                          ", which is not an open document or a .h2 header that one includes");
        }
        const auto category = target->at.line <= declaring->categories.size()
            ? declaring->categories[target->at.line - 1].category : source_category::empty;
        if (category != source_category::cpp2) return failed(quoted + " is declared on a Cpp1 line");
        const auto& program = declaring->translation->program;
        const auto symbol = std::ranges::find_if(program.symbols, [&](const cppfrontier::symbol& value) {
            return !value.included && value.name == name &&
                   name_place(declaring->lines, value.span.begin, name) == target->at;
        });
        const auto spelled = word_at(line_at(declaring->lines, target->at.line), target->at.column) == name;
        if (!spelled || (symbol != program.symbols.end() && symbol->generated)) {
            return failed(quoted + " is generated by a metafunction or the translator, not declared in the source");
        }
        if (symbol == program.symbols.end()) return failed("The declaration of " + quoted + " is not known");
        // A member a metafunction replaces has no declaration of its own, only its type's.
        const auto declared = find_declaration(program.declarations, symbol->id).first;
        const auto* owner = find_declaration(program.declarations, symbol->parent).first;
        const auto in_type = owner != nullptr && owner->kind == declaration_kind::type;
        if (in_type) {
            for (const auto& applied : owner->metaclasses) {
                if (std::ranges::find(renamable_metafunctions, applied) == std::end(renamable_metafunctions)) {
                    return failed(quoted + " is a member of a type that @" + applied +
                                  " applies to, which may make or match members by its name");
                }
            }
        }
        const auto scopes = scope_model{program};
        const auto& entries = scopes.entries();
        const auto found_entry = std::ranges::find(entries, symbol->id, &scope_model::entry::symbol);
        const auto* entry = found_entry != entries.end() ? &*found_entry : nullptr;
        if (entry == nullptr && !in_type) return failed("The declaration of " + quoted + " is not known");
        const auto function = declared != nullptr && declared->kind == declaration_kind::function;
        if (function && in_type) {
            const auto owner_entry = std::ranges::find(entries, owner->symbol, &scope_model::entry::symbol);
            const auto has_base = owner_entry != entries.end() && !owner_entry->bases.empty();
            if (has_base || std::ranges::any_of(files, [&](const searched_file& file) {
                    return declares_virtual(file.translation->program.declarations, name);
                })) {
                return failed(quoted + " is a member function that may override, or be overridden by, "
                              "functions of its name in other types");
            }
        }
        // What may include a header is in the workspace.
        if (target->file.ends_with(".h2")) {
            if (workspace.empty()) {
                return failed(quoted + " is declared in a header, and without a workspace folder the files "
                              "that include it are not known");
            }
            auto searched = std::set<std::string>{};
            for (const auto& file : files) searched.insert(file.key());
            if (const auto others = including_files(workspace, target->file, searched); !others.empty()) {
                return failed(quoted + " is declared in a header that " + others.front() +
                              (others.size() > 1 ? " and " + std::to_string(others.size() - 1) + " other files" : "") +
                              " include, which rename searches only once open");
            }
        }
        const auto free_function = function && !in_type;
        auto ufcs_unknown = std::optional<std::string>{};
        for (const auto& file : files) {
            for (const auto& value : file.translation->tokens) {
                if (value.escaped_identifier && value.text == name) {
                    return failed(file.place("__identifier__" + name, value.span.begin) +
                                  " names it escaped, which rename does not rewrite");
                }
            }
            for (std::uint32_t number = 1; number <= file.lines.size(); ++number) {
                const auto& text = file.lines[number - 1];
                for (const auto column : word_columns(text, name)) {
                    const auto place = source_position{number, column};
                    switch (use_of(file, place)) {
                    case word_use::keyword:
                    case word_use::text: continue;
                    case word_use::cpp1:
                        return failed(file.place(name, place) +
                                      " is on a Cpp1 line, whose names rename does not resolve");
                    case word_use::code: break;
                    }
                    if (file.facts == nullptr) {
                        return failed(file.place(name, place) + " is in a file that " + file.unbound +
                                      ", so what it refers to is not known");
                    }
                    const auto refers = declaration_of(file, place);
                    if (!refers) return failed("What " + file.place(name, place) + " refers to is not known");
                    if (*refers != *target) continue;
                    // A UFCS call `x.f()` of a function calls a member `f` of
                    // the object's type in its place.
                    if (free_function && !ufcs_unknown && ufcs_object_unknown(file, text, place)) {
                        ufcs_unknown = file.place(name, place);
                    }
                    result.edits.push_back({file.uri, documents.contains(file.uri) ? std::string{} : file.path,
                                            {place, {number, column + static_cast<std::uint32_t>(name.size())}}});
                }
            }
        }
        std::ranges::sort(result.edits, {}, [](const location_response& value) {
            return std::tuple{value.uri, value.span.begin};
        });
        // A reference that spells the name otherwise, as a generated accessor's.
        for (const auto& file : files) {
            if (file.facts == nullptr) continue;
            for (const auto& value : *file.facts) {
                if (!value.target ||
                    (value.target->path.empty() ? file.key() : value.target->path) != target->file) {
                    continue;
                }
                const auto& span = value.target->span;
                if (span.begin.column == 0 ? span.begin.line != target->at.line
                                           : target->at < span.begin || span.end < target->at) {
                    continue;
                }
                if (declaration_of(file, value.name.begin) != target) continue;
                if (std::ranges::none_of(result.edits, [&](const location_response& edit) {
                        return edit.uri == file.uri && edit.span.begin == value.name.begin;
                    })) {
                    return failed(file.place(file.lines.empty() ? name : std::string{word_at(line_at(file.lines,
                                      value.name.begin.line), value.name.begin.column)}, value.name.begin) +
                                  " refers to it by another name, which rename does not rewrite");
                }
            }
        }
        if (!new_name || *new_name == name) return result;
        if (auto error = new_name_error(*new_name); !error.empty()) return failed(std::move(error));
        // The new name must not be written where the renamed declaration
        // could change what it refers to: in the declaration around a local,
        // and anywhere for another declaration.
        using kind = scope_model::entry_kind;
        const auto local = entry != nullptr &&
            (entry->kind == kind::parameter || entry->kind == kind::statement_parameter ||
             entry->kind == kind::template_parameter ||
             (scopes.kind_of(entry->scope) != scope_model::scope_kind::namespace_scope &&
              scopes.kind_of(entry->scope) != scope_model::scope_kind::type));
        const auto* around = local ? declaration_around(program.declarations, target->at) : nullptr;
        if (around != nullptr && around == declared) around = nullptr;
        for (const auto& file : files) {
            if (around != nullptr && &file != &*declaring) continue;
            for (std::uint32_t number = 1; number <= file.lines.size(); ++number) {
                for (const auto column : word_columns(file.lines[number - 1], *new_name)) {
                    const auto place = source_position{number, column};
                    const auto use = use_of(file, place);
                    if (use != word_use::code && use != word_use::cpp1) continue;
                    if (around != nullptr && (place < around->span.begin || around->span.end < place)) continue;
                    return failed(file.place(*new_name, place) + " is already written where the renamed " + quoted +
                                  " could change what it refers to");
                }
            }
        }
        if (ufcs_unknown) {
            return failed(*ufcs_unknown + " is a UFCS call on an object whose type's members are not known here, "
                          "which a member of the new name would take");
        }
        if (entry != nullptr && entry->kind == kind::function) {
            if (const auto others = scopes.overloads(*entry).size() - 1; others > 0) {
                result.note = "Renamed only the " + quoted + " this name refers to; " + std::to_string(others) +
                              (others == 1 ? " other overload keeps" : " other overloads keep") + " the name";
            }
        }
        return result;
    }

    // The names that may complete the word before `position` of `uri`; with
    // `calls`, the functions that the whole word names there, each overload,
    // and the constructors of a type it names.
    auto names_at(const std::string& uri, std::uint64_t version, source_position position, bool calls) const
        -> std::vector<named_item> {
        auto items = std::vector<named_item>{};
        const auto found = documents.find(uri);
        if (found == documents.end() || found->second.version != version) return items;
        const auto& document = found->second;
        const auto line = line_at(document.lines, position.line);
        const auto cursor = std::min<std::size_t>(position.column == 0 ? 0 : position.column - 1, line.size());
        auto begin = cursor;
        while (begin > 0 && word_character(line[begin - 1])) --begin;
        const auto prefix = line.substr(begin, cursor - begin);
        const auto before = line.substr(0, begin);
        // Not in a comment or a string, nor on a Cpp1 line.
        const auto categories = source_text::from_bytes(document.source, options.experiments).lines();
        if (position.line == 0 || position.line > categories.size() ||
            categories[position.line - 1].category != source_category::cpp2 ||
            cpp1_use(line, begin) != word_use::cpp1 || before.find("/*") != std::string_view::npos) {
            return items;
        }
        const auto add = [&](std::string_view label, completion_item::kind of, std::string detail, char rank,
                             const class_member* member = nullptr, const ir_declaration* function = nullptr) {
            if (calls ? member == nullptr && function == nullptr : !label.starts_with(prefix) || hidden_name(label)) return;
            if (std::ranges::any_of(items, [&](const named_item& value) {
                    return calls ? value.member == member && value.function == function : value.item.label == label;
                })) {
                return;
            }
            items.push_back({{std::string{label}, of, std::move(detail), rank + std::string{label}}, member, function});
        };
        // A declaration's `:`, after which a type is not asked for yet.
        if (!calls && before.ends_with(':') && !before.ends_with("::")) return items;
        if (before.ends_with('@')) {
            for (const auto name : metafunction_names(options.experiments)) {
                add(name, completion_item::kind::metafunction, "metafunction", '0');
            }
            return items;
        }
        // The last check's text, facts and program, at the place of `position` in it.
        if (!document.checked) return items;
        const auto& checked = *document.checked;
        const auto* translation = checked.lines == document.lines && document.checkable ? &document.translation
            : document.checked_translation ? &*document.checked_translation : nullptr;
        if (translation == nullptr) return items;
        const auto& program = translation->program;
        const auto [old_line, at_end] = line_before(changed_lines(checked.lines, document.lines), position.line);
        const auto old_text = line_at(checked.lines, old_line);
        const auto unchanged = !at_end && old_text == line;
        const auto old_position = source_position{std::max<std::uint32_t>(old_line, 1),
            at_end ? static_cast<std::uint32_t>(old_text.size() + 1)
                   : std::min(static_cast<std::uint32_t>(begin + 1), static_cast<std::uint32_t>(old_text.size() + 1))};
        const auto scopes = scope_model{program};
        const auto point = scopes.at(old_position);
        using kind = scope_model::entry_kind;
        const auto item_kind = [&](const scope_model::entry& value) {
            switch (value.kind) {
            case kind::function: return value.has_this ? completion_item::kind::method : completion_item::kind::function;
            case kind::type:
            case kind::concept_declaration: return completion_item::kind::type;
            case kind::namespace_node: return completion_item::kind::namespace_name;
            case kind::template_parameter:
                return value.type.empty() ? completion_item::kind::type_parameter : completion_item::kind::variable;
            case kind::object:
                return scopes.kind_of(value.scope) == scope_model::scope_kind::type ? completion_item::kind::field
                                                                                     : completion_item::kind::variable;
            default: return completion_item::kind::variable;
            }
        };
        // The fact of the declaration of `value`: its type.
        const auto declared_fact = [&](const scope_model::entry& value) -> const fact_entry* {
            if (value.included) return nullptr;
            const auto place = name_place(checked.lines, value.span.begin, value.name);
            const auto fact = std::ranges::find_if(checked.facts, [&](const fact_entry& entry) {
                return entry.declares && entry.name.begin == place;
            });
            return fact != checked.facts.end() ? &*fact : nullptr;
        };
        const auto declaration_of = [&](const scope_model::entry& value) {
            return find_declaration(value.included ? program.included : program.declarations, value.symbol).first;
        };
        const auto detail_of = [&](const scope_model::entry& value) -> std::string {
            if (value.kind == kind::function) {
                const auto* declaration = declaration_of(value);
                return declaration != nullptr ? signature_of(*declaration) : std::string{};
            }
            if (value.kind != kind::object && value.kind != kind::parameter &&
                value.kind != kind::statement_parameter) {
                return {};
            }
            if (const auto* fact = declared_fact(value); fact != nullptr && fact->type) return fact->type->name;
            return value.type.text;
        };
        // The type declared here that a type written `type` names at `point`.
        const auto type_entry = [&](std::string_view type) -> const scope_model::entry* {
            auto name = std::string{type};
            for (const auto* word : {"const ", " const"}) {
                for (auto at = name.find(word); at != std::string::npos; at = name.find(word)) name.erase(at, 6);
            }
            while (!name.empty() && (name.back() == '&' || name.back() == ' ')) name.pop_back();
            if (const auto open = name.find('<'); open != std::string::npos) name.erase(open);
            const auto* value = scopes.lookup(name, point);
            return value != nullptr && value->kind == kind::type ? value : nullptr;
        };
        // The class of a fact entry for a type declared here: a written use's.
        const auto class_of_type = [&](const scope_model::entry& value) -> std::string {
            const auto place = name_place(checked.lines, value.span.begin, value.name);
            for (const auto& fact : checked.facts) {
                if (fact.type && !fact.type->class_key.empty() && fact.target && fact.target->path.empty() &&
                    name_place(checked.lines, fact.target->span.begin, value.name) == place) {
                    return fact.type->class_key;
                }
            }
            return {};
        };
        // The constructors of the type `value`: those it declares, else those
        // that Clang has, as a metafunction's.
        const auto add_constructors = [&](const scope_model::entry& value) {
            const auto* resolved = scopes.resolve(value);
            const auto* type = resolved != nullptr ? scopes.aliased(*resolved) : nullptr;
            if (type == nullptr) return;
            const auto all = scopes.enclosing_type(point) == type;
            for (const auto* member : scopes.declared(type->inner, "operator=")) {
                const auto* declaration = declaration_of(*member);
                if (declaration == nullptr || declaration->parameters.empty() ||
                    declaration->parameters.front().passing != passing_style::out) {
                    continue;
                }
                add(prefix, completion_item::kind::method, {}, '0', nullptr, declaration);
            }
            const auto members = checked.members.find(class_of_type(*type));
            if (!items.empty() || members == checked.members.end()) return;
            for (const auto& member : *members->second) {
                if (member.of != class_member::kind::constructor || (!all && !member.is_public)) continue;
                add(prefix, completion_item::kind::method, {}, '0', &member);
            }
        };
        const auto add_entry = [&](const scope_model::entry& value, char rank) {
            if (value.name == "this" || value.name == "that") return;
            if (!calls) {
                add(value.name, item_kind(value), detail_of(value), rank);
                return;
            }
            if (value.name != prefix) return;
            if (value.kind == kind::type) add_constructors(value);
            else if (value.kind == kind::function) {
                add(prefix, completion_item::kind::function, {}, rank, nullptr, declaration_of(value));
            }
        };
        // A fact whose class's members are known, else `fallback`, of a type declared here.
        const auto add_class = [&](const std::string& key, const scope_model::entry* fallback, bool all, bool statics) {
            if (const auto members = checked.members.find(key); !key.empty() && members != checked.members.end()) {
                for (const auto& member : *members->second) {
                    if (member.of == class_member::kind::constructor || (calls && member.name != prefix)) continue;
                    if ((!all && !member.is_public) || (statics && !member.is_static && member.of != class_member::kind::type)) {
                        continue;
                    }
                    const auto of = member.of == class_member::kind::function ? completion_item::kind::method
                        : member.of == class_member::kind::type             ? completion_item::kind::type
                                                                            : completion_item::kind::field;
                    add(member.name, of, member.detail, '0',
                        member.of == class_member::kind::function ? &member : nullptr);
                }
                return;
            }
            if (fallback == nullptr) return;
            for (const auto* member : scopes.members_of(*fallback)) add_entry(*member, '0');
        };
        if (before.ends_with('.') && !before.ends_with("..")) {
            const auto dot = before.size() - 1;
            const auto start = expression_start(line, dot);
            const auto object = line.substr(start, dot - start);
            if (object.empty()) return items;
            // What the object is: the last check's fact on an unchanged line, else
            // its names looked up.
            auto type = std::string{};
            auto key = std::string{};
            const scope_model::entry* declared_type = nullptr;
            auto all = false;
            if (unchanged) {
                const fact_entry* outer = nullptr;
                for (const auto& fact : checked.facts) {
                    if (fact.span.end == source_position{old_line, static_cast<std::uint32_t>(dot + 1)} &&
                        fact.span.begin.line == old_line && fact.span.begin.column >= start + 1 && fact.type &&
                        (outer == nullptr || fact.span.begin < outer->span.begin)) {
                        outer = &fact;
                    }
                }
                if (outer != nullptr) {
                    type = outer->type->name;
                    key = outer->type->class_key;
                }
            }
            if (type.empty()) {
                auto parts = std::vector<std::string>{};
                for (std::size_t at = 0; at <= object.size();) {
                    const auto next = std::min(object.find('.', at), object.size());
                    parts.emplace_back(object.substr(at, next - at));
                    at = next + 1;
                }
                if (!std::ranges::all_of(parts, [](const std::string& part) {
                        return !part.empty() && std::ranges::all_of(part, word_character);
                    })) {
                    return items;
                }
                const scope_model::entry* current = nullptr;
                for (std::size_t index = 0; index < parts.size(); ++index) {
                    if (index == 0 && parts[0] == "this") {
                        current = scopes.enclosing_type(point);
                        if (current == nullptr) return items;
                        type = current->name;
                        key = class_of_type(*current);
                        declared_type = current;
                        all = true;
                        continue;
                    }
                    const auto* value = index == 0 ? scopes.lookup(parts[0], point)
                                      : declared_type != nullptr ? scopes.member(*declared_type, parts[index])
                                                                 : nullptr;
                    if (value == nullptr || (value->kind != kind::object && value->kind != kind::parameter &&
                                             value->kind != kind::statement_parameter)) {
                        return items;
                    }
                    const auto* fact = declared_fact(*value);
                    type = fact != nullptr && fact->type ? fact->type->name : value->type.text;
                    key = fact != nullptr && fact->type ? fact->type->class_key : std::string{};
                    declared_type = type_entry(type);
                    all = false;
                }
            }
            if (type.empty()) return items;
            if (declared_type == nullptr) declared_type = type_entry(type);
            // A member of the type the code is in may be private.
            if (const auto* enclosing = scopes.enclosing_type(point); enclosing != nullptr && enclosing == declared_type) {
                all = true;
            }
            add_class(key, declared_type, all, false);
            // Functions in scope that UFCS calls on the object: those whose first
            // parameter's type is written as the object's, or is deduced.
            const auto wanted = plain_type_name(type);
            auto candidates = scopes.visible(point);
            // And those of the type's namespaces, which argument-dependent lookup finds.
            if (declared_type != nullptr) {
                std::ranges::copy(scopes.visible({declared_type->scope, scope_point::none}),
                                  std::back_inserter(candidates));
            }
            for (const auto* value : candidates) {
                if (value->kind != kind::function || value->has_this ||
                    scopes.kind_of(value->scope) == scope_model::scope_kind::type) {
                    continue;
                }
                const auto* declaration = declaration_of(*value);
                if (declaration == nullptr || declaration->parameters.empty()) continue;
                const auto& first = declaration->parameters.front().type;
                const auto written = plain_type_name(first.text);
                const auto generic = written.empty() || written == "_" || written == "auto" ||
                    std::ranges::any_of(value->template_parameters, [&](const template_parameter& parameter) {
                        return parameter.name == written;
                    });
                if (generic || written == wanted) add_entry(*value, '1');
            }
            return items;
        }
        if (before.ends_with("::")) {
            const auto end = before.size() - 2;
            const auto start = expression_start(line, end);
            const auto qualifier = line.substr(start, end - start);
            const auto* owner = qualifier.empty() ? nullptr : scopes.lookup_qualifier(qualifier, point);
            if (owner == nullptr) {
                if (!qualifier.empty()) return items;
                // `::name`: the global namespace's names.
                for (const auto* value : scopes.visible(point)) {
                    if (value->scope == 0) add_entry(*value, '0');
                }
                return items;
            }
            if (owner->kind == kind::type) {
                const auto key = class_of_type(*owner);
                if (!key.empty() && checked.members.contains(key)) {
                    add_class(key, nullptr, scopes.enclosing_type(point) == owner, true);
                    return items;
                }
            }
            for (const auto* member : scopes.members_of(*owner)) {
                if (member->kind != kind::template_parameter) add_entry(*member, '0');
            }
            return items;
        }
        if (calls) {
            for (const auto* value : scopes.lookup_overloads(prefix, point)) add_entry(*value, '0');
            return items;
        }
        // A name: those in scope, innermost first, then the keywords.
        const auto visible = scopes.visible(point);
        for (std::size_t index = 0; index < visible.size(); ++index) {
            const auto depth = std::min<std::size_t>(index * 10 / std::max<std::size_t>(visible.size(), 1), 8);
            add_entry(*visible[index], static_cast<char>('0' + depth));
        }
        for (const auto keyword : cpp2_keywords()) add(keyword, completion_item::kind::keyword, {}, '9');
        for (const auto keyword : cpp2_contextual_words) add(keyword, completion_item::kind::keyword, {}, '9');
        return items;
    }

    // The functions that the innermost call open at `position` of `uri` may name.
    auto signature_help(const std::string& uri, std::uint64_t version, source_position position) const
        -> signature_response {
        auto result = signature_response{};
        const auto found = documents.find(uri);
        if (found == documents.end() || found->second.version != version || !found->second.checked) return result;
        const auto& document = found->second;
        const auto call = open_call_at(source_text::from_bytes(document.source, options.experiments), position);
        if (!call) return result;
        result.argument = call->argument;
        const auto name = unqualified(call->name.text);
        for (const auto& value : names_at(uri, version, call->name.span.end, true)) {
            result.signatures.push_back(signature_of(value, name, value.item.sort.starts_with('1')));
        }
        const auto& checked = *document.checked;
        const auto name_end = call->name.span.end;
        const auto line = line_at(document.lines, name_end.line);
        const auto name_begin = name_end.column - 1 - name.size();
        if (result.signatures.empty() && call->end.line == name_end.line) {
            // A type that Cpp2 code does not declare, as a fact of the document spells it.
            const auto begin = expression_start(line, name_begin);
            const auto type = line.substr(begin, call->end.column - 1 - begin);
            const auto fact = std::ranges::find_if(checked.facts, [&](const fact_entry& value) {
                return value.type && value.type->name == type && checked.members.contains(value.type->class_key);
            });
            if (fact != checked.facts.end()) {
                for (const auto& member : *checked.members.at(fact->type->class_key)) {
                    if (member.of != class_member::kind::constructor || !member.is_public) continue;
                    result.signatures.push_back(signature_with(name, member.parameters, {}, 0));
                }
            }
        }
        if (result.signatures.empty()) {
            // Else the function that the call named in the last check, when the
            // text before its arguments is as it was.
            const auto [old_line, at_end] = line_before(changed_lines(checked.lines, document.lines),
                                                        name_end.line);
            const auto until = name_end.column - 1;
            if (!at_end && line_at(checked.lines, old_line).substr(0, until) == line.substr(0, until)) {
                const auto fact = std::ranges::find_if(checked.facts, [&](const fact_entry& value) {
                    return value.called && value.name.begin == source_position{old_line, static_cast<std::uint32_t>(name_begin + 1)};
                });
                if (fact != checked.facts.end()) result.signatures.push_back(*fact->called);
            }
        }
        const auto takes = std::ranges::find_if(result.signatures, [&](const signature& value) {
            return value.variadic || result.argument < value.parameters.size();
        });
        if (takes != result.signatures.end()) {
            result.active = static_cast<std::size_t>(takes - result.signatures.begin());
        }
        return result;
    }

    // The translation of `text`, that of the document at canonical `path`, or
    // of a header there for Clang, as lowered with `decided`. A header that it
    // includes is read from its document when it is open.
    auto translation_of(std::string text, const std::string& path, bool as_header, decisions decided) const
        -> translated_text {
        auto lowering = options;
        if (!path.empty()) lowering.source_path = path;
        if (as_header) lowering.header_guard = lowered_header_guard(path);
        lowering.decided = std::move(decided);
        auto read = header_texts{};
        lowering.read_file = [&](const std::string& header) {
            const auto key = canonical_path(header);
            const auto [found, added] = read.try_emplace(key);
            if (added) found->second = key == path ? text : header_text(key);
            return found->second;
        };
        auto translated = translate(text, std::move(lowering));
        translated.options.read_file = nullptr;
        return {std::move(text), std::move(read), std::move(translated)};
    }

    // Whether `value` was translated from `text` and the headers as they are.
    auto is_current(const translated_text& value, const std::string& text) const -> bool {
        return value.text == text && std::ranges::all_of(value.read, [&](const auto& header) {
            return header.second == header_text(header.first);
        });
    }

    // The lowered text that a document's translation includes as header `index`, at `path`.
    static auto included_file(lowered_file lowered, const std::string& path, std::size_t index) -> lowered_file {
        const auto file = static_cast<std::uint32_t>(index + 1);
        lowered.path = path;
        for (auto& range : lowered.map) range.node.file = file;
        for (auto& lambda : lowered.assumed_const) lambda.file = file;
        return lowered;
    }

    // The translation of the header at canonical `path` that a check of `value` starts from.
    auto header_of(const document& value, const std::string& path) const -> const translation_result& {
        const auto& cached = headers.at(path);
        const auto decided = value.decided_headers.find(path);
        return decided != value.decided_headers.end() && decided->second.text == cached.text &&
                decided->second.read == cached.read
            ? decided->second.translated : cached.translated;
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
            if (cached.translated.lowered.main.text.empty() || !is_current(cached, *text)) {
                cached = translation_of(std::move(*text), path, true, {});
            }
            if (cached.translated.has_errors()) return false;
            const auto& translated = header_of(value, path);
            const auto absolute = std::filesystem::absolute(included).string();
            const auto& file = value.lowered_headers.emplace_back(included_file(
                translated.lowered.main, absolute.substr(0, absolute.size() - 1), value.lowered_headers.size()));
            value.files.push_back({file.path, translated.cpp1});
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
        auto result = check_result{.lines = value.lines};
        // The document's translation and its headers', each as lowered with
        // the decisions of the current round.
        auto translations = std::vector<const translation_result*>{&value.translation};
        for (const auto& path : value.header_paths) translations.push_back(&header_of(value, path));
        auto unit = lowered_unit_of(value);
        auto files = value.files;
        auto redone = std::map<std::uint32_t, translated_text>{};
        const auto lower = [&](const decisions& decided) {
            for (std::uint32_t file = 0; file < translations.size(); ++file) {
                auto own = decided.of_file(file);
                if (own == translations[file]->options.decided) continue;
                const auto path = file == 0 ? value.path : value.header_paths[file - 1];
                if (own.empty()) translations[file] = file == 0 ? &value.translation : &headers.at(path).translated;
                else {
                    redone[file] = translation_of(file == 0 ? value.source : headers.at(path).text, path, file != 0,
                                                  std::move(own));
                    translations[file] = &redone[file].translated;
                }
                const auto& again = *translations[file];
                if (file == 0) unit.main = again.lowered.main;
                else {
                    unit.headers[file - 1] = included_file(again.lowered.main, unit.headers[file - 1].path, file - 1);
                    files[file - 1].text = again.cpp1;
                }
            }
        };
        auto typed = std::vector<diagnostic>{};
        auto header_typed = std::vector<std::vector<diagnostic>>(value.header_paths.size());
        // The typed checks of the document, and of its headers when every
        // body is parsed.
        const auto analyze = [&](const clang_facts& known) {
            // A check of some bodies keeps the headers' facts of the last whole check.
            auto header_lines = std::vector<std::vector<std::string>>{};
            if (whole) {
                for (const auto& path : value.header_paths) {
                    header_lines.push_back(header_lines_of(headers.at(path).text));
                }
            }
            auto lines = std::vector<const std::vector<std::string>*>{&value.lines};
            for (const auto& header : header_lines) lines.push_back(&header);
            const auto reader = fact_reader{known, std::move(lines), value.path, value.header_paths};
            auto entries = reader.entries();
            result.facts = std::move(entries.front());
            // A class that Cpp2 code does not declare keeps the last check's members.
            const auto* previous = value.checked ? &value.checked->members : nullptr;
            for (const auto& [key, found] : reader.classes()) {
                const auto& [type, foreign] = found;
                if (foreign && previous != nullptr && previous->contains(key)) result.members.emplace(key, previous->at(key));
                else result.members.emplace(key, std::make_shared<const member_list>(known.members(type)));
            }
            for (std::size_t file = 1; file < entries.size(); ++file) {
                result.header_facts[value.header_paths[file - 1]] = std::move(entries[file]);
            }
            auto facts = std::vector<file_facts>{};
            facts.reserve(translations.size());
            auto unit = unit_files{.all = known, .files = {}};
            for (std::uint32_t file = 0; file < translations.size(); ++file) {
                unit.files.push_back({translations[file]->program, facts.emplace_back(known, file)});
            }
            for (std::uint32_t file = 0; file < (whole ? translations.size() : 1); ++file) {
                const auto& checked = *translations[file];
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
        // A whole check decides afresh, as the command line does.
        auto first = decisions{};
        for (std::uint32_t file = 1; !whole && file < translations.size(); ++file) {
            first.add_file(file, *translations[file]->options.decided);
        }
        auto checked = decision_rounds(std::move(first), [&](const decisions& decided) {
            lower(decided);
            return value.checker->check(unit, main, files,
                                        {.bodies = bodies, .analyze = analyze, .decided = &decided, .stop = stop});
        });
        if (!checked) return {};
        auto& compiled = checked->compiled;
        result.diagnostics = std::move(compiled.diagnostics);
        drop_restated(result.diagnostics, typed, translations.front()->program);
        result.diagnostics.insert(result.diagnostics.end(), typed.begin(), typed.end());
        for (const auto& other : compiled.elsewhere) result.diagnostics.push_back(placed(other, value.path));
        std::stable_sort(result.diagnostics.begin(), result.diagnostics.end(), compare_by_source);
        compiled.headers.resize(value.header_paths.size());
        for (auto index = std::size_t{0}; index < value.header_paths.size(); ++index) {
            auto& list = compiled.headers[index];
            drop_restated(list, header_typed[index], translations[index + 1]->program);
            list.insert(list.end(), header_typed[index].begin(), header_typed[index].end());
            std::stable_sort(list.begin(), list.end(), compare_by_source);
            if (!list.empty()) result.headers[value.header_paths[index]] = std::move(list);
        }
        if (whole && !checked->decided.at_bound()) {
            value.decided_headers.clear();
            for (auto& [file, translated] : redone) {
                if (file == 0) continue;
                value.decided_headers[value.header_paths[file - 1]] = std::move(translated);
            }
            value.lowered_headers = std::move(unit.headers);
            value.files = std::move(files);
        }
        result.files = value.files;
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
        value.checked_translation.reset();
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
    const auto written_path = uri_path(request.uri);
    const auto path = written_path.empty() ? std::string{} : canonical_path(written_path);
    auto [source, read, translated] = state_->translation_of(request.source, path, false, {});
    auto& document = documents[request.uri];
    if (document.checkable && document.checked && document.checked->lines == document.lines) {
        document.checked_translation = std::move(document.translation);
    }
    document.version = request.version;
    document.source = std::move(source);
    document.lines = split_lines(document.source);
    document.path = path;
    document.read = std::move(read);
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
        if (other != uri && open.read.contains(path)) {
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
    auto definition = state_->definition(document.lines, document.translation.program, document.bound,
                                         document.facts, position);
    // A definition in another file is in the first open document at its path, if one is.
    if (!definition.path.empty()) definition.uri = state_->uri_of(definition.path);
    return definition;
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

auto language_server::prepare_rename(const std::string& uri, std::uint64_t version, source_position position) const
    -> rename_response {
    return state_->rename(uri, version, position, std::nullopt);
}

auto language_server::rename(const std::string& uri, std::uint64_t version, source_position position,
                             std::string_view new_name) const -> rename_response {
    return state_->rename(uri, version, position, new_name);
}

auto language_server::completion(const std::string& uri, std::uint64_t version, source_position position) const
    -> std::vector<completion_item> {
    auto result = std::vector<completion_item>{};
    for (auto& value : state_->names_at(uri, version, position, false)) result.push_back(std::move(value.item));
    return result;
}

auto language_server::signature_help(const std::string& uri, std::uint64_t version, source_position position) const
    -> signature_response {
    return state_->signature_help(uri, version, position);
}

auto language_server::set_workspace(std::string path) -> void {
    state_->workspace = std::move(path);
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
        for (const auto& [path, values] : document.checked->header_facts) bytes += facts(values);
        for (const auto& [key, members] : document.checked->members) {
            bytes += key.size();
            for (const auto& member : *members) bytes += sizeof(member) + member.name.size() + member.detail.size();
        }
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
