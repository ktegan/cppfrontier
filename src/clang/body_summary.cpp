#include "body_summary.hpp"

#include <clang/AST/Attr.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/ExprCXX.h>
#include <clang/AST/RecursiveASTVisitor.h>

#include <optional>

namespace cppfrontier {

using namespace clang;

namespace {

// An operand of the function read: its object, or a parameter's index.
constexpr int object_operand = -1;

// `node` below parentheses and the casts that keep the object it designates.
auto designated(const Expr* node) -> const Expr* {
    while (true) {
        node = node->IgnoreParens();
        if (const auto* cleanups = dyn_cast<ExprWithCleanups>(node)) {
            node = cleanups->getSubExpr();
            continue;
        }
        const auto* cast = dyn_cast<CastExpr>(node);
        if (!cast) return node;
        switch (cast->getCastKind()) {
        case CK_NoOp:
        case CK_DerivedToBase:
        case CK_UncheckedDerivedToBase:
        case CK_BaseToDerived: node = cast->getSubExpr(); break;
        default: return node;
        }
    }
}

// A local variable's initializer, for one that names what it is initialized with.
auto alias_of(const Expr* node) -> const Expr* {
    const auto* name = dyn_cast<DeclRefExpr>(node);
    const auto* local = name ? dyn_cast<VarDecl>(name->getDecl()) : nullptr;
    return local && local->hasLocalStorage() && !isa<ParmVarDecl>(local) ? local->getInit() : nullptr;
}

class body_reader final : public RecursiveASTVisitor<body_reader> {
public:
    body_reader(body_summaries& summaries, const FunctionDecl& function, body_summaries::summary& result)
        : summaries_{summaries}, function_{function}, result_{result} {}

    // The bodies of defaulted functions, as a defaulted `operator=`.
    [[nodiscard]] auto shouldVisitImplicitCode() const -> bool { return true; }

    auto TraverseLambdaExpr(LambdaExpr* lambda) -> bool {
        ++lambdas_;
        const auto result = RecursiveASTVisitor::TraverseLambdaExpr(lambda);
        --lambdas_;
        return result;
    }

    auto VisitBinaryOperator(BinaryOperator* node) -> bool {
        if (node->isAssignmentOp()) change(operand_of(node->getLHS()));
        return true;
    }

    auto VisitUnaryOperator(UnaryOperator* node) -> bool {
        if (node->isIncrementDecrementOp()) change(operand_of(node->getSubExpr()));
        return true;
    }

    auto VisitCallExpr(CallExpr* call) -> bool {
        const auto* callee = call->getDirectCallee();
        const auto* method = dyn_cast_or_null<CXXMethodDecl>(callee);
        auto arguments = std::vector<const Expr*>(call->arg_begin(), call->arg_end());
        auto object = std::optional<int>{};
        auto qualified = false;
        if (const auto* member = dyn_cast<CXXMemberCallExpr>(call)) {
            object = object_of(*member);
            const auto* access = dyn_cast<MemberExpr>(member->getCallee()->IgnoreParens());
            qualified = access && access->hasQualifier();
        }
        else if (isa<CXXOperatorCallExpr>(call) && method && !arguments.empty()) {
            object = operand_of(arguments.front());
            arguments.erase(arguments.begin());
        }
        if (object && method && method->isImplicitObjectMemberFunction() && !method->isConst()) {
            const auto dispatched = method->isVirtual() && !qualified && !method->hasAttr<FinalAttr>() &&
                !method->getParent()->hasAttr<FinalAttr>();
            const auto& summary = summaries_.of(method);
            if (dispatched || !summary.effect.known || summary.effect.object) change(object);
        }
        pass(callee, arguments);
        return true;
    }

    auto VisitCXXConstructExpr(CXXConstructExpr* node) -> bool {
        pass(node->getConstructor(), {node->arg_begin(), node->arg_end()});
        return true;
    }

    auto VisitReturnStmt(ReturnStmt* node) -> bool {
        if (lambdas_ > 0 || !node->getRetValue() || !function_.getReturnType()->isReferenceType()) return true;
        const auto operand = operand_of(node->getRetValue());
        if (!operand) return true;
        if (*operand == object_operand) result_.returns_object = true;
        else result_.returns_parameters[static_cast<std::size_t>(*operand)] = true;
        return true;
    }

private:
    auto change(std::optional<int> operand) -> void {
        if (!operand) return;
        if (*operand == object_operand) result_.effect.object = true;
        else result_.effect.parameters[static_cast<std::size_t>(*operand)] = true;
    }

    // Each argument that is an operand, passed to a parameter that may change it.
    auto pass(const FunctionDecl* callee, const std::vector<const Expr*>& arguments) -> void {
        for (std::size_t index = 0; index < arguments.size(); ++index) {
            if (callee == nullptr) {
                change(operand_of(arguments[index]));
                continue;
            }
            if (index >= callee->getNumParams()) break;
            const auto type = callee->getParamDecl(static_cast<unsigned>(index))->getType();
            if (type->isPointerType() && !type->getPointeeType().isConstQualified()) {
                change(pointee_operand(arguments[index]));
            }
            if (!type->isReferenceType() || type->getPointeeType().isConstQualified()) continue;
            const auto operand = operand_of(arguments[index]);
            const auto& summary = summaries_.of(callee);
            if (operand && (!summary.effect.known || summary.effect.parameters[index])) change(operand);
        }
    }

    // The operand whose member call `call` is.
    auto object_of(const CXXMemberCallExpr& call) -> std::optional<int> {
        const auto* object = call.getImplicitObjectArgument();
        if (!object) return std::nullopt;
        const auto* access = dyn_cast<MemberExpr>(call.getCallee()->IgnoreParens());
        return access && access->isArrow() ? pointee_operand(object) : operand_of(object);
    }

    // The operand that `node` is, or is a member of through `.`.
    auto operand_of(const Expr* node, int depth = 0) -> std::optional<int> {
        node = designated(node);
        if (depth > 8) return std::nullopt;
        if (const auto* member = dyn_cast<MemberExpr>(node)) {
            if (!isa<FieldDecl>(member->getMemberDecl())) return std::nullopt;
            return member->isArrow() ? pointee_operand(member->getBase(), depth + 1)
                                     : operand_of(member->getBase(), depth + 1);
        }
        if (const auto* unary = dyn_cast<UnaryOperator>(node)) {
            return unary->getOpcode() == UO_Deref ? pointee_operand(unary->getSubExpr(), depth + 1) : std::nullopt;
        }
        if (const auto* name = dyn_cast<DeclRefExpr>(node)) {
            if (const auto* parameter = dyn_cast<ParmVarDecl>(name->getDecl())) {
                if (parameter->getDeclContext() != &function_ || !parameter->getType()->isReferenceType()) {
                    return std::nullopt;
                }
                return static_cast<int>(parameter->getFunctionScopeIndex());
            }
            const auto* init = alias_of(node);
            if (!init) return std::nullopt;
            if (name->getDecl()->getType()->isReferenceType()) return operand_of(init, depth + 1);
            // A local constructed with an operand by non-const reference may keep it.
            const auto* construct = dyn_cast<CXXConstructExpr>(init->IgnoreImplicit());
            if (!construct) return std::nullopt;
            const auto* constructor = construct->getConstructor();
            for (auto index = 0u; index < construct->getNumArgs() && index < constructor->getNumParams(); ++index) {
                const auto type = constructor->getParamDecl(index)->getType();
                if (!type->isReferenceType() || type->getPointeeType().isConstQualified()) continue;
                if (const auto found = operand_of(construct->getArg(index), depth + 1)) return found;
            }
            return std::nullopt;
        }
        const auto* call = dyn_cast<CallExpr>(node);
        const auto* callee = call ? call->getDirectCallee() : nullptr;
        if (!callee || !callee->getReturnType()->isReferenceType()) return std::nullopt;
        const auto& summary = summaries_.of(callee);
        auto first = 0u;
        if (const auto* member = dyn_cast<CXXMemberCallExpr>(call)) {
            if (summary.returns_object) return object_of(*member);
        }
        else if (isa<CXXOperatorCallExpr>(call) && isa<CXXMethodDecl>(callee) && call->getNumArgs() > 0) {
            if (summary.returns_object) return operand_of(call->getArg(0), depth + 1);
            first = 1;
        }
        for (auto index = 0u; index < summary.returns_parameters.size() && first + index < call->getNumArgs(); ++index) {
            if (!summary.returns_parameters[index]) continue;
            if (const auto found = operand_of(call->getArg(first + index), depth + 1)) return found;
        }
        return std::nullopt;
    }

    // The operand that the pointer `node` points to: `this`, `&x` of an
    // operand, or a local pointer to one.
    auto pointee_operand(const Expr* node, int depth = 0) -> std::optional<int> {
        node = designated(node);
        if (const auto* cast = dyn_cast<ImplicitCastExpr>(node); cast && cast->getCastKind() == CK_LValueToRValue) {
            node = cast->getSubExpr();
        }
        if (isa<CXXThisExpr>(node)) return object_operand;
        if (const auto* unary = dyn_cast<UnaryOperator>(node); unary && unary->getOpcode() == UO_AddrOf) {
            return operand_of(unary->getSubExpr(), depth + 1);
        }
        if (const auto* call = dyn_cast<CallExpr>(node); call && call->getNumArgs() > 0 && call->getDirectCallee() &&
            call->getDirectCallee()->getBuiltinID() != 0 && call->getArg(0)->isGLValue()) {
            return operand_of(call->getArg(0), depth + 1);
        }
        const auto* init = alias_of(node);
        return init && depth < 8 && node->getType()->isPointerType() ? pointee_operand(init, depth + 1) : std::nullopt;
    }

    body_summaries& summaries_;
    const FunctionDecl& function_;
    body_summaries::summary& result_;
    int lambdas_ = 0;
};

}

auto body_summaries::of(const FunctionDecl* function) -> const summary& {
    if (function != nullptr && function->getBuiltinID() != 0) {
        auto& result = made_[function];
        result.effect.known = true;
        result.effect.parameters.resize(function->getNumParams());
        result.returns_parameters.resize(function->getNumParams());
        if (function->getNumParams() > 0 && function->getReturnType()->isReferenceType()) {
            result.returns_parameters.front() = true;
        }
        return result;
    }
    const FunctionDecl* definition = nullptr;
    if (function == nullptr || !function->hasBody(definition) || definition == nullptr ||
        definition->isDependentContext()) {
        return unknown_;
    }
    if (const auto found = made_.find(definition); found != made_.end()) return found->second;
    if (active_.contains(definition) || active_.size() >= depth_limit) return unknown_;
    active_.insert(definition);
    auto result = summary{};
    result.effect.known = true;
    result.effect.parameters.resize(definition->getNumParams());
    result.returns_parameters.resize(definition->getNumParams());
    body_reader{*this, *definition, result}.TraverseDecl(const_cast<FunctionDecl*>(definition));
    active_.erase(definition);
    return made_[definition] = std::move(result);
}

}
