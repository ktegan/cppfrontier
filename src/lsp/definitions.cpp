#include "definitions.hpp"

#include "../included_headers.hpp"
#include "../declaration_bindings.hpp"
#include "../scope_model.hpp"
#include "source_words.hpp"

#include <algorithm>
#include <cctype>

namespace cppfrontier::lsp {

namespace {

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

// Where the source declares `value`, in this document or in an included header.
auto definition_of(const ir_program& program, const symbol& value) -> definition_response {
    const auto& declared = source_declaration(program, value);
    if (!declared.included) return {true, declared.span, {}, {}};
    return {true, declared.header_span, canonical_path(program.header_paths[declared.header]), {}};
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

}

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

auto definition(const std::vector<std::string>& lines, const ir_program& program, const definitions& bound,
                const std::vector<fact_entry>& facts, source_position position,
                const header_reader& header_text) -> definition_response {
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

auto find_declaration(const std::vector<ir_declaration>& declarations, symbol_id id) -> const ir_declaration* {
    for (const auto& value : declarations) {
        if (value.symbol == id) return &value;
        if (const auto* found = find_declaration(value.members, id)) return found;
    }
    return nullptr;
}

}
