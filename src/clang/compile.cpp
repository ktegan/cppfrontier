#include "compile.hpp"

#include "backend.hpp"
#include "binder.hpp"
#include "decide.hpp"
#include "declared_noexcept.hpp"
#include "delete_through_base.hpp"
#include "diag.hpp"
#include "finish_parse.hpp"
#include "unknown_holder.hpp"
#include "one_value_initializer.hpp"
#include "unread_capture.hpp"
#include "unused_operator.hpp"

#include <algorithm>
#include <utility>

namespace cppfrontier {

using namespace clang;

auto compiled_translation::has_errors() const -> bool {
    const auto error = [](const diagnostic& value) { return value.severity == diagnostic_severity::error; };
    return std::ranges::any_of(diagnostics, error) ||
        std::ranges::any_of(headers, [&](const auto& list) { return std::ranges::any_of(list, error); }) ||
        std::ranges::any_of(elsewhere, [](const clang_diagnostic& value) {
            return value.severity >= clang_severity::error;
        });
}

auto finish_parse(ASTContext& context, Sema& sema, const lowered_unit& lowered, diag_translator& translator,
                  const decisions* decided, const std::function<void(const clang_facts&)>& analyze,
                  std::vector<decided_site>& sites) -> std::optional<decisions> {
    // A parse without errors decides nothing, since every last use it moves compiles.
    if (decided != nullptr && context.getDiagnostics().hasErrorOccurred()) {
        translator.translate(context, sema);
        auto next = decide(context, sema, lowered, translator.error_places(), *decided, sites);
        if (next != *decided) return next;
    }
    if (auto next = report_copies(context, sema, lowered, decided)) return next;
    report_unknown_holders(context, lowered);
    report_declared_noexcept(sema, lowered);
    report_delete_through_base(context, lowered);
    report_unused_operators(sema, lowered);
    report_one_value_initializers(sema, lowered);
    report_unread_captures(context, lowered);
    translator.translate(context, sema);
    if (analyze) analyze(*bind_facts(lowered, context));
    return std::nullopt;
}

auto compile_results(diag_translator& translator, const clang_session& session, bool compiled)
    -> compiled_translation {
    auto result = translator.results();
    const auto& pch = session.pch_path().string();
    for (auto& value : result.elsewhere) {
        if (!pch.empty() && value.message.find(pch) != std::string::npos) {
            value.message += "; rebuild the precompiled runtime with 'cmake --build " +
                session.pch_path().parent_path().parent_path().parent_path().string() + "'";
        }
    }
    const auto error = [](const diagnostic& value) { return value.severity == diagnostic_severity::error; };
    result.compiled = compiled && std::ranges::none_of(result.diagnostics, error) &&
        std::ranges::none_of(result.headers, [&](const auto& list) { return std::ranges::any_of(list, error); });
    return result;
}

auto compile_lowered(const clang_session& session, const lowered_unit& lowered, const std::string& path,
                     const std::vector<clang_file>& files, const compile_options& options) -> compiled_translation {
    auto translator = diag_translator{lowered};
    auto next = std::optional<decisions>{};
    auto sites = std::vector<decided_site>{};
    const auto run = clang_run_options{
        .object = options.object,
        .debug_info = options.debug_info,
        .optimization = options.optimization,
        .begin = [&](ASTContext& context) { translator.begin(context); },
        .analyze = [&](ASTContext& context, Sema& sema) {
            next = finish_parse(context, sema, lowered, translator, options.decided, options.analyze, sites);
        }};
    const auto compiled = run_clang(session, lowered.main.text, path, files, run, translator);
    auto result = compile_results(translator, session, compiled);
    result.next = std::move(next);
    result.sites = std::move(sites);
    return result;
}

auto decision_rounds(decisions first,
                     const std::function<std::optional<compiled_translation>(const decisions&)>& compile)
    -> std::optional<decided_translation> {
    auto result = decided_translation{.compiled = {}, .decided = std::move(first)};
    for (;;) {
        auto compiled = compile(result.decided);
        if (!compiled) return std::nullopt;
        result.compiled = std::move(*compiled);
        ++result.rounds;
        result.sites.insert(result.sites.end(), result.compiled.sites.begin(), result.compiled.sites.end());
        if (!result.compiled.next || result.decided.at_bound()) break;
        result.decided = std::move(*result.compiled.next);
        if (result.rounds + 1 == max_rounds) result.decided.reach_bound();
    }
    if (result.decided.at_bound()) {
        result.compiled.diagnostics.push_back(
            {{.code = "decision-round-bound", .severity = diagnostic_severity::warning,
              .message = "the decision round reached its bound of " + std::to_string(max_rounds) +
                 " parses: every last use is unmoved and every function "
                 "expression whose body may change a capture is mutable"}});
    }
    return result;
}

auto compile_decided(const clang_session& session, const std::string& path,
                     const std::function<lowered_input(const decisions&)>& lower, const compile_options& options)
    -> decided_translation {
    return *decision_rounds({}, [&](const decisions& decided) -> std::optional<compiled_translation> {
        const auto input = lower(decided);
        auto round = options;
        round.decided = &decided;
        return compile_lowered(session, input.lowered, path, input.files, round);
    });
}

}
