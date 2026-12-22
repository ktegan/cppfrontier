#pragma once

#include "compile.hpp"
#include "phrasing.hpp"

#include <clang/AST/ASTContext.h>
#include <clang/Basic/Diagnostic.h>

#include <map>
#include <string>
#include <vector>

// Clang's diagnostics on a translation's lowered text as Cpp2 diagnostics.

namespace clang {
class FunctionDecl;
class Sema;
}

namespace cppfrontier {

// Collects Clang's diagnostics, with their types spelled in Cpp2 once the
// AST exists, and turns each warning or error into one Cpp2 diagnostic:
// - placed on the Cpp2 node that the lowered map tags its location with (a
//   CPP2_UFCS call on its function's name), or, for one in a header, at the
//   first note in the translated file, which is where an instantiation that
//   failed was requested;
// - one error per Cpp2 statement, since later ones are cascades of the first;
// - phrased by `phrase`, a runtime `cpp2:<code>:` assertion with its code;
// - with its notes on user code only, reduced to pointers ("candidate 'f'",
//   "instantiated here as 'show<int>'").
class diag_translator final : public clang::DiagnosticConsumer {
public:
    explicit diag_translator(const lowered_unit& lowered);

    // The AST of the parse, whose types the diagnostics after this name.
    auto begin(clang::ASTContext& context) -> void;
    void HandleDiagnostic(clang::DiagnosticsEngine::Level level, const clang::Diagnostic& info) override;
    // Translates the diagnostics so far, while the AST lives, which places a
    // failed call's diagnostic on its argument; `sema` resolves a UFCS call
    // that no form takes again, for the message of the constraint that failed.
    auto translate(clang::ASTContext& context, clang::Sema& sema) -> void;
    // Translates the rest, and returns them all.
    [[nodiscard]] auto results() -> compiled_translation;
    // Where each error so far is: its location, or else its first note's,
    // in the translated file (file 0), or else its location in a lowered
    // header (file n for header n - 1), with the offset there.
    [[nodiscard]] auto error_places() const -> std::vector<std::pair<std::uint32_t, std::uint32_t>>;

private:
    auto translate_group(const clang_report_group& group, clang::ASTContext* context) -> void;
    // The diagnostic of `group`, or, at `call`, the same diagnostic without notes.
    auto translate_at(const clang_report_group& group, clang::ASTContext* context,
                      std::optional<std::uint32_t> call) -> void;

    // The messages of the `requires C else "message"` clauses whose `C` the
    // notes of `group` say is not satisfied.
    [[nodiscard]] auto constraint_messages(const clang_report_group& group) const -> std::vector<std::string>;
    // What Clang reports for the calls `obj.f(args...)` and `f(obj, args...)` of
    // the failed UFCS call whose `ufcs_receiver::operator()` is `receiver`.
    [[nodiscard]] auto ufcs_reports(const clang::FunctionDecl& receiver) -> clang_report_group;

    // The lowered header that a file of the parse is, or -1.
    auto header_of(const clang::SourceManager& sources, clang::FileID file) -> int;
    // The file of lowered header `header`, as `header_of` found it, or an invalid one.
    [[nodiscard]] auto header_file(std::size_t header) const -> clang::FileID;

    const lowered_unit& lowered_;
    const lowered_file& main_;
    clang::ASTContext* context_ = nullptr;
    clang::Sema* sema_ = nullptr;
    std::map<clang::FileID, int> headers_;
    std::vector<clang_report_group> groups_;
    std::size_t translated_ = 0;
    compiled_translation result_;
    // The statements or declarations that have an error.
    std::vector<cpp2_ref> failed_;
};

}
