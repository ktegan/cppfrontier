#include <cppfrontier/include_policy.hpp>
#include <cppfrontier/pipeline.hpp>
#include <cppfrontier/translator.hpp>

#include <algorithm>
#include <limits>
#include <map>
#include <cctype>
#include <cstdint>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <thread>

#include "autodiff_metafunction.hpp"
#include "borrow_rules.hpp"
#include "check/runner.hpp"
#include "cpp1_expression_renderer.hpp"
#include "declaration_bindings.hpp"
#include "generated_members.hpp"
#include "included_headers.hpp"
#include "ir_walk.hpp"
#include "scope_model.hpp"

namespace cppfrontier {

translation_result translator::translate_source(const std::string& source_data) const {
    return translate_source(source_data, translation_options{});
}

namespace {

// The file name of the output of the source at `path`, as the CLI writes
// `dir/x.cpp2` to `x.cpp` and `dir/x.h2` to `x.h`.
auto lowered_path(std::string_view path) -> std::string {
    if (path.empty()) path = "input.cpp2";
    path.remove_prefix(std::min(path.find_last_of("/\\") + 1, path.size()));
    if (path.ends_with(".cpp2")) path.remove_suffix(1);
    else if (path.ends_with(".h2")) return std::string{path.substr(0, path.size() - 1)};
    return std::string{path};
}

// The position `offset` bytes into `text`, which is written at `from`.
auto advance(source_position from, std::string_view text, std::size_t offset) -> source_position {
    for (std::size_t index = 0; index < offset; ++index) {
        if (text[index] == '\n') from = {from.line + 1, 1};
        else ++from.column;
    }
    return from;
}

// The word that ends `text` and its offset, ignoring trailing whitespace.
auto last_word(std::string_view text) -> std::pair<std::string_view, std::size_t> {
    const auto is_word = [](char value) {
        return std::isalnum(static_cast<unsigned char>(value)) != 0 || value == '_';
    };
    auto end = text.size();
    while (end > 0 && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) --end;
    auto begin = end;
    while (begin > 0 && is_word(text[begin - 1])) --begin;
    return {text.substr(begin, end - begin), begin};
}

// Where the access and `virtual` a metafunction gave a written `member` go in
// its source, with their text.
auto changed_specifiers(const source_text& source, const ir_declaration& member)
    -> std::vector<std::pair<source_position, std::string>> {
    auto result = std::vector<std::pair<source_position, std::string>>{};
    if (member.is_generated) return result;
    const auto written = source.text_between(member.span.begin, member.span.end);
    if (member.access != access_kind::default_access && !written.starts_with("public") &&
        !written.starts_with("protected") && !written.starts_with("private")) {
        result.emplace_back(member.span.begin,
                            member.access == access_kind::public_access      ? "public "
                                : member.access == access_kind::protected_access ? "protected "
                                                                                 : "private ");
    }
    if (member.kind != declaration_kind::function || member.parameters.empty() ||
        member.parameters.front().this_specifier == virtual_specifier::none) {
        return result;
    }
    const auto before = source.text_between(member.span.begin,
                                            member.parameters.front().name_span.begin);
    auto [word, offset] = last_word(before);
    if (word == "in" || word == "inout" || word == "out" || word == "move" || word == "copy" ||
        word == "forward") {
        word = last_word(std::string_view{before}.substr(0, offset)).first;
    }
    else {
        offset = before.size();
    }
    if (word != "virtual" && word != "override" && word != "final") {
        result.emplace_back(advance(member.span.begin, before, offset), "virtual ");
    }
    return result;
}

// The source of `declaration` with the members metafunctions generated for it
// and for the types nested in it, and the access and `virtual` that
// metafunctions gave their written members.
auto printed_source(const source_text& source, const ir_declaration& declaration) -> std::string {
    auto inserted = std::vector<std::pair<source_position, std::string>>{};
    // A member a metafunction replaced is left out, up to its end.
    auto skips = std::map<std::pair<std::uint32_t, std::uint32_t>, source_position>{};
    const auto key = [](source_position position) {
        return std::pair{position.line, position.column};
    };
    const auto collect = [&](const auto& self, const ir_declaration& type) -> void {
        // A member without a place is written before the type's closing brace.
        const auto text = source.text_between(type.span.begin, type.span.end);
        const auto close = text.rfind('}');
        for (const auto& member : type.generated_members) {
            if (member.before) inserted.emplace_back(*member.before, member.text + "\n");
            else if (close != std::string::npos) {
                inserted.emplace_back(advance(type.span.begin, text, close),
                                      "\n" + member.text + "\n");
            }
        }
        for (const auto& span : type.replaced_members) {
            inserted.emplace_back(span.begin, "");
            skips[{span.begin.line, span.begin.column}] = span.end;
        }
        for (const auto& member : type.members) {
            // A generated member is written where its type is.
            if (key(member.span.begin) <= key(type.span.begin)) continue;
            for (auto& specifier : changed_specifiers(source, member)) {
                inserted.push_back(std::move(specifier));
            }
            if (member.kind == declaration_kind::type && !member.is_generated) {
                self(self, member);
            }
        }
    };
    collect(collect, declaration);
    std::stable_sort(inserted.begin(), inserted.end(), [&](const auto& left, const auto& right) {
        return key(left.first) < key(right.first);
    });
    auto result = std::string{};
    auto from = declaration.span.begin;
    for (const auto& [position, text] : inserted) {
        if (key(position) < key(from)) {
            result += text;
            continue;
        }
        result += source.text_between(from, position) + text;
        const auto skip = text.empty() ? skips.find(key(position)) : skips.end();
        from = skip != skips.end() ? skip->second : position;
    }
    return result + source.text_between(from, declaration.span.end);
}

// As upstream's `-pure-cpp2`, the first line that is neither Cpp2, blank, a
// comment, an import, nor an `#include` of a `.h2` file. As upstream, the
// `#include` lines that begin a file with Cpp2 code are reported as Cpp1 syntax.
auto pure_cpp2_diagnostics(const source_text& source) -> std::vector<diagnostic> {
    auto leading = !source.cpp2_sections().empty();
    for (std::size_t index = 0; index < source.lines().size(); ++index) {
        const auto& line = source.lines()[index];
        if (continues_line(source, index)) continue;
        const auto position = source_position{static_cast<std::uint32_t>(index + 1), 1};
        const auto header = include_directive(source, index).header;
        const auto include = !header.empty();
        const auto h2_include = is_h2_header(header);
        if (line.category == source_category::preprocessor && leading && include && !h2_include) {
            return {{"pure-cpp2", diagnostic_severity::error, {position, position},
                     "pure-cpp2 switch disables Cpp1 syntax"}};
        }
        if (line.category != source_category::empty && line.category != source_category::comment) {
            leading = false;
        }
        if (line.category == source_category::preprocessor && !h2_include) {
            return {{"pure-cpp2", diagnostic_severity::error, {position, position},
                "pure-cpp2 switch disables the preprocessor, including #include (except of .h2 "
                "files) - use import instead (note: 'import std;' is implicit in -pure-cpp2)"}};
        }
        if (line.category == source_category::cpp1 &&
            line.text.find_first_not_of(" \t\r") != std::string::npos) {
            return {{"pure-cpp2", diagnostic_severity::error, {position, position},
                     "pure-cpp2 switch disables Cpp1 syntax"}};
        }
    }
    return {};
}

// Whether the code of an interpolation in the string literal `literal` names
// a name beginning with the translator's prefix.
auto interpolation_names_reserved(std::string_view literal) -> bool {
    for (const auto& expression : interpolated_expressions(literal)) {
        for (const auto& value : parse_expression_text(expression).tokens) {
            if (value.kind == expression_token_kind::identifier
                    ? value.text.starts_with(generated_name_prefix)
                    : value.kind == expression_token_kind::string &&
                          interpolation_names_reserved(value.text)) {
                return true;
            }
        }
    }
    return false;
}

auto contains(const source_span& outer, const source_position& inner) -> bool {
    const auto before = [](const source_position& left, const source_position& right) {
        return left.line != right.line ? left.line < right.line : left.column < right.column;
    };
    return !before(inner, outer.begin) && !before(outer.end, inner);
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
        if (chosen == none || (diagnostics[chosen].code == "unsupported-capture" &&
                               key(diagnostics[at].span.begin) <
                                   key(diagnostics[chosen].span.begin))) {
            chosen = at;
        }
    }
    // A `$` outside a capture context yields to an earlier error in its
    // statement or in a statement whose block holds it, which may be the
    // function expression or postcondition that failed to hold it.
    for (auto statement = std::size_t{0}; statement < kept.size(); ++statement) {
        if (kept[statement] == none || diagnostics[kept[statement]].code != "unsupported-capture") {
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
        if (value.code != "unused-loop-label") return false;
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
                other.code != "unused-loop-label" && key(value.span.begin) <= key(other.span.begin) &&
                key(other.span.begin) <= end;
        });
    };
    auto keep = std::vector<diagnostic>{};
    for (const auto& value : diagnostics) {
        if (!hidden(value)) keep.push_back(value);
    }
    diagnostics = std::move(keep);
}

// Translates `source_data`, reading the headers it includes through
// `headers`; for a header, `declarations_only` stops after its declarations.
auto translate(const std::string& source_data, translation_options options,
               included_headers& headers, bool declarations_only) -> translation_result {
    auto result = translation_result{};
    result.options = std::move(options);
    const auto source = source_text::from_bytes(source_data, result.options.experiments);

    result.diagnostics = validate_preprocessor(source);
    auto braces = validate_cpp1_braces(source);
    result.diagnostics.insert(result.diagnostics.end(), braces.begin(), braces.end());
    auto line_ends = validate_cpp1_line_ends(source);
    result.diagnostics.insert(result.diagnostics.end(), line_ends.begin(), line_ends.end());
    const auto source_checks = result.diagnostics.size();
    auto all_tokens = token_list{};
    auto program = ir_program{};
    // The tokens of the declarations generated for function expressions,
    // which follow each section's source tokens, where those leave a `{` open.
    auto swallowed = std::vector<source_span>{};
    for (const auto& section : source.cpp2_sections()) {
        auto tokens = tokenize(source, section.begin_line, section.end_line_exclusive,
                               &result.diagnostics);
        // Before extraction, a function expression is nested where it is written.
        // A section nested too deep is not parsed, and its tokens are not analyzed.
        if (auto too_deep = validate_nesting_depth(tokens)) {
            result.diagnostics.push_back(*std::move(too_deep));
            continue;
        }
        for (const auto& value : tokens) {
            if (value.kind == token_kind::identifier
                    ? value.text.starts_with(generated_name_prefix)
                    : value.kind == token_kind::string_literal &&
                          interpolation_names_reserved(value.text)) {
                result.diagnostics.push_back({"reserved-name", diagnostic_severity::error,
                    value.span, "names beginning with `" + std::string{generated_name_prefix} +
                    "` are reserved for the translator"});
            }
        }
        // A repeated ':' or '=' is reported and read as one.
        tokens.erase(std::unique(tokens.begin(), tokens.end(),
            [&](const token& left, const token& right) {
                if ((left.text != ":" && left.text != "=") || right.text != left.text) return false;
                result.diagnostics.push_back({"repeated-token", diagnostic_severity::error,
                    right.span, left.text == ":"
                        ? "a declaration has one ':' before its type - remove this one"
                        : "'=' is repeated - remove this one"});
                return true;
            }), tokens.end());
        const auto written = tokens;
        auto extracted = extract_function_expressions(std::move(tokens),
                                                      program.function_expressions.size(),
                                                      result.options.experiments);
        auto section_tokens = std::move(extracted.tokens);
        auto open_braces = 0;
        for (auto at = std::size_t{0}; at + 1 < section_tokens.size(); ++at) {
            if (is_function_expression_name(section_tokens[at].text) &&
                section_tokens[at + 1].text == ":") {
                for (; open_braces > 0 && at < section_tokens.size(); ++at) {
                    swallowed.push_back(section_tokens[at].span);
                }
                break;
            }
            if (section_tokens[at].text == "{") ++open_braces;
            if (section_tokens[at].text == "}") --open_braces;
        }
        result.diagnostics.insert(result.diagnostics.end(), extracted.diagnostics.begin(),
                                  extracted.diagnostics.end());
        auto validation_issues = validate_cpp2(section_tokens, result.options.experiments,
                                               extracted.expressions, &source);
        // A regex member's pattern holds no interpolation, so its error replaces the
        // lexer's about the interpolation's text.
        for (const auto& issue : validation_issues) {
            if (issue.code != "regex-metafunction") continue;
            const auto key = [](source_position at) { return std::pair{at.line, at.column}; };
            std::erase_if(result.diagnostics, [&](const diagnostic& value) {
                return value.code == "lexer" && key(issue.span.begin) <= key(value.span.begin) &&
                    key(value.span.begin) <= key(issue.span.end);
            });
        }
        result.diagnostics.insert(result.diagnostics.end(), validation_issues.begin(),
                                  validation_issues.end());
        all_tokens.insert(all_tokens.end(), section_tokens.begin(), section_tokens.end());
        auto parsed = parse_cpp2(source, section_tokens,
                                 parse_options{{}, std::move(extracted.replacements),
                                               result.options.experiments, &written});
        // An `as name` binding is not a conversion.
        std::erase_if(result.diagnostics, [&](const diagnostic& value) {
            return value.code == "mixed-is-as" &&
                std::any_of(parsed.binding_operators.begin(), parsed.binding_operators.end(),
                            [&](const source_span& at) {
                                return at.begin.line == value.span.begin.line &&
                                    at.begin.column == value.span.begin.column;
                            });
        });
        result.diagnostics.insert(result.diagnostics.end(), parsed.diagnostics.begin(), parsed.diagnostics.end());
        auto built = build_ir(parsed.tree, std::move(program));
        program = std::move(built.program);
        program.function_expressions.insert(program.function_expressions.end(),
                                            extracted.expressions.begin(),
                                            extracted.expressions.end());
        result.diagnostics.insert(result.diagnostics.end(), built.diagnostics.begin(), built.diagnostics.end());
    }
    {
        auto names = check_type_function_names(program, find_directive_regions(source));
        result.diagnostics.insert(result.diagnostics.end(), names.begin(), names.end());
    }
    // A namespace-scope object named `_` is also named after its file, so that
    // those of a header and of a file that includes it, or of two translation
    // units, are distinct.
    if (const auto file = file_name_tag(result.options.source_path, source.data());
        !file.empty()) {
        const auto tag = "auto_" + file;
        const auto rename = [&](const auto& self, std::vector<ir_declaration>& declarations) -> void {
            for (auto& declaration : declarations) {
                if (declaration.kind == declaration_kind::namespace_node) {
                    self(self, declaration.members);
                }
                else if (const auto* named = find_symbol(program, declaration.symbol);
                         declaration.kind == declaration_kind::object && named != nullptr &&
                         named->name == "_") {
                    declaration.name.replace(0, 4, tag);
                }
            }
        };
        rename(rename, program.declarations);
    }
    result.tokens = std::move(all_tokens);
    keep_first_error_per_statement(result.tokens, result.diagnostics, source_checks);
    drop_hidden_unused_labels(result.tokens, result.diagnostics);
    // With `patterns`, a missing `is _` is checked after reflection.
    const auto is_parse_error = [&](const diagnostic& value) {
        return value.severity == diagnostic_severity::error &&
            !(result.options.experiments.enabled("patterns") &&
              value.code == "invalid-inspect" && value.message == inspect_wildcard_message);
    };
    const auto parsed_without_errors = std::none_of(result.diagnostics.begin(),
        result.diagnostics.end(), is_parse_error);
    const auto reserve = [&](const std::string& name, source_span span) {
        if (is_cpp2_support_name(name, result.options.experiments)) {
            result.diagnostics.push_back({"reserved-support-name", diagnostic_severity::error,
                span, "'" + name + "' is a Cpp2 support name (cpp2::" + name +
                ") and cannot be declared"});
        }
        // `cpp2_class` is the Cpp1 spelling of `__identifier__class`.
        if (name.starts_with("cpp2_") && is_escapable_cpp1_name(std::string_view{name}.substr(5))) {
            result.diagnostics.push_back({"reserved-name", diagnostic_severity::error, span,
                "'" + name + "' is the Cpp1 spelling of the name '" + name.substr(5) +
                "' (__identifier__" + name.substr(5) + ") and cannot be declared"});
        }
    };
    // The Cpp1 code names `cpp2::` and `std::`, which a namespace, type or type
    // template parameter of that name would hide; a namespace at file scope
    // reopens it.
    const auto reserve_namespace = [&](const std::string& name, source_span span) {
        if (name == "cpp2" || name == "std") {
            result.diagnostics.push_back({"reserved-namespace-name", diagnostic_severity::error,
                span, "'" + name + "' names a namespace the translated code uses (" + name +
                "::), so it can be declared only as a namespace with a body at file scope, which reopens it"});
        }
    };
    for (const auto& declared : program.symbols) {
        reserve(declared.name, declared.span);
        if (declared.kind == declaration_kind::type ||
            (declared.kind == declaration_kind::namespace_node &&
             declared.parent != invalid_symbol)) {
            reserve_namespace(declared.name, declared.span);
        }
    }
    // A namespace alias at file scope does not reopen the namespace.
    for (const auto& declaration : program.declarations) {
        if (declaration.kind == declaration_kind::namespace_node && !declaration.alias.empty()) {
            reserve_namespace(declaration.name, declaration.span);
        }
    }
    // A declaration has the tokens up to the next one, which recovery from
    // its error skips; the declarations generated for function expressions
    // follow the source, within the declarations that hold them.
    auto recovered = std::vector<source_span>{};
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
        if (std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
                        [&](const diagnostic& value) {
                            return is_parse_error(value) && contains(span, value.span.begin);
                        })) {
            recovered.push_back(span);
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
            auto body = std::lower_bound(result.tokens.begin(), result.tokens.end(), span.begin,
                [](const token& value, const source_position& at) {
                    return std::pair{value.span.begin.line, value.span.begin.column} <
                        std::pair{at.line, at.column};
                });
            while (body != result.tokens.end() && body->text != "{" &&
                   contains(span, body->span.begin)) {
                ++body;
            }
            if (body != result.tokens.end() && body->text == "{") span.end = body->span.begin;
        }
        members.push_back(span);
    });
    const auto declaration_dropped = std::any_of(
        result.diagnostics.begin() + static_cast<std::ptrdiff_t>(source_checks),
        result.diagnostics.end(), [&](const diagnostic& value) {
            return is_parse_error(value) &&
                std::none_of(members.begin(), members.end(), [&](const source_span& span) {
                    return contains(span, value.span.begin);
                });
        });
    // The first error of the parse, which no unmatched brace after it caused;
    // a function expression's generated declaration after a brace left open
    // is not where the scopes first went wrong.
    auto first_error = std::optional<diagnostic>{};
    for (const auto& value : result.diagnostics) {
        if (value.severity == diagnostic_severity::error &&
            std::none_of(swallowed.begin(), swallowed.end(), [&](const source_span& span) {
                return contains(span, value.span.begin);
            }) &&
            (!first_error || compare_by_source(value, *first_error))) {
            first_error = value;
        }
    }
    // The headers' declarations are known to the metafunctions, as a header's
    // trait to an `@impl` of it; a header's own are not those it includes.
    const auto included = headers.include(source, program, result.tokens, result.options,
                                         result.diagnostics);
    if (!declarations_only) {
        result.headers = headers.paths();
        add_included_declarations(program, headers, included);
    }
    auto reflected = apply_reflection(std::move(program), result.options.experiments);
    ir_detail::visit_declarations(reflected.program.declarations,
                                  [&](const ir_declaration& declaration) {
        const auto& metaclasses = declaration.metaclasses;
        if (parsed_without_errors &&
            std::find(metaclasses.begin(), metaclasses.end(), "print") != metaclasses.end()) {
            const auto text = printed_source(source, declaration);
            const auto printed = pretty_print_declaration(text);
            result.printed += printed ? *printed + "\n" : "\n" + text + "\n";
        }
    });
    // Metafunctions and the flow analyses see the declarations that recovery
    // from a syntax error left, so they report nothing on a declaration with
    // one, nor on any after a declaration may have been dropped.
    const auto in_recovered = [&](const diagnostic& value) {
        if (declaration_dropped) return true;
        return std::any_of(recovered.begin(), recovered.end(), [&](const source_span& span) {
            return contains(span, value.span.begin);
        });
    };
    // A mixed 'is' and 'as', and with `patterns` a missing `is _`, is
    // confirmed by the parse and the metafunctions of the declarations it
    // uses, so it is not reported when one may have been dropped or a
    // metafunction failed, though on a declaration with a syntax error.
    const auto metafunction_failed = std::any_of(reflected.diagnostics.begin(),
        reflected.diagnostics.end(), [](const diagnostic& value) {
            return value.severity == diagnostic_severity::error;
        });
    std::erase_if(reflected.diagnostics, in_recovered);
    if (declaration_dropped || metafunction_failed) {
        std::erase_if(result.diagnostics, [&](const diagnostic& value) {
            return value.code == "mixed-is-as" ||
                (result.options.experiments.enabled("patterns") &&
                 value.code == "invalid-inspect" && value.message == inspect_wildcard_message);
        });
    }
    result.diagnostics.insert(result.diagnostics.end(), reflected.diagnostics.begin(),
                              reflected.diagnostics.end());
    result.program = std::move(reflected.program);
    result.program.cpp1 = read_cpp1_model(source);
    if (!declarations_only) add_included_cpp1_declarations(result.program.cpp1, headers, included);
    // A file whose functions name their results reads the names its headers
    // take, which only such a file walks.
    auto named_results = false;
    ir_detail::visit_declarations(result.program.declarations, [&](const ir_declaration& value) {
        named_results = named_results || !value.named_returns.empty();
    });
    name_named_return_types(result.program,
                            named_results ? headers.named_return_names_of(included)
                                          : included_named_return_names{});
    if (declarations_only) return result;
    const auto scopes = scope_model{result.program};
    const auto names = name_table{result.program, scopes, result.tokens, &source};
    result.program.references = names.references();
    // The flow analyses also plan the lowering, so they run outside the check
    // registry, before the checks that may read their diagnostics.
    auto safety = analyze_safety(result.program, scopes, result.options.experiments, &names,
                                 result.options.decided ? &*result.options.decided : nullptr);
    std::erase_if(safety.diagnostics, in_recovered);
    result.diagnostics.insert(result.diagnostics.end(), safety.diagnostics.begin(),
                              safety.diagnostics.end());
    run_checks(check_phase::pre_clang, {result.program, scopes, result.tokens, result.options},
               result.diagnostics);
    // Text the lexer could not read, other than a directive, leaves the tokens
    // around it incomplete, so after one only the lexical errors are reported. A brace
    // without its match moves the declarations between it and the missing
    // brace into or out of the wrong scope, so after one only the unmatched
    // braces and the first error are reported: that error is where the scopes
    // may first have gone wrong.
    const auto keep_only = [&](auto&& kept) {
        if (std::none_of(result.diagnostics.begin(), result.diagnostics.end(), kept)) return;
        result.diagnostics.erase(
            std::remove_if(result.diagnostics.begin() + static_cast<std::ptrdiff_t>(source_checks),
                           result.diagnostics.end(),
                           [&](const diagnostic& value) { return !kept(value); }),
            result.diagnostics.end());
    };
    if (std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
                    [](const diagnostic& value) {
                        return value.code == "lexer" &&
                            value.message != directive_in_declaration_message;
                    })) {
        keep_only([](const diagnostic& value) { return value.code == "lexer"; });
    }
    const auto unmatched_brace = [](const diagnostic& value) {
        return value.code == "unterminated-block" || value.code == "unterminated-do-body" ||
            value.code == "unmatched-open-brace" || value.code == "unmatched-close-brace";
    };
    if (std::none_of(result.diagnostics.begin(), result.diagnostics.end(), unmatched_brace)) {
        first_error.reset();
    }
    keep_only([&](const diagnostic& value) {
        return unmatched_brace(value) || (first_error && !compare_by_source(value, *first_error) &&
                                          !compare_by_source(*first_error, value));
    });
    drop_generated_diagnostics(result.program, result.diagnostics);
    if (result.options.pure_cpp2 && !result.has_errors()) {
        const auto pure = pure_cpp2_diagnostics(source);
        result.diagnostics.insert(result.diagnostics.end(), pure.begin(), pure.end());
    }
    std::sort(result.diagnostics.begin(), result.diagnostics.end(), compare_by_source);

    if (!result.has_errors()) {
        auto emitted = emit_cpp1(result.program, scopes, names, source, result.tokens,
                                 result.options,
                                 safety.plan);
        result.cpp1 = std::move(emitted.cpp1);
        result.lowered.main = std::move(emitted.lowered);
        result.lowered.main.path = lowered_path(result.options.source_path);
        result.source_map = result.lowered.main.line_map();
        result.diagnostics.insert(result.diagnostics.end(), emitted.diagnostics.begin(),
                                  emitted.diagnostics.end());
        // The borrow rules mark declarations for every check that reads Clang's facts.
        const auto defaults =
            result.options.default_borrow_rules && result.options.experiments.enabled("invalidated-view");
        if (defaults || !result.options.borrow_rules.empty()) {
            auto loaded = load_borrow_rules(defaults, result.options.borrow_rules);
            if (!loaded.error.empty()) {
                result.diagnostics.push_back({"invalid-borrow-rules", diagnostic_severity::error, {},
                                              loaded.error});
            }
            result.lowered.rules = std::move(loaded.rules);
        }
    }
    return result;
}

}

translation_result translator::translate_source(const std::string& source_data,
                                                translation_options options) const {
    auto headers = included_headers{[](const std::string& text, translation_options header,
                                       included_headers& all) {
        return translate(text, std::move(header), all, true);
    }};
    if (!options.source_path.empty()) headers.enter_input(options.source_path);
    return translate(source_data, std::move(options), headers, false);
}

namespace {

auto internal_error(std::string_view what) -> translation_result {
    auto result = translation_result{};
    result.diagnostics.push_back({"internal-error", diagnostic_severity::error, {},
                                  "internal error: " + std::string{what}});
    return result;
}

}

struct parallel_translator::batch final {
    std::atomic<bool> cancelled{false};
};

parallel_translator::parallel_translator(unsigned worker_count) noexcept
    : worker_count_{worker_count ? worker_count : std::max(1u, std::thread::hardware_concurrency())} {}

void parallel_translator::request_cancel() {
    const auto lock = std::lock_guard{mutex_};
    if (running_.empty()) pending_cancel_ = true;
    for (auto* running : running_) running->cancelled.store(true, std::memory_order_relaxed);
    cancel_effective_ = false;
}

std::vector<file_result> parallel_translator::translate_files(const std::vector<file_request>& requests,
                                                              const std::function<void(file_result&)>& finish) {
    auto results = std::vector<file_result>(requests.size());
    for (std::size_t index = 0; index < requests.size(); ++index) {
        results[index].index = requests[index].index;
    }
    auto state = batch{};
    {
        const auto lock = std::lock_guard{mutex_};
        state.cancelled.store(std::exchange(pending_cancel_, false), std::memory_order_relaxed);
        running_.push_back(&state);
    }
    const auto local_translator = translator{};
    auto next = std::atomic<std::size_t>{0};
    auto futures = std::vector<std::future<void>>{};
    const auto task_count = std::min<std::size_t>(worker_count_, requests.size());
    futures.reserve(task_count);

    const auto translate = [&](std::size_t index) {
        try {
            return local_translator.translate_source(requests[index].source,
                                                     requests[index].options);
        }
        catch (const std::exception& error) {
            return internal_error(error.what());
        }
        catch (...) {
            return internal_error("unknown exception");
        }
    };
    for (std::size_t worker = 0; worker < task_count; ++worker) {
        futures.emplace_back(std::async(std::launch::async, [&] {
            while (!state.cancelled.load(std::memory_order_relaxed)) {
                const auto index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= requests.size()) break;
                results[index].translation = translate(index);
                results[index].completed = true;
                if (!finish) continue;
                auto& diagnostics = results[index].translation.diagnostics;
                try {
                    finish(results[index]);
                }
                catch (const std::exception& error) {
                    diagnostics.push_back(internal_error(error.what()).diagnostics.front());
                }
                catch (...) {
                    diagnostics.push_back(internal_error("unknown exception").diagnostics.front());
                }
            }
        }));
    }
    for (auto& future : futures) future.get();

    const auto lock = std::lock_guard{mutex_};
    std::erase(running_, &state);
    if (state.cancelled.load(std::memory_order_relaxed)) {
        const auto stopped = std::any_of(results.begin(), results.end(),
            [](const file_result& result) { return !result.completed; });
        cancel_effective_ = cancel_effective_ || stopped;
        if (running_.empty()) {
            pending_cancel_ = !cancel_effective_;
            cancel_effective_ = false;
        }
    }
    return results;
}

}
