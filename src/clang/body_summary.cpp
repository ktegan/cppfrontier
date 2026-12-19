#include "body_summary.hpp"

#include <clang/AST/Attr.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/ExprCXX.h>
#include <clang/AST/RecursiveASTVisitor.h>

#include <algorithm>
#include <optional>

namespace cppfrontier {

using namespace clang;

namespace {

using place = body_effect::place;

constexpr auto object_operand = body_effect::object_operand;
// The deepest depth told apart, as invalidated-view's deepest owner level.
constexpr auto deepest = 3;

// An operand's object at a depth; below 0, a local that holds a pointer
// or reference to it, which is not the operand's.
struct reach final {
    std::int32_t operand = object_operand;
    int depth = 0;
};

auto place_of(reach value) -> place { return {value.operand, static_cast<std::uint8_t>(value.depth)}; }

// `by` pointers further; an operand's object ending stays a change to it, at 0.
auto deeper(std::optional<reach> value, int by) -> std::optional<reach> {
    if (value) value->depth = std::clamp(value->depth + by, std::min(value->depth, 0), deepest);
    return value;
}

auto lower(std::optional<std::uint8_t>& level, std::uint8_t found) -> void {
    if (!level || found < *level) level = found;
}

// Calls `visit` with each depth in `depths`, bit d for depth d.
template<class Visit>
auto each_depth(std::uint8_t depths, const Visit& visit) -> void {
    for (auto depth = 0; depth <= deepest; ++depth) {
        if ((depths >> depth) & 1u) visit(depth);
    }
}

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

// Whether a parameter of `type` lets its callee change what its argument is
// or points to.
auto writable(QualType type) -> bool {
    return (type->isReferenceType() || type->isPointerType()) && !type->getPointeeType().isConstQualified();
}

class body_reader final : public RecursiveASTVisitor<body_reader> {
public:
    body_reader(body_summaries& summaries, const FunctionDecl& function, body_effect& result)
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
        if (!node->isAssignmentOp()) return true;
        const auto target = operand_of(node->getLHS());
        change(target);
        if (node->getOpcode() == BO_Assign && node->getLHS()->getType()->isPointerType()) {
            store(target, pointee_operand(node->getRHS()));
        }
        return true;
    }

    auto VisitUnaryOperator(UnaryOperator* node) -> bool {
        if (node->isIncrementDecrementOp()) change(operand_of(node->getSubExpr()));
        return true;
    }

    auto VisitCXXDeleteExpr(CXXDeleteExpr* node) -> bool {
        end(pointee_operand(node->getArgument()));
        return true;
    }

    auto VisitCallExpr(CallExpr* call) -> bool {
        const auto* callee = call->getDirectCallee();
        const auto* method = dyn_cast_or_null<CXXMethodDecl>(callee);
        const auto operands = operands_of(*call);
        if (operands.object && isa_and_nonnull<CXXDestructorDecl>(method)) end(operands.object);
        else if (operands.object && method && method->isImplicitObjectMemberFunction() && !method->isConst()) {
            const auto dispatched = method->isVirtual() && !operands.qualified && !method->hasAttr<FinalAttr>() &&
                !method->getParent()->hasAttr<FinalAttr>();
            const auto& effect = summaries_.of(method);
            if (dispatched || !effect.known) change(operands.object);
            else each_depth(effect.object, [&](int depth) { change(deeper(operands.object, depth)); });
        }
        pass(callee, operands);
        return true;
    }

    auto VisitCXXConstructExpr(CXXConstructExpr* node) -> bool {
        pass(node->getConstructor(), {std::nullopt, {node->arg_begin(), node->arg_end()}, false});
        return true;
    }

    auto VisitReturnStmt(ReturnStmt* node) -> bool {
        if (lambdas_ > 0 || !node->getRetValue()) return true;
        const auto type = function_.getReturnType();
        const auto found = type->isReferenceType() ? operand_of(node->getRetValue())
            : type->isPointerType()                 ? pointee_operand(node->getRetValue())
                                                    : std::nullopt;
        if (!found || found->depth < 0) return true;
        lower(found->operand == object_operand ? result_.returns_object
                                               : result_.returns_parameters[static_cast<std::size_t>(found->operand)],
              static_cast<std::uint8_t>(found->depth));
        return true;
    }

private:
    // A call's object, its operand when it is one, and its arguments.
    struct call_operands final {
        std::optional<reach> object;
        std::vector<const Expr*> arguments;
        // A member call qualified with its class, which runs no override.
        bool qualified = false;
    };

    auto operands_of(const CallExpr& call) -> call_operands {
        auto result = call_operands{std::nullopt, {call.arg_begin(), call.arg_end()}, false};
        if (const auto* member = dyn_cast<CXXMemberCallExpr>(&call)) {
            result.object = object_of(*member);
            const auto* access = dyn_cast<MemberExpr>(member->getCallee()->IgnoreParens());
            result.qualified = access && access->hasQualifier();
        }
        else if (isa<CXXOperatorCallExpr>(call) && isa_and_nonnull<CXXMethodDecl>(call.getDirectCallee()) &&
                 !result.arguments.empty()) {
            result.object = operand_of(result.arguments.front());
            result.arguments.erase(result.arguments.begin());
        }
        return result;
    }

    // The place in this body of a callee's operand's object at a depth.
    auto mapped(place value, const FunctionDecl& callee, const call_operands& operands) -> std::optional<reach> {
        if (value.operand == object_operand) return deeper(operands.object, value.depth);
        const auto index = static_cast<std::size_t>(value.operand);
        if (index >= operands.arguments.size() || index >= callee.getNumParams()) return std::nullopt;
        const auto type = callee.getParamDecl(static_cast<unsigned>(index))->getType();
        if (type->isReferenceType()) return deeper(operand_of(operands.arguments[index]), value.depth);
        // A pointer parameter's object is at depth 1; at 0, only a change by
        // ending its object's lifetime is recorded.
        if (type->isPointerType()) return deeper(pointee_operand(operands.arguments[index]), value.depth - 1);
        return std::nullopt;
    }

    // The structure of the object at `found` may change.
    auto change(std::optional<reach> found) -> void {
        if (!found || found->depth < 0) return;
        const auto bit = static_cast<std::uint8_t>(1u << found->depth);
        if (found->operand == object_operand) result_.object |= bit;
        else result_.parameters[static_cast<std::size_t>(found->operand)] |= bit;
    }

    // The lifetime of the object at `found` ends, which changes what holds
    // it; an operand's own ending counts as a change to it.
    auto end(std::optional<reach> found) -> void { change(deeper(found, -1)); }

    auto store(std::optional<reach> into, std::optional<reach> from) -> void {
        if (!into || !from || into->depth < 0 || from->depth < 0 || into->operand == from->operand) return;
        const auto same = [&](const body_effect::store& value) {
            return value.into.operand == into->operand && value.into.depth == into->depth &&
                value.from.operand == from->operand && value.from.depth == from->depth;
        };
        if (std::ranges::none_of(result_.stores, same)) result_.stores.push_back({place_of(*into), place_of(*from)});
    }

    // Each argument passed to a parameter that may change it, and the borrows the callee stores.
    auto pass(const FunctionDecl* callee, const call_operands& operands) -> void {
        if (callee == nullptr) {
            for (const auto* argument : operands.arguments) change(operand_of(argument));
            return;
        }
        const auto& effect = summaries_.of(callee);
        for (std::size_t index = 0; index < operands.arguments.size() && index < callee->getNumParams(); ++index) {
            if (!writable(callee->getParamDecl(static_cast<unsigned>(index))->getType())) continue;
            // Unknown: what a reference binds changes, or what a pointer points to ends.
            const auto depths = effect.known ? effect.parameters[index] : std::uint8_t{1};
            each_depth(depths, [&](int depth) {
                change(mapped({static_cast<std::int32_t>(index), static_cast<std::uint8_t>(depth)}, *callee, operands));
            });
        }
        for (const auto& [into, from] : effect.stores) {
            store(mapped(into, *callee, operands), mapped(from, *callee, operands));
        }
    }

    // The place of the object whose member call `call` is.
    auto object_of(const CXXMemberCallExpr& call) -> std::optional<reach> {
        const auto* object = call.getImplicitObjectArgument();
        if (!object) return std::nullopt;
        const auto* access = dyn_cast<MemberExpr>(call.getCallee()->IgnoreParens());
        return access && access->isArrow() ? pointee_operand(object) : operand_of(object);
    }

    // The place of the object that the reference or pointer result of `call` refers to.
    auto returned(const CallExpr& call) -> std::optional<reach> {
        const auto* callee = call.getDirectCallee();
        if (!callee) return std::nullopt;
        const auto& summary = summaries_.of(callee);
        const auto operands = operands_of(call);
        if (summary.returns_object) {
            if (const auto found = deeper(operands.object, *summary.returns_object)) return found;
        }
        for (std::size_t index = 0; index < summary.returns_parameters.size(); ++index) {
            const auto depth = summary.returns_parameters[index];
            if (!depth) continue;
            if (const auto found = mapped({static_cast<std::int32_t>(index), *depth}, *callee, operands)) return found;
        }
        return std::nullopt;
    }

    // The place of the object that `node` designates.
    auto operand_of(const Expr* node, int steps = 0) -> std::optional<reach> {
        node = designated(node);
        if (steps > 8) return std::nullopt;
        if (const auto* member = dyn_cast<MemberExpr>(node)) {
            if (!isa<FieldDecl>(member->getMemberDecl())) return std::nullopt;
            const auto object = member->isArrow() ? pointee_operand(member->getBase(), steps + 1)
                                                  : operand_of(member->getBase(), steps + 1);
            // A reference member is a pointer that is never null.
            return member->getMemberDecl()->getType()->isReferenceType() ? deeper(object, 1) : object;
        }
        if (const auto* unary = dyn_cast<UnaryOperator>(node)) {
            return unary->getOpcode() == UO_Deref ? pointee_operand(unary->getSubExpr(), steps + 1) : std::nullopt;
        }
        if (const auto* subscript = dyn_cast<ArraySubscriptExpr>(node)) {
            return pointee_operand(subscript->getBase(), steps + 1);
        }
        if (const auto* name = dyn_cast<DeclRefExpr>(node)) {
            if (const auto* parameter = dyn_cast<ParmVarDecl>(name->getDecl())) {
                if (parameter->getDeclContext() != &function_ || !parameter->getType()->isReferenceType()) {
                    return std::nullopt;
                }
                return reach{static_cast<std::int32_t>(parameter->getFunctionScopeIndex()), 0};
            }
            const auto* init = alias_of(node);
            if (!init) return std::nullopt;
            if (name->getDecl()->getType()->isReferenceType()) return operand_of(init, steps + 1);
            // A local constructed with an operand by non-const reference or
            // pointer may keep it, so it holds the operand's object, one shallower.
            const auto* construct = dyn_cast<CXXConstructExpr>(init->IgnoreImplicit());
            if (!construct) return std::nullopt;
            const auto* constructor = construct->getConstructor();
            for (auto index = 0u; index < construct->getNumArgs() && index < constructor->getNumParams(); ++index) {
                const auto type = constructor->getParamDecl(index)->getType();
                if (!writable(type)) continue;
                auto found = type->isReferenceType() ? operand_of(construct->getArg(index), steps + 1)
                                                     : pointee_operand(construct->getArg(index), steps + 1);
                if (!found) continue;
                --found->depth;
                return found;
            }
            return std::nullopt;
        }
        const auto* call = dyn_cast<CallExpr>(node);
        const auto* callee = call ? call->getDirectCallee() : nullptr;
        return callee && callee->getReturnType()->isReferenceType() ? returned(*call) : std::nullopt;
    }

    // The place of the object that the pointer `node` points to: `this`,
    // `&x`, a pointer parameter's object, a local pointer, or one deeper, a
    // pointer one reaches or an element of an array one reaches.
    auto pointee_operand(const Expr* node, int steps = 0) -> std::optional<reach> {
        node = designated(node);
        if (steps > 8) return std::nullopt;
        if (const auto* cast = dyn_cast<ImplicitCastExpr>(node)) {
            if (cast->getCastKind() == CK_ArrayToPointerDecay) return deeper(operand_of(cast->getSubExpr(), steps + 1), 1);
            if (cast->getCastKind() == CK_LValueToRValue) node = designated(cast->getSubExpr());
        }
        if (isa<CXXThisExpr>(node)) return reach{object_operand, 0};
        if (const auto* unary = dyn_cast<UnaryOperator>(node); unary && unary->getOpcode() == UO_AddrOf) {
            return operand_of(unary->getSubExpr(), steps + 1);
        }
        if (const auto* binary = dyn_cast<BinaryOperator>(node); binary && binary->isAdditiveOp()) {
            const auto* pointer = binary->getLHS()->getType()->isPointerType() ? binary->getLHS() : binary->getRHS();
            return pointer->getType()->isPointerType() ? pointee_operand(pointer, steps + 1) : std::nullopt;
        }
        if (const auto* call = dyn_cast<CallExpr>(node);
            call && call->getDirectCallee() && call->getDirectCallee()->getReturnType()->isPointerType()) {
            return returned(*call);
        }
        if (const auto* name = dyn_cast<DeclRefExpr>(node)) {
            if (const auto* parameter = dyn_cast<ParmVarDecl>(name->getDecl());
                parameter && parameter->getDeclContext() == &function_ && parameter->getType()->isPointerType()) {
                return reach{static_cast<std::int32_t>(parameter->getFunctionScopeIndex()), 1};
            }
            if (const auto* init = alias_of(node); init && node->getType()->isPointerType()) {
                return pointee_operand(init, steps + 1);
            }
        }
        return node->isGLValue() && node->getType()->isPointerType() ? deeper(operand_of(node, steps + 1), 1)
                                                                     : std::nullopt;
    }

    body_summaries& summaries_;
    const FunctionDecl& function_;
    body_effect& result_;
    int lambdas_ = 0;
};

}

auto body_summaries::of(const FunctionDecl* function) -> const body_effect& {
    if (function != nullptr && function->getBuiltinID() != 0) {
        auto& result = made_[function];
        result.known = true;
        result.parameters.resize(function->getNumParams());
        result.returns_parameters.resize(function->getNumParams());
        const auto returns = function->getReturnType();
        if (function->getNumParams() > 0 && (returns->isReferenceType() || returns->isPointerType())) {
            const auto first = function->getParamDecl(0)->getType();
            if (first->isReferenceType()) result.returns_parameters.front() = 0;
            else if (first->isPointerType() && returns->isPointerType()) result.returns_parameters.front() = 1;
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
    auto result = body_effect{};
    result.known = true;
    result.parameters.resize(definition->getNumParams());
    result.returns_parameters.resize(definition->getNumParams());
    body_reader{*this, *definition, result}.TraverseDecl(const_cast<FunctionDecl*>(definition));
    active_.erase(definition);
    return made_[definition] = std::move(result);
}

}
