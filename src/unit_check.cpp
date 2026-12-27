#include "unit_check.hpp"

#include <algorithm>
#include <filesystem>
#include <string_view>
#include <utility>

#include "check/runner.hpp"
#include "diagnostic_codes.hpp"
#include "facts.hpp"
#include "ir_walk.hpp"
#include "scope_model.hpp"

namespace cppfrontier {

namespace {

// Whether `rule` is the one that the typed check with `code` reports by its own rules.
auto restates(std::string_view code, clang_rule rule) -> bool {
    switch (rule) {
    case clang_rule::narrowing: return code == narrowing_assignment_code;
    case clang_rule::empty_return: return code == try_operator_return_type_code;
    case clang_rule::address_comparison: return code == pointer_string_comparison_code;
    case clang_rule::ignored_result: return code == typed_throws_ignored_code;
    case clang_rule::shift_count: return code == shift_count_code;
    case clang_rule::division_by_zero: return code == division_by_zero_code;
    case clang_rule::pure_virtual_call: return code == pure_virtual_call_code;
    case clang_rule::returned_address:
        return code == escaping_borrow_code || code == owned_address_return_code || code == dangling_view_code;
    case clang_rule::dangling: return code == dangling_view_code;
    case clang_rule::other: return false;
    }
    return false;
}

auto within(const source_span& outer, const source_position& at) -> bool {
    return outer.begin <= at && at <= outer.end;
}

}

auto with_typed(std::vector<compiled_diagnostic> compiled, const std::vector<diagnostic>& typed,
                const translation_result& translation) -> std::vector<diagnostic> {
    // The functions that hold a typed error, by where they begin.
    auto functions = std::vector<source_span>{};
    if (!typed.empty()) {
        ir_detail::visit_declarations(translation.program.declarations, [&](const ir_declaration& value) {
            if (value.kind == declaration_kind::function && !value.is_generated) functions.push_back(value.span);
        });
    }
    const auto in_copy = [&](const diagnostic& error, const diagnostic& value) {
        return value.severity == diagnostic_severity::error &&
            std::ranges::any_of(functions, [&](const source_span& function) {
                return function.begin == value.span.begin && within(function, error.span.begin) &&
                    within(function, error.span.end);
            });
    };
    const auto placed_alike = [&](const diagnostic& error, const compiled_diagnostic& value) {
        const auto at = value.span.begin;
        switch (value.rule) {
        // Clang reports the early return of a `?` at the start of its operand.
        case clang_rule::empty_return: return at.line == error.span.begin.line && at <= error.span.begin;
        // Clang places these at the operator or the call, on the line of the typed error.
        case clang_rule::address_comparison:
        case clang_rule::ignored_result:
        case clang_rule::shift_count:
        case clang_rule::division_by_zero:
        case clang_rule::pure_virtual_call: return at.line == error.span.begin.line;
        case clang_rule::returned_address: return within(error.span, at);
        default: return within(error.span, at) || in_copy(error, value);
        }
    };
    auto result = std::vector<diagnostic>{};
    for (auto& value : compiled) {
        const auto restated = std::ranges::any_of(typed, [&](const diagnostic& error) {
            // The runtime's assertion has the typed check's own code.
            const auto same = restates(error.code, value.rule) ||
                (error.code == mixed_sign_comparison_code && value.code == error.code);
            return error.severity == diagnostic_severity::error && same && placed_alike(error, value);
        });
        if (!restated) result.push_back(std::move(value));
    }
    result.insert(result.end(), typed.begin(), typed.end());
    raise_warnings(translation.options, result);
    std::ranges::stable_sort(result, compare_by_source);
    return result;
}

auto session_options_of(const translation_options& options) -> clang_session_options {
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

auto as_unit_file(lowered_file lowered, std::string path, std::uint32_t file) -> lowered_file {
    lowered.path = std::move(path);
    for (auto& range : lowered.map) range.node.file = file;
    return lowered;
}

auto run_typed_checks(const facts& types, std::span<const translation_result* const> files, std::size_t count)
    -> std::vector<std::vector<diagnostic>> {
    auto known = std::vector<file_facts>{};
    known.reserve(files.size());
    auto unit = unit_files{.all = types, .files = {}};
    for (std::uint32_t file = 0; file < files.size(); ++file) {
        unit.files.push_back({files[file]->program, known.emplace_back(types, file)});
    }
    auto result = std::vector<std::vector<diagnostic>>(files.size());
    for (std::size_t file = 0; file < count; ++file) {
        const auto& checked = *files[file];
        const auto scopes = scope_model{checked.program};
        run_checks(check_phase::typed,
                   {checked.program, scopes, checked.tokens, checked.options, &known[file], &unit}, result[file]);
    }
    return result;
}

}
