#include "delete_through_base.hpp"

#include "idioms.hpp"

#include <clang/AST/DeclTemplate.h>
#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Basic/SourceManager.h>

#include <algorithm>
#include <map>

namespace cppfrontier {

using namespace clang;

namespace {

// The specialization of the standard class template `name` that `type` is, or null.
auto standard(QualType type, StringRef name) -> const ClassTemplateSpecializationDecl* {
    const auto* record = dyn_cast_or_null<ClassTemplateSpecializationDecl>(type->getAsCXXRecordDecl());
    return record && record->isInStdNamespace() && record->getIdentifier() && record->getName() == name ? record
                                                                                                         : nullptr;
}

auto virtual_destructor(const CXXRecordDecl* record) -> bool {
    if (const auto* destructor = record->getDestructor()) return destructor->isVirtual();
    // Not yet declared: implicitly virtual when a base's is.
    return std::ranges::any_of(record->bases(), [](const CXXBaseSpecifier& base) {
        const auto* declaration = base.getType()->getAsCXXRecordDecl();
        return declaration && virtual_destructor(declaration);
    });
}

class finder final : public RecursiveASTVisitor<finder> {
public:
    finder(ASTContext& context, const lowered_unit& lowered)
        : context_{context}, sources_{context.getSourceManager()}, lowered_{lowered},
          id_{context.getDiagnostics().getCustomDiagID(
              DiagnosticsEngine::Warning,
              "cpp2:delete-through-base: converting %0 to %1 deletes the %2 it owns as a %3, whose destructor is not virtual - make %3 "
                  "@polymorphic_base or give it a virtual destructor, or hold it in a std::shared_ptr, which "
                  "deletes it as a %2")} {}

    [[nodiscard]] auto shouldVisitTemplateInstantiations() const -> bool { return true; }
    [[nodiscard]] auto shouldVisitImplicitCode() const -> bool { return true; }

    auto TraverseDecl(Decl* declaration) -> bool {
        if (declaration && !isa<TranslationUnitDecl>(declaration) && declaration->getLocation().isValid() &&
            !translated(sources_.getFileID(sources_.getExpansionLoc(declaration->getLocation())))) {
            return true;
        }
        return RecursiveASTVisitor::TraverseDecl(declaration);
    }

    auto VisitCXXConstructExpr(CXXConstructExpr* value) -> bool {
        if (value->getNumArgs() > 0) check(value->getConstructor(), value->getArg(0));
        return true;
    }

    auto VisitCallExpr(CallExpr* call) -> bool {
        // `cpp2::impl::braced<T>(x)` constructs its `T` in the runtime.
        if (const auto* construct = idioms::braced_construction(call); construct && call->getNumArgs() == 1) {
            check(construct->getConstructor(), call->getArg(0));
            return true;
        }
        const auto* method = dyn_cast_or_null<CXXMethodDecl>(call->getDirectCallee());
        if (method == nullptr || (method->getOverloadedOperator() != OO_Equal &&
                                  !(method->getIdentifier() && method->getName() == "reset"))) {
            return true;
        }
        // An operator call's first argument is its object.
        const auto first = isa<CXXOperatorCallExpr>(call) ? 1U : 0U;
        if (call->getNumArgs() > first) check(method, call->getArg(first));
        return true;
    }

private:
    ASTContext& context_;
    const SourceManager& sources_;
    const lowered_unit& lowered_;
    unsigned id_;
    std::map<FileID, bool> translated_;

    // The main file, or a lowered header.
    [[nodiscard]] auto translated(FileID file) -> bool {
        if (file == sources_.getMainFileID() || (file.isValid() && file == sources_.getPreambleFileID())) return true;
        const auto [found, added] = translated_.try_emplace(file, false);
        if (!added) return found->second;
        const auto entry = sources_.getFileEntryRefForID(file);
        found->second = entry && std::ranges::any_of(lowered_.headers, [&](const lowered_file& header) {
            const auto path = sources_.getFileManager().getOptionalFileRef(header.path);
            return path && &path->getFileEntry() == &entry->getFileEntry();
        });
        return found->second;
    }

    // `method` of `std::unique_ptr<B>` taking `argument`, an owner of a D.
    auto check(const CXXMethodDecl* method, const Expr* argument) -> void {
        if (method == nullptr) return;
        const auto* owner = standard(context_.getRecordType(method->getParent()), "unique_ptr");
        if (owner == nullptr || owner->getTemplateArgs().size() != 2) return;
        const auto* base = owner->getTemplateArgs()[0].getAsType()->getAsCXXRecordDecl();
        if (base == nullptr || !standard(owner->getTemplateArgs()[1].getAsType(), "default_delete")) return;
        const auto* value = idioms::strip(argument);
        auto type = value->getType().getNonReferenceType();
        if (const auto* held = standard(type, "unique_ptr")) type = held->getTemplateArgs()[0].getAsType();
        else if (type->isPointerType()) type = type->getPointeeType();
        else return;
        const auto* derived = type->getAsCXXRecordDecl();
        if (derived == nullptr || !derived->hasDefinition() || !base->hasDefinition() ||
            derived->getCanonicalDecl() == base->getCanonicalDecl() || !derived->isDerivedFrom(base) ||
            virtual_destructor(base)) {
            return;
        }
        context_.getDiagnostics().Report(value->getBeginLoc(), id_)
            << value->getType().getNonReferenceType() << context_.getRecordType(method->getParent())
            << context_.getRecordType(derived) << context_.getRecordType(base);
    }
};

}

auto report_delete_through_base(ASTContext& context, const lowered_unit& lowered) -> void {
    finder{context, lowered}.TraverseAST(context);
}

}
