#include "compile.hpp"

#include "backend.hpp"
#include "binder.hpp"
#include "declared_noexcept.hpp"
#include "delete_through_base.hpp"
#include "diag.hpp"
#include "finish_parse.hpp"
#include "move_copies.hpp"
#include "one_value_initializer.hpp"
#include "uncallable_member.hpp"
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
                  const std::function<void(const clang_facts&)>& analyze) -> void {
    report_move_copies(sema, lowered);
    report_uncallable_members(context, lowered);
    report_declared_noexcept(sema, lowered);
    report_delete_through_base(context, lowered);
    report_unused_operators(sema, lowered);
    report_one_value_initializers(sema, lowered);
    translator.translate(context, sema);
    if (analyze) analyze(*bind_facts(lowered, context));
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
    const auto run = clang_run_options{
        .object = options.object,
        .debug_info = options.debug_info,
        .optimization = options.optimization,
        .begin = [&](ASTContext& context) { translator.begin(context); },
        .analyze = [&](ASTContext& context, Sema& sema) {
            finish_parse(context, sema, lowered, translator, options.analyze);
        }};
    const auto compiled = run_clang(session, lowered.main.text, path, files, run, translator);
    return compile_results(translator, session, compiled);
}

}
