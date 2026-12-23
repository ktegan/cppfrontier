#pragma once

#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include "../../src/check/runner.hpp"
#include "../../src/clang/binder.hpp"
#include "../../src/clang/compile.hpp"
#include "../../src/scope_model.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace cppfrontier::test {

inline auto clang_session_for_tests() -> const clang_session& {
    static const auto value = clang_session{};
    return value;
}

// The translation of `source` with, when it has no errors, the typed checks'
// diagnostics on Clang's facts of it added in source order.
inline auto translate_typed(const std::string& source, translation_options options = {}) -> translation_result {
    auto result = translator{}.translate_source(source, options);
    if (result.has_errors()) return result;
    const auto bound = bind_translation(clang_session_for_tests(), result.lowered, "typed.cpp");
    REQUIRE(bound.facts != nullptr);
    for (const auto& issue : bound.unit.diagnostics()) {
        UNSCOPED_INFO("clang " << issue.line << ":" << issue.column << ": " << issue.message);
    }
    const auto scopes = scope_model{result.program};
    auto typed = std::vector<diagnostic>{};
    run_checks(check_phase::typed, {result.program, scopes, result.tokens, result.options, bound.facts.get()}, typed);
    result.diagnostics.insert(result.diagnostics.end(), typed.begin(), typed.end());
    std::ranges::stable_sort(result.diagnostics,
                             [](const auto& a, const auto& b) { return a.span.begin < b.span.begin; });
    return result;
}

// Clang's diagnostics on the translation of `source`, phrased for Cpp2, as
// the CLI reports them for the file `path` (`x.cpp2`, or `x.h2` for a header).
inline auto compile_phrased(const std::string& source, translation_options options = {}, const std::string& path = "typed.cpp2")
    -> compiled_translation {
    options.source_path = path;
    if (path.ends_with(".h2")) options.header_guard = "TYPED_H_CPP2";
    const auto result = translator{}.translate_source(source, options);
    for (const auto& issue : result.diagnostics) UNSCOPED_INFO("translator: " << issue.message);
    REQUIRE_FALSE(result.has_errors());
    auto compiled = compile_lowered(clang_session_for_tests(), result.lowered, path.substr(0, path.size() - 1));
    for (const auto& issue : compiled.elsewhere) UNSCOPED_INFO("elsewhere: " << issue.message);
    return compiled;
}

}
