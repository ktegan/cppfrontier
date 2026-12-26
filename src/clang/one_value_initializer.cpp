#include "one_value_initializer.hpp"

#include "idioms.hpp"
#include "unit_sources.hpp"

#include <clang/AST/DeclTemplate.h>
#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Lex/Lexer.h>
#include <clang/Sema/EnterExpressionEvaluationContext.h>
#include <clang/Sema/Initialization.h>

#include <algorithm>
#include <set>
#include <utility>

namespace cppfrontier {

using namespace clang;

namespace {

// The function `name` of the runtime's namespace `cpp2::impl` that `call` calls.
auto runtime_function(const CallExpr* call) -> StringRef {
    const auto* function = call->getDirectCallee();
    if (!function || !function->getIdentifier()) return {};
    const auto* scope = dyn_cast<NamespaceDecl>(function->getDeclContext()->getEnclosingNamespaceContext());
    return scope && scope->getIdentifier() && scope->getName() == "impl" ? function->getName() : StringRef{};
}

class finder final : public RecursiveASTVisitor<finder> {
public:
    finder(Sema& sema, const lowered_unit& lowered)
        : sema_{sema}, context_{sema.Context}, sources_{context_.getSourceManager()},
          files_{sources_, lowered} {}

    [[nodiscard]] auto shouldVisitTemplateInstantiations() const -> bool { return true; }
    [[nodiscard]] auto shouldVisitImplicitCode() const -> bool { return true; }

    auto TraverseDecl(Decl* declaration) -> bool {
        if (declaration && !isa<TranslationUnitDecl>(declaration) && declaration->getLocation().isValid() &&
            !files_.contains(declaration->getLocation())) {
            return true;
        }
        return RecursiveASTVisitor::TraverseDecl(declaration);
    }

    // A base `B = v` names the type that it initializes.
    auto TraverseConstructorInitializer(CXXCtorInitializer* initializer) -> bool {
        if (initializer->isBaseInitializer()) bases_.insert(idioms::strip(initializer->getInit()));
        return RecursiveASTVisitor::TraverseConstructorInitializer(initializer);
    }

    // `T{v}`.
    auto VisitCXXConstructExpr(CXXConstructExpr* value) -> bool {
        if (value->isListInitialization() && !bases_.contains(value)) check(value, value->getParenOrBraceRange().getBegin());
        return true;
    }

    // `T{v}` of an aggregate, an enumeration or a fundamental type.
    auto VisitInitListExpr(InitListExpr* list) -> bool {
        const auto* written = list->isSemanticForm() && list->getSyntacticForm() ? list->getSyntacticForm() : list;
        const auto type = list->getType();
        if (written->getNumInits() != 1 || type->isDependentType() || bases_.contains(list) || !one_value(written->getInit(0))) return true;
        const auto* value = written->getInit(0);
        if (context_.hasSameUnqualifiedType(value->IgnoreImpCasts()->getType(), type)) return true;
        if (type->isRecordType() ? type->isAggregateType() : type->isEnumeralType() || converts_explicitly(value)) {
            report(type, value, written->getBeginLoc(), type->isRecordType());
        }
        return true;
    }

    // The runtime's helpers for one value `v`: `braced<T>(v)`, `x.construct(v)` of
    // a deferred local or an `out` parameter, and `assign_braced(m, v)`.
    auto VisitCallExpr(CallExpr* call) -> bool {
        const auto name = runtime_function(call);
        if (name == "braced") {
            if (const auto* made = idioms::braced_construction(call)) check(made, call->getBeginLoc(), call->getArg(0));
        }
        else if (name == "construct" && call->getNumArgs() == 1) {
            const auto* member = dyn_cast<CXXMemberCallExpr>(call);
            const auto* wrapper = member ? dyn_cast<ClassTemplateSpecializationDecl>(member->getRecordDecl()) : nullptr;
            if (wrapper) constructs(wrapper->getTemplateArgs()[0].getAsType(), call->getArg(0), call->getBeginLoc());
        }
        else if (name == "assign_braced" && call->getNumArgs() == 2 && !call->getArg(1)->isTypeDependent()) {
            constructs(call->getArg(0)->getType(), call->getArg(1), call->getBeginLoc());
        }
        return true;
    }

private:
    Sema& sema_;
    ASTContext& context_;
    const SourceManager& sources_;
    unit_sources files_;
    std::set<const Expr*> bases_;
    // Where the values reported are, each of which an instantiation of a
    // template and a runtime helper have again.
    std::set<SourceLocation> reported_;

    // Whether `declaration` is written in Cpp2, in a translated file but not
    // on a Cpp1 line, or is in the runtime's namespace `cpp2`.
    [[nodiscard]] auto cpp2(const Decl* declaration) -> bool {
        const DeclContext* outer = declaration->getDeclContext()->getEnclosingNamespaceContext();
        while (!outer->isTranslationUnit() && !outer->getParent()->isTranslationUnit()) outer = outer->getParent();
        if (const auto* space = dyn_cast<NamespaceDecl>(outer); space && space->getIdentifier() && space->getName() == "cpp2") return true;
        const auto* range = files_.range_at(declaration->getLocation());
        return range && range->role != piece_role::cpp1;
    }

    // Whether `value` calls an `explicit` conversion function.
    [[nodiscard]] static auto converts_explicitly(const Expr* value) -> bool {
        while (const auto* cast = dyn_cast<ImplicitCastExpr>(value)) {
            const auto* conversion = dyn_cast_or_null<CXXConversionDecl>(cast->getConversionFunction());
            if (conversion) return conversion->isExplicit();
            value = cast->getSubExpr();
        }
        return false;
    }

    // Whether `value` is all that is written in a braced initializer `{v}`: not
    // the one element of a list `{v,}`, `{vs...}` or `{vs..., v}`, nor a list
    // itself, `{{a, b}}`.
    [[nodiscard]] auto one_value(const Expr* value) const -> bool {
        const auto begin = sources_.getDecomposedExpansionLoc(value->getBeginLoc());
        const auto before = sources_.getBufferData(begin.first).substr(0, begin.second).rtrim();
        const auto end = sources_.getExpansionRange(value->getEndLoc()).getEnd();
        const auto next = Lexer::findNextToken(end, sources_, context_.getLangOpts());
        return before.ends_with("{") && sources_.getBufferData(begin.first)[begin.second] != '{' && next && next->is(tok::r_brace);
    }

    // The construction `made` of an object from the one value `argument`, or
    // else from its own braced argument.
    auto check(const CXXConstructExpr* made, SourceLocation at, const Expr* argument = nullptr) -> void {
        const auto* constructor = made->getConstructor();
        const auto written = std::ranges::count_if(made->arguments(), [](const Expr* each) { return !isa<CXXDefaultArgExpr>(each); });
        if (written != 1 || constructor->isCopyOrMoveConstructor()) return;
        const auto* given = idioms::strip(made->getArg(0));
        if (made->isStdInitListInitialization()) {
            const auto* list = dyn_cast<InitListExpr>(given);
            if (const auto* wrapped = dyn_cast<CXXStdInitializerListExpr>(given)) list = dyn_cast<InitListExpr>(idioms::strip(wrapped->getSubExpr()));
            if (!list || list->getNumInits() != 1 || (!argument && !one_value(list->getInit(0)))) return;
            report(made->getType(), argument ? argument : list->getInit(0), at, true);
        }
        else if (constructor->isExplicit()) {
            report(made->getType(), argument ? argument : given, at, false);
        }
    }

    // A `type` that `value` constructs as `T(value)`.
    auto constructs(QualType type, const Expr* value, SourceLocation at) -> void {
        type = type.getNonReferenceType().getUnqualifiedType();
        const auto from = value->getType().getNonReferenceType();
        if (type->isDependentType() || value->isTypeDependent() || !(type->isRecordType() || type->isEnumeralType()) ||
            context_.hasSameUnqualifiedType(type, from) || sema_.IsDerivedFrom(at, from, type)) {
            return;
        }
        const auto unevaluated = EnterExpressionEvaluationContext{sema_, Sema::ExpressionEvaluationContext::Unevaluated};
        const auto trap = Sema::SFINAETrap{sema_};
        const auto entity = InitializedEntity::InitializeTemporary(type);
        auto* argument = const_cast<Expr*>(value);
        const auto sequence = InitializationSequence{sema_, entity, InitializationKind::CreateCopy(at, at), argument};
        if (sequence.Failed()) report(type, value, at, type->isAggregateType() || takes_list_of(type, value));
    }

    // Whether `type` has an initializer_list constructor for elements of the type of `value`.
    [[nodiscard]] auto takes_list_of(QualType type, const Expr* value) -> bool {
        const auto from = value->getType().getNonReferenceType();
        return std::ranges::any_of(type->getAsCXXRecordDecl()->ctors(), [&](const CXXConstructorDecl* constructor) {
            auto element = QualType{};
            return constructor->getNumParams() > 0 &&
                sema_.isStdInitializerList(constructor->getParamDecl(0)->getType().getNonReferenceType(), &element) &&
                (context_.hasSameUnqualifiedType(element, from) || (element->isArithmeticType() && from->isArithmeticType()));
        });
    }

    auto report(QualType type, const Expr* value, SourceLocation at, bool element) -> void {
        // `T` as it is written, not the runtime's or `std::type_identity_t`'s name for it.
        while (const auto* alias = type->getAs<TemplateSpecializationType>()) {
            if (!alias->isTypeAlias()) break;
            type = alias->getAliasedType();
        }
        const auto* made = type->getAsTagDecl();
        const auto* range = files_.range_at(at);
        // A written `T{v}` names its type.
        if ((made && cpp2(made)) || !range || range->role == piece_role::cpp1 || range->role == piece_role::verbatim ||
            !reported_.insert(sources_.getExpansionLoc(value->getBeginLoc())).second) return;
        static constexpr char message[] =
            "cpp2:%0: '=' does not make a %1 from one %2, as in Cpp1 - write %select{'%4(v)' to call an explicit "
            "constructor or conversion|'(v,)' for a list of one element, or '%4(v)' to call a constructor}3";
        auto& diagnostics = context_.getDiagnostics();
        diagnostics.Report(at, diagnostics.getCustomDiagID(DiagnosticsEngine::Error, message))
            << "explicit-initializer" << type.getUnqualifiedType()
            << value->getType().getNonReferenceType().getUnqualifiedType() << element
            << type.getUnqualifiedType().getAsString(context_.getPrintingPolicy());
    }
};

}

auto report_one_value_initializers(Sema& sema, const lowered_unit& lowered) -> void {
    if (!sema.Diags.hasErrorOccurred()) finder{sema, lowered}.TraverseAST(sema.Context);
}

}
