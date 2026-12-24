#pragma once

#include "compile.hpp"

#include <functional>
#include <optional>
#include <vector>

// The end of a parse, for `compile_lowered` and the language server's
// `document_checker`.

namespace clang {
class ASTContext;
class Sema;
}

namespace cppfrontier {

class clang_facts;
class diag_translator;

// The decisions of another round, when a parse with errors of a unit lowered
// with `decided`, unless null, finds some, whose sites are added to `sites`.
// Otherwise the parse is final: reports what Clang does not, translates the
// diagnostics so far, and runs `analyze`, unless empty, on the facts.
[[nodiscard]] auto finish_parse(clang::ASTContext& context, clang::Sema& sema, const lowered_unit& lowered,
                                diag_translator& translator, const decisions* decided,
                                const std::function<void(const clang_facts&)>& analyze, std::vector<decided_site>& sites)
    -> std::optional<decisions>;

// The translator's results for a parse that Clang `compiled`: a warning
// phrased as an error fails it too, and an error about the precompiled
// runtime, which no longer matches its input files or is missing, says how to
// build it again.
[[nodiscard]] auto compile_results(diag_translator& translator, const clang_session& session, bool compiled)
    -> compiled_translation;

}
