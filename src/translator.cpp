#include <cppfrontier/include_policy.hpp>
#include <cppfrontier/pipeline.hpp>
#include <cppfrontier/translator.hpp>

#include <algorithm>
#include <limits>
#include <map>
#include <cctype>
#include <cstdint>
#include <future>
#include <atomic>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <thread>

#include "autodiff_metafunction.hpp"
#include "borrow_rules.hpp"
#include "check/runner.hpp"
#include "declaration_bindings.hpp"
#include "declaration_rules.hpp"
#include "diagnostic_codes.hpp"
#include "expression_queries.hpp"
#include "generated_members.hpp"
#include "included_headers.hpp"
#include "interpolation.hpp"
#include "ir_walk.hpp"
#include "metafunction_names.hpp"
#include "name_spelling.hpp"
#include "printed_source.hpp"
#include "recovery.hpp"
#include "scope_model.hpp"

namespace cppfrontier {

namespace {

// The file name of the output of the source at `path`, as the CLI writes
// `dir/x.cpp2` to `x.cpp` and `dir/x.h2` to `x.h`.
auto lowered_path(std::string_view path) -> std::string {
    if (path.empty()) path = default_source_name;
    path.remove_prefix(std::min(path.find_last_of("/\\") + 1, path.size()));
    if (path.ends_with(source_extension)) path.remove_suffix(1);
    else if (path.ends_with(header_extension)) return std::string{path.substr(0, path.size() - 1)};
    return std::string{path};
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
            return {{pure_cpp2_code, diagnostic_severity::error, {position, position},
                     "pure-cpp2 switch disables Cpp1 syntax"}};
        }
        if (line.category != source_category::empty && line.category != source_category::comment) {
            leading = false;
        }
        if (line.category == source_category::preprocessor && !h2_include) {
            return {{pure_cpp2_code, diagnostic_severity::error, {position, position},
                "pure-cpp2 switch disables the preprocessor, including #include (except of .h2 "
                "files) - use import instead (note: 'import std;' is implicit in -pure-cpp2)"}};
        }
        if (line.category == source_category::cpp1 &&
            line.text.find_first_not_of(" \t\r") != std::string::npos) {
            return {{pure_cpp2_code, diagnostic_severity::error, {position, position},
                     "pure-cpp2 switch disables Cpp1 syntax"}};
        }
    }
    return {};
}

// Whether the code of an interpolation in the string literal `literal` names
// a name beginning with the translator's prefix.
auto interpolation_names_reserved(std::string_view literal) -> bool {
    for (const auto& expression : interpolated_expressions(literal)) {
        for (const auto& value : expression_tokens(expression)) {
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

// The Cpp2 sections of a file, parsed.
struct parsed_source final {
    ir_program program;
    token_list tokens;
    // The tokens of the declarations generated for function expressions,
    // which follow each section's source tokens, where those leave a `{` open.
    std::vector<source_span> swallowed;
};

auto parse_sections(const source_text& source, const experiment_set& experiments,
                    std::vector<diagnostic>& diagnostics) -> parsed_source {
    auto result = parsed_source{.program = {.grammar = grammar_of(experiments)}};
    for (const auto& section : source.cpp2_sections()) {
        auto tokens = tokenize(source, section.begin_line, section.end_line_exclusive,
                               &diagnostics);
        // Before extraction, a function expression is nested where it is written.
        // A section nested too deep is not parsed, and its tokens are not analyzed.
        if (auto too_deep = validate_nesting_depth(tokens)) {
            diagnostics.push_back(*std::move(too_deep));
            continue;
        }
        for (const auto& value : tokens) {
            if (value.kind == token_kind::identifier
                    ? value.text.starts_with(generated_name_prefix)
                    : value.kind == token_kind::string_literal &&
                          interpolation_names_reserved(value.text)) {
                diagnostics.push_back({reserved_name_code, diagnostic_severity::error,
                    value.span, "names beginning with `" + std::string{generated_name_prefix} +
                    "` are reserved for the translator"});
            }
        }
        // A repeated ':' or '=' is reported and read as one.
        tokens.erase(std::unique(tokens.begin(), tokens.end(),
            [&](const token& left, const token& right) {
                if ((left.text != ":" && left.text != "=") || right.text != left.text) return false;
                diagnostics.push_back({"repeated-token", diagnostic_severity::error,
                    right.span, left.text == ":"
                        ? "a declaration has one ':' before its type - remove this one"
                        : "'=' is repeated - remove this one"});
                return true;
            }), tokens.end());
        const auto written = tokens;
        auto extracted = extract_function_expressions(std::move(tokens),
                                                      result.program.function_expressions.size(),
                                                      experiments);
        auto section_tokens = std::move(extracted.tokens);
        auto open_braces = 0;
        for (auto at = std::size_t{0}; at + 1 < section_tokens.size(); ++at) {
            if (is_function_expression_name(section_tokens[at].text) &&
                section_tokens[at + 1].text == ":") {
                for (; open_braces > 0 && at < section_tokens.size(); ++at) {
                    result.swallowed.push_back(section_tokens[at].span);
                }
                break;
            }
            if (section_tokens[at].text == "{") ++open_braces;
            if (section_tokens[at].text == "}") --open_braces;
        }
        diagnostics.insert(diagnostics.end(), extracted.diagnostics.begin(),
                                  extracted.diagnostics.end());
        auto validation_issues = validate_cpp2(section_tokens, experiments,
                                               extracted.expressions, &source);
        // A regex member's pattern holds no interpolation, so its error replaces the
        // lexer's about the interpolation's text.
        for (const auto& issue : validation_issues) {
            if (issue.code != regex_metafunction_code) continue;
            const auto key = [](source_position at) { return std::pair{at.line, at.column}; };
            std::erase_if(diagnostics, [&](const diagnostic& value) {
                return is_lexical_error(value) && key(issue.span.begin) <= key(value.span.begin) &&
                    key(value.span.begin) <= key(issue.span.end);
            });
        }
        diagnostics.insert(diagnostics.end(), validation_issues.begin(),
                                  validation_issues.end());
        result.tokens.insert(result.tokens.end(), section_tokens.begin(), section_tokens.end());
        auto parsed = parse_cpp2(source, section_tokens,
                                 parse_options{{}, std::move(extracted.replacements),
                                               experiments, &written});
        // An `as name` binding is not a conversion.
        std::erase_if(diagnostics, [&](const diagnostic& value) {
            return value.code == mixed_is_as_code &&
                std::any_of(parsed.binding_operators.begin(), parsed.binding_operators.end(),
                            [&](const source_span& at) {
                                return at.begin.line == value.span.begin.line &&
                                    at.begin.column == value.span.begin.column;
                            });
        });
        diagnostics.insert(diagnostics.end(), parsed.diagnostics.begin(), parsed.diagnostics.end());
        auto built = build_ir(parsed.tree, std::move(result.program));
        result.program = std::move(built.program);
        auto& expressions = result.program.function_expressions;
        expressions.insert(expressions.end(), extracted.expressions.begin(), extracted.expressions.end());
        diagnostics.insert(diagnostics.end(), built.diagnostics.begin(), built.diagnostics.end());
    }
    return result;
}

// A namespace-scope object named `_` is also named after its `file`, so that
// those of a header and of a file that includes it, or of two translation
// units, are distinct.
auto name_anonymous_objects(ir_program& program, const std::string& file) -> void {
    const auto tag = std::string{anonymous_object_prefix} + file + "_";
    const auto rename = [&](const auto& self, std::vector<ir_declaration>& declarations) -> void {
        for (auto& declaration : declarations) {
            if (declaration.kind == declaration_kind::namespace_node) {
                self(self, declaration.members);
            }
            else if (const auto* named = find_symbol(program, declaration.symbol);
                     declaration.kind == declaration_kind::object && named != nullptr &&
                     named->name == "_") {
                declaration.name.replace(0, anonymous_object_prefix.size(), tag);
            }
        }
    };
    rename(rename, program.declarations);
}

// Translates `input`, reading the headers it includes through
// `headers`; for a header, `declarations_only` stops after its declarations.
auto translate_file(const translation_input& input, translation_options options,
                    included_headers& headers, bool declarations_only) -> translation_result {
    auto result = translation_result{.options = std::move(options), .path = input.path};
    const auto source = source_text::from_bytes(input.source, result.options.experiments);

    result.diagnostics = validate_preprocessor(source);
    auto braces = validate_cpp1_braces(source);
    result.diagnostics.insert(result.diagnostics.end(), braces.begin(), braces.end());
    auto line_ends = validate_cpp1_line_ends(source);
    result.diagnostics.insert(result.diagnostics.end(), line_ends.begin(), line_ends.end());
    const auto source_checks = result.diagnostics.size();
    auto [program, tokens, swallowed] = parse_sections(source, result.options.experiments, result.diagnostics);
    {
        auto names = check_type_function_names(program, find_directive_regions(source));
        result.diagnostics.insert(result.diagnostics.end(), names.begin(), names.end());
    }
    if (const auto file = file_name_tag(input.path, source.data()); !file.empty()) {
        name_anonymous_objects(program, file);
    }
    result.tokens = std::move(tokens);
    keep_first_errors(result.tokens, result.diagnostics, source_checks);
    const auto parsed_without_errors = std::none_of(result.diagnostics.begin(),
        result.diagnostics.end(), is_parse_error);
    check_declared_names(program, result.diagnostics);
    const auto recovery = parse_recovery{program, result.tokens, result.diagnostics, source_checks, swallowed};
    // The headers' declarations are known to the metafunctions, as a header's
    // trait to an `@impl` of it; a header's own are not those it includes.
    const auto included = headers.include(source, input.path, program, result.tokens, result.options,
                                         result.diagnostics);
    if (!declarations_only) {
        result.headers = headers.paths();
        add_included_declarations(program, headers, included);
    }
    auto reflected = apply_reflection(std::move(program), result.options.experiments);
    ir_detail::visit_declarations(reflected.program.declarations,
                                  [&](const ir_declaration& declaration) {
        if (parsed_without_errors && has_metafunction(declaration, metafunction_name::print)) {
            result.printed += printed_source(source, declaration);
        }
    });
    const auto follows_error = [&](const diagnostic& value) { return recovery.may_cause(value); };
    // A mixed 'is' and 'as' and a missing `is _` are
    // confirmed by the parse and the metafunctions of the declarations they
    // use, so they are not reported when one may have been dropped or a
    // metafunction failed, though on a declaration with a syntax error.
    const auto metafunction_failed = std::any_of(reflected.diagnostics.begin(),
        reflected.diagnostics.end(), [](const diagnostic& value) {
            return value.severity == diagnostic_severity::error;
        });
    std::erase_if(reflected.diagnostics, follows_error);
    if (recovery.dropped_declaration() || metafunction_failed) {
        std::erase_if(result.diagnostics, [&](const diagnostic& value) {
            return value.code == mixed_is_as_code || value.code == inspect_without_wildcard_code;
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
    auto safety = analyze_safety(result.program, scopes, result.options.experiments, &names);
    std::erase_if(safety.diagnostics, follows_error);
    result.diagnostics.insert(result.diagnostics.end(), safety.diagnostics.begin(),
                              safety.diagnostics.end());
    run_checks(check_phase::pre_clang, {result.program, scopes, result.tokens, result.options},
               result.diagnostics);
    recovery.keep_causes(result.diagnostics);
    drop_generated_diagnostics(result.program, result.diagnostics);
    if (result.options.pure_cpp2 && !result.has_errors()) {
        const auto pure = pure_cpp2_diagnostics(source);
        result.diagnostics.insert(result.diagnostics.end(), pure.begin(), pure.end());
    }
    if (!result.has_errors()) {
        auto emitted = emit_cpp1(result.program, scopes, names, source, input, result.tokens,
                                 result.options, safety.plan);
        result.cpp1 = std::move(emitted.cpp1);
        result.lowered.main = std::move(emitted.lowered);
        result.lowered.main.path = lowered_path(input.path);
        result.source_map = result.lowered.main.line_map();
        result.diagnostics.insert(result.diagnostics.end(), emitted.diagnostics.begin(),
                                  emitted.diagnostics.end());
        // The borrow rules mark declarations for every check that reads Clang's facts.
        const auto defaults = result.options.default_borrow_rules;
        if (defaults || !result.options.borrow_rules.empty()) {
            auto loaded = load_borrow_rules(defaults, result.options.borrow_rules);
            if (!loaded.error.empty()) {
                result.diagnostics.push_back({"invalid-borrow-rules", diagnostic_severity::error, {},
                                              loaded.error});
            }
            result.lowered.rules = std::move(loaded.rules);
        }
    }
    raise_warnings(result.options, result.diagnostics);
    std::stable_sort(result.diagnostics.begin(), result.diagnostics.end(), compare_by_source);
    return result;
}

}

translation_result translator::translate(const translation_input& input, translation_options options) const {
    auto headers = included_headers{[](const translation_input& header, const translation_options& settings,
                                       included_headers& all) {
        return translate_file(header, settings, all, true);
    }};
    if (!input.path.empty()) headers.enter_input(input.path);
    return translate_file(input, std::move(options), headers, false);
}

translation_result translator::translate_source(std::string source, translation_options options) const {
    return translate({.source = std::move(source)}, std::move(options));
}

namespace {

auto internal_error(std::string_view what) -> diagnostic {
    return {"internal-error", diagnostic_severity::error, {}, internal_error_message(what)};
}

// Calls `run()`; the `internal-error` for an exception it throws.
template <typename Run>
auto exception_of(Run&& run) -> std::optional<diagnostic> {
    try {
        run();
        return std::nullopt;
    }
    catch (const std::exception& error) {
        return internal_error(error.what());
    }
    catch (...) {
        return internal_error("unknown exception");
    }
}

}

auto translate_or_report(const translation_input& input, const translation_options& options)
    -> translation_result {
    auto result = translation_result{};
    if (auto error = exception_of([&] { result = translator{}.translate(input, options); })) {
        result = {};
        result.diagnostics.push_back(std::move(*error));
    }
    return result;
}

parallel_translator::parallel_translator(unsigned worker_count) noexcept
    : worker_count_{worker_count ? worker_count : std::max(1u, std::thread::hardware_concurrency())} {}

std::vector<file_result> parallel_translator::translate_files(const std::vector<file_request>& requests,
                                                              const std::function<void(file_result&)>& finish) {
    auto results = std::vector<file_result>(requests.size());
    for (std::size_t index = 0; index < requests.size(); ++index) {
        results[index].index = requests[index].index;
    }
    auto next = std::atomic<std::size_t>{0};
    auto futures = std::vector<std::future<void>>{};
    const auto task_count = std::min<std::size_t>(worker_count_, requests.size());
    futures.reserve(task_count);

    for (std::size_t worker = 0; worker < task_count; ++worker) {
        futures.emplace_back(std::async(std::launch::async, [&] {
            for (;;) {
                const auto index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= requests.size()) break;
                results[index].translation =
                    translate_or_report(requests[index].input, requests[index].options);
                if (!finish) continue;
                if (auto error = exception_of([&] { finish(results[index]); })) {
                    results[index].translation.diagnostics.push_back(std::move(*error));
                }
            }
        }));
    }
    for (auto& future : futures) future.get();
    return results;
}

auto raise_warnings(const translation_options& options, std::vector<diagnostic>& diagnostics) -> void {
    for (auto& value : diagnostics) {
        if (value.severity == diagnostic_severity::warning &&
            (options.warnings_are_errors || options.error_codes.contains(value.code))) {
            value.severity = diagnostic_severity::error;
        }
    }
}

}
