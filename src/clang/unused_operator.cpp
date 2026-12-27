#include "unused_operator.hpp"

#include "../trait_names.hpp"
#include "unit_sources.hpp"

#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/ExprCXX.h>
#include <clang/Sema/EnterExpressionEvaluationContext.h>
#include <clang/Sema/Sema.h>

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cppfrontier {

using namespace clang;

namespace {

struct implementation_operator final {
    const CXXMethodDecl* method = nullptr;
    std::string name;
};

// Whether `parameter` is the object of a function that `@trait` generated.
auto is_object(const ParmVarDecl* parameter) -> bool {
    return parameter->getIdentifier() && std::string_view{parameter->getName()} == trait_names::object;
}

class unused_operators final {
public:
    unused_operators(Sema& sema, const lowered_unit& lowered)
        : sema_{sema}, context_{sema.Context}, files_{context_.getSourceManager(), lowered} {}

    auto report() -> void {
        find(*context_.getTranslationUnitDecl());
        for (const auto& value : implemented_) {
            const auto* called = callee(value);
            if (called == nullptr || is_of_trait(called)) continue;
            static constexpr char message[] =
                "cpp2:%0: expressions call the '%1' that %2 has, not this one - leave this one "
                "out to implement the trait with it";
            auto& diagnostics = context_.getDiagnostics();
            diagnostics.Report(value.method->getLocation(), diagnostics.getCustomDiagID(DiagnosticsEngine::Warning, message))
                << "impl-operator-unused" << value.name << value.method->getParamDecl(0)->getType().getNonReferenceType().getUnqualifiedType();
        }
    }

private:
    Sema& sema_;
    ASTContext& context_;
    unit_sources files_;
    std::vector<implementation_operator> implemented_;
    // The operators that traits declare for their implementations.
    std::vector<FunctionTemplateDecl*> of_traits_;

    auto find(const DeclContext& scope) -> void {
        for (auto* declaration : scope.noload_decls()) {
            if (const auto* space = dyn_cast<NamespaceDecl>(declaration)) find(*space);
            else if (!files_.contains(declaration->getLocation())) continue;
            else if (auto* function = dyn_cast<FunctionTemplateDecl>(declaration)) {
                const auto parameters = function->getTemplatedDecl()->parameters();
                if (function->getTemplatedDecl()->isOverloadedOperator() && !parameters.empty() &&
                    is_object(parameters[0])) {
                    of_traits_.push_back(function->getCanonicalDecl());
                }
            } else if (const auto* type = dyn_cast<CXXRecordDecl>(declaration); type && type->isThisDeclarationADefinition()) {
                for (const auto* method : type->methods()) {
                    if (!method->getIdentifier() || method->param_empty() || method->isInvalidDecl()) continue;
                    // One that the trait provides is not written here.
                    if (is_object(method->getParamDecl(0))) continue;
                    if (auto name = trait_names::operator_of(method->getName())) implemented_.push_back({method, *std::move(name)});
                }
            }
        }
    }

    [[nodiscard]] auto is_of_trait(const FunctionDecl* function) const -> bool {
        const auto* primary = function->getPrimaryTemplate();
        return primary && std::ranges::find(of_traits_, primary->getCanonicalDecl()) != of_traits_.end();
    }

    // An operand as a trait's operator takes it for `parameter`.
    [[nodiscard]] auto operand(const ParmVarDecl* parameter) const -> Expr* {
        const auto type = parameter->getType();
        const auto is_lvalue = !type->isRValueReferenceType();
        return new (context_) OpaqueValueExpr{parameter->getLocation(),
            type->isReferenceType() ? type.getNonReferenceType() : type.withConst(), is_lvalue ? VK_LValue : VK_XValue};
    }

    // The function that the operator of `value` calls on operands of its
    // types, or null when the language has it, or the call is ambiguous.
    [[nodiscard]] auto callee(const implementation_operator& value) -> const FunctionDecl* {
        const auto* method = value.method;
        const auto kind = [&] {
            for (auto index = 1; index < NUM_OVERLOADED_OPERATORS; ++index) {
                const auto found = static_cast<OverloadedOperatorKind>(index);
                if (value.name == std::string{"operator"} + getOperatorSpelling(found)) return found;
            }
            return OO_None;
        }();
        auto functions = UnresolvedSet<4>{};
        for (auto* function : of_traits_) {
            if (function->getTemplatedDecl()->getOverloadedOperator() == kind) functions.addDecl(function);
        }
        if (functions.empty()) return nullptr;
        const auto unevaluated = EnterExpressionEvaluationContext{sema_, Sema::ExpressionEvaluationContext::Unevaluated};
        const auto trap = Sema::SFINAETrap{sema_};
        const auto location = method->getLocation();
        const auto result = method->getNumParams() == 1
            ? sema_.CreateOverloadedUnaryOp(location, UnaryOperator::getOverloadedOpcode(kind, false), functions,
                                            operand(method->getParamDecl(0)))
            : sema_.CreateOverloadedBinOp(location, BinaryOperator::getOverloadedOpcode(kind), functions,
                                          operand(method->getParamDecl(0)), operand(method->getParamDecl(1)));
        if (result.isInvalid() || trap.hasErrorOccurred()) return nullptr;
        const auto* call = result.get()->IgnoreImplicit();
        if (const auto* rewritten = dyn_cast<CXXRewrittenBinaryOperator>(call)) {
            call = rewritten->getDecomposedForm().InnerBinOp->IgnoreImplicit();
        }
        const auto* called = dyn_cast<CallExpr>(call);
        return called ? called->getDirectCallee() : nullptr;
    }
};

}

auto report_unused_operators(Sema& sema, const lowered_unit& lowered) -> void {
    if (!sema.Diags.hasErrorOccurred()) unused_operators{sema, lowered}.report();
}

}
