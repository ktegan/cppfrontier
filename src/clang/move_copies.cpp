#include "move_copies.hpp"

#include "argument_copies.hpp"
#include "idioms.hpp"
#include "unit_sources.hpp"

#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Lex/Lexer.h>
#include <clang/Sema/Sema.h>

#include <algorithm>
#include <set>

namespace cppfrontier {

using namespace clang;

namespace {

constexpr char copies_message[] =
    "cpp2:%3: 'move %0' copies '%0', %select{since %1 has no move constructor|which is const here}2 - "
    "write 'copy %0' if a copy is meant";

class finder final : public RecursiveASTVisitor<finder> {
public:
    finder(Sema& sema, const lowered_unit& lowered)
        : context_{sema.getASTContext()}, sources_{context_.getSourceManager()}, lowered_{lowered},
          unit_{sources_, lowered}, ufcs_{context_} {}

    [[nodiscard]] auto shouldVisitImplicitCode() const -> bool { return true; }

    auto run() -> void {
        for (auto* declaration : context_.getTranslationUnitDecl()->decls()) {
            if (unit_.contains(declaration->getLocation())) TraverseDecl(declaration);
        }
    }

    auto VisitCXXConstructExpr(CXXConstructExpr* construct) -> bool {
        check(construct->getConstructor(), {construct->getArgs(), construct->getNumArgs()});
        return true;
    }

    auto VisitCallExpr(CallExpr* call) -> bool {
        if (ufcs_.parts(call)) {
            if (!call->isTypeDependent()) check_ufcs(*call);
            return true;
        }
        const auto* method = dyn_cast_or_null<CXXMethodDecl>(call->getDirectCallee());
        const auto object = isa<CXXOperatorCallExpr>(call) && method && !method->isStatic() ? 1U : 0U;
        check(call->getDirectCallee(), llvm::ArrayRef<const Expr*>{call->getArgs(), call->getNumArgs()}.drop_front(object));
        return true;
    }

private:
    auto check(const FunctionDecl* function, llvm::ArrayRef<const Expr*> arguments) -> void {
        for (unsigned at = 0; at < arguments.size(); ++at) {
            if (is_written(arguments[at]) && copies_.fate(function, at).copied) report(*arguments[at]);
        }
    }

    // The idiom passes on what it is given, by value with a constructor.
    auto check_ufcs(const CallExpr& call) -> void {
        const auto target = ufcs_.decode(&call);
        if (!target.function) return;
        for (const auto& [written, passed, index] : idioms::ufcs_arguments(&call, target.call)) {
            if (!is_written(written)) continue;
            const auto* construct = dyn_cast<CXXConstructExpr>(passed->IgnoreImplicitAsWritten());
            const auto value = construct ? copies_.fate(construct->getConstructor(), 0)
                : index              ? copies_.fate(target.function, *index) : argument_fate{};
            if (value.copied) report(*written);
        }
    }

    // Whether `value` is a `move x` as written.
    auto is_written(const Expr* value) -> bool {
        const auto* call = dyn_cast<CallExpr>(idioms::strip(value));
        if (!call || !idioms::moved_operand(call)) return false;
        const auto at = sources_.getSpellingLoc(call->getBeginLoc());
        const auto file = unit_.file_of(sources_.getFileID(at));
        if (!file) return false;
        const auto& text = *file == 0 ? lowered_.main : lowered_.headers[*file - 1];
        const auto offset = sources_.getFileOffset(at);
        const auto* range = text.innermost(offset, [](const lowered_range& each) { return each.note_as<move_note>() != nullptr; });
        return range != nullptr && range->begin == offset;
    }

    auto report(const Expr& value) -> void {
        const auto* call = cast<CallExpr>(idioms::strip(&value));
        if (!reported_.insert(call).second) return;
        const auto* moved = call->getArg(0);
        const auto type = moved->getType().getNonReferenceType();
        const auto name = Lexer::getSourceText(CharSourceRange::getTokenRange(moved->getSourceRange()), sources_,
                                               context_.getLangOpts());
        auto& diagnostics = context_.getDiagnostics();
        diagnostics.Report(call->getBeginLoc(), diagnostics.getCustomDiagID(DiagnosticsEngine::Warning, copies_message))
            << name << type.getUnqualifiedType() << (type.isConstQualified() ? 1 : 0) << llvm::StringRef{move_copies_code};
    }

    ASTContext& context_;
    const SourceManager& sources_;
    const lowered_unit& lowered_;
    unit_sources unit_;
    idioms::ufcs_decoder ufcs_;
    argument_copies copies_;
    std::set<const CallExpr*> reported_;
};

}

auto report_move_copies(Sema& sema, const lowered_unit& lowered) -> void {
    if (sema.getDiagnostics().hasErrorOccurred()) return;
    const auto moves = [](const lowered_file& file) {
        return std::ranges::any_of(file.map, [](const lowered_range& range) { return range.note_as<move_note>() != nullptr; });
    };
    if (moves(lowered.main) || std::ranges::any_of(lowered.headers, moves)) finder{sema, lowered}.run();
}

}
