#include "unit_check.hpp"

#include <algorithm>
#include <filesystem>
#include <string_view>
#include <utility>

#include "check/runner.hpp"
#include "facts.hpp"
#include "ir_walk.hpp"
#include "scope_model.hpp"

namespace cppfrontier {

auto drop_restated(std::vector<diagnostic>& compiled, const std::vector<diagnostic>& typed,
                   const ir_program& program) -> void {
    // The functions that hold a typed error, by where they begin.
    auto functions = std::vector<source_span>{};
    if (!typed.empty()) {
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
            if (value.kind == declaration_kind::function && !value.is_generated) functions.push_back(value.span);
        });
    }
    const auto in_copy = [&](const diagnostic& error, const diagnostic& value) {
        return value.severity == diagnostic_severity::error &&
            std::ranges::any_of(functions, [&](const source_span& function) {
                return function.begin == value.span.begin && function.begin <= error.span.begin &&
                    error.span.end <= function.end;
            });
    };
    const auto restates = [](std::string_view typed_code, std::string_view code) {
        if (typed_code == "mixed-sign-comparison") return code == typed_code;
        // Clang's -Wdangling: "object backing the pointer 'a' will be destroyed ...".
        if (typed_code == "dangling-view") return code == "compiler-warning";
        return typed_code == "narrowing-assignment" && (code == "narrowing-conversion" || code == "compiler-warning");
    };
    // Clang reports the early return of a `?` at the start of its operand,
    // "cannot return 'std::nullopt_t' from ...".
    const auto restates_try = [](const diagnostic& error, const diagnostic& value) {
        return error.code == "try-operator-return-type" && value.code == "return-conversion" &&
            value.span.begin.line == error.span.begin.line && value.span.begin <= error.span.begin &&
            (value.message.starts_with("cannot return 'std::nullopt_t'") ||
             value.message.starts_with("cannot return 'std::unexpected<"));
    };
    // Clang's -Wstring-compare and -Wdeprecated-array-compare, placed at the operator.
    const auto restates_comparison = [](const diagnostic& error, const diagnostic& value) {
        return error.code == "pointer-string-comparison" && value.code == "compiler-warning" &&
            value.span.begin.line == error.span.begin.line &&
            (value.message.starts_with("result of comparison against a string literal") ||
             value.message.starts_with("comparison between two arrays"));
    };
    // Clang's -Wunused-result.
    const auto restates_ignored = [](const diagnostic& error, const diagnostic& value) {
        return error.code == "typed-throws-ignored" && value.code == "compiler-warning" &&
            value.span.begin.line == error.span.begin.line &&
            value.message.starts_with("ignoring return value");
    };
    // Clang's -Wshift-count-*, also of a compound shift, -Wdivision-by-zero
    // and -Wcall-to-pure-virtual-from-ctor-dtor, placed at the operator or
    // the call, on the line of the translator's rule.
    const auto restates_undefined = [](const diagnostic& error, const diagnostic& value) {
        return (error.code == "shift-count" || error.code == "division-by-zero" ||
                error.code == "pure-virtual-call") &&
            (value.code == "undefined-behavior" ||
             (error.code == "shift-count" && value.code == "compiler-warning")) &&
            value.span.begin.line == error.span.begin.line;
    };
    std::erase_if(compiled, [&](const diagnostic& value) {
        return std::ranges::any_of(typed, [&](const diagnostic& error) {
            return error.severity == diagnostic_severity::error &&
                ((restates(error.code, value.code) &&
                  ((error.span.begin <= value.span.begin && value.span.begin <= error.span.end) ||
                   in_copy(error, value))) ||
                 restates_try(error, value) || restates_comparison(error, value) || restates_ignored(error, value) || restates_undefined(error, value));
        });
    });
    // Clang's -Wreturn-stack-address of a return that a typed check reports.
    std::erase_if(compiled, [&](const diagnostic& value) {
        return value.code == "owned-address-return" && std::ranges::any_of(typed, [&](const diagnostic& error) {
            return (error.code == "escaping-borrow" || error.code == "owned-address-return") &&
                error.severity == diagnostic_severity::error && error.span.begin <= value.span.begin &&
                value.span.begin <= error.span.end;
        });
    });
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
    for (auto& lambda : lowered.assumed_const) lambda.file = file;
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

auto add_typed_diagnostics(std::vector<diagnostic>& compiled, const std::vector<diagnostic>& typed,
                           const ir_program& program) -> void {
    drop_restated(compiled, typed, program);
    compiled.insert(compiled.end(), typed.begin(), typed.end());
    std::ranges::stable_sort(compiled, compare_by_source);
}

}
