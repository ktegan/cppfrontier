#pragma once

#include <cppfrontier/translator.hpp>

#include "../../src/check/runner.hpp"
#include "../../src/clang/binder.hpp"
#include "../../src/scope_model.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace test_support {

inline auto clang() -> const cppfrontier::clang_session& {
    static const auto value = cppfrontier::clang_session{};
    return value;
}

// The translation of `source` with the diagnostics of the typed checks,
// which run on Clang's facts of a translation without errors, as the
// translator's default path does. Clang's own diagnostics are not added.
inline auto translate_checked(const std::string& source, cppfrontier::translation_options options = {})
    -> cppfrontier::translation_result {
    if (options.source_path.empty()) options.source_path = "typed.cpp2";
    auto result = cppfrontier::translator{}.translate_source(source, options);
    if (result.has_errors()) return result;
    const auto bound = cppfrontier::bind_translation(clang(), result.lowered, "typed.cpp");
    if (bound.facts == nullptr) return result;
    const auto scopes = cppfrontier::scope_model{result.program};
    auto typed = std::vector<cppfrontier::diagnostic>{};
    cppfrontier::run_checks(cppfrontier::check_phase::typed,
                            {result.program, scopes, result.tokens, result.options, bound.facts.get()}, typed);
    std::ranges::stable_sort(typed, [](const auto& a, const auto& b) { return a.span.begin < b.span.begin; });
    result.diagnostics.insert(result.diagnostics.end(), typed.begin(), typed.end());
    return result;
}

}
