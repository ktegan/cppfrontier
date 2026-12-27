#include "uncallable_member.hpp"

#include "idioms.hpp"
#include "unit_sources.hpp"

#include "../trait_names.hpp"

#include <clang/AST/RecursiveASTVisitor.h>

#include <algorithm>

namespace cppfrontier {

using namespace clang;

namespace {

constexpr char uncallable_message[] =
    "cpp2:%2: %1 has a member '%0' that cannot be called so, and this would call another function '%0' instead - "
    "write '%0(x)' to call that function, as '%0(x, y)' for 'x.%0(y)'";

// Whether the name of a UFCS call is qualified, `x.T::f()`, so that it names the function called.
auto qualified(const Expr* callee) -> bool {
    const auto* reference = dyn_cast<DeclRefExpr>(callee->IgnoreParenImpCasts());
    return reference && reference->hasQualifier();
}

// Whether `function` is one that `@trait` generates to call an implementation.
auto is_trait_function(const FunctionDecl& function) -> bool {
    const auto* space = dyn_cast<NamespaceDecl>(function.getDeclContext());
    return space && trait_names::trait_of_functions(space->getQualifiedNameAsString());
}

// Whether `record` or a class it derives from declares a member `name`.
auto has_member(const CXXRecordDecl* record, DeclarationName name) -> bool {
    record = record->getDefinition();
    if (!record) return false;
    if (!record->lookup(name).empty()) return true;
    return std::ranges::any_of(record->bases(), [&](const CXXBaseSpecifier& base) {
        const auto* type = base.getType()->getAsCXXRecordDecl();
        return type && has_member(type, name);
    });
}

class finder final : public RecursiveASTVisitor<finder> {
public:
    finder(ASTContext& context, const lowered_unit& lowered)
        : context_{context}, unit_{context.getSourceManager(), lowered}, ufcs_{context} {}

    [[nodiscard]] auto shouldVisitTemplateInstantiations() const -> bool { return true; }

    auto run() -> void {
        for (auto* declaration : context_.getTranslationUnitDecl()->decls()) {
            if (unit_.contains(declaration->getLocation())) TraverseDecl(declaration);
        }
    }

    auto VisitCallExpr(CallExpr* call) -> bool {
        const auto parts = ufcs_.parts(call);
        if (!parts || call->isTypeDependent()) return true;
        const auto target = ufcs_.decode(call);
        if (!target.function || target.how != idioms::ufcs_decoder::form::free || !target.function->getIdentifier() ||
            isa<CXXMethodDecl>(target.function) || qualified(target.call->getCallee()) || is_trait_function(*target.function)) {
            return true;
        }
        const auto arguments = idioms::ufcs_arguments(call, target.call);
        const auto* record = arguments.empty() ? nullptr
            : arguments.front().written->getType().getNonReferenceType()->getAsCXXRecordDecl();
        if (!record || !has_member(record, target.function->getDeclName())) return true;
        auto& diagnostics = context_.getDiagnostics();
        diagnostics.Report(ufcs_.name_location(*parts), diagnostics.getCustomDiagID(DiagnosticsEngine::Error, uncallable_message))
            << target.function->getName() << context_.getRecordType(record) << llvm::StringRef{uncallable_member_code};
        return true;
    }

private:
    ASTContext& context_;
    unit_sources unit_;
    idioms::ufcs_decoder ufcs_;
};

}

auto report_uncallable_members(ASTContext& context, const lowered_unit& lowered) -> void {
    if (!context.getDiagnostics().hasErrorOccurred()) finder{context, lowered}.run();
}

}
