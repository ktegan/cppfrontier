#include "argument_copies.hpp"

#include "idioms.hpp"

#include <clang/AST/DeclTemplate.h>
#include <clang/AST/ExprCXX.h>

#include <algorithm>

namespace cppfrontier {

using namespace clang;

namespace {

// Whether `constructor` takes an lvalue of its own class, as the
// `pair(pair<U1, U2>&)` that a copy of a `std::pair` calls does.
auto takes_own_class(const CXXConstructorDecl* constructor) -> bool {
    if (constructor->isCopyConstructor()) return true;
    if (constructor->getNumParams() == 0 || constructor->getMinRequiredArguments() > 1) return false;
    const auto type = constructor->getParamDecl(0)->getType();
    return type->isLValueReferenceType() && type->getPointeeType()->getAsCXXRecordDecl() == constructor->getParent();
}

// The class that `function`, a copy constructor or copy assignment, copies,
// or null for another function and a trivially copyable class.
auto copied_by(const FunctionDecl* function) -> const CXXRecordDecl* {
    const auto* method = dyn_cast<CXXMethodDecl>(function);
    if (!method || method->getParent()->isTriviallyCopyable()) return nullptr;
    const auto* constructor = dyn_cast<CXXConstructorDecl>(method);
    const auto copies = constructor ? takes_own_class(constructor) : method->isCopyAssignmentOperator();
    return copies ? method->getParent() : nullptr;
}

// Whether moving an object of `record` can differ from copying it.
auto has_move(const CXXRecordDecl* record) -> bool {
    return record->hasMoveConstructor() || record->hasMoveAssignment();
}

// `function` as its template declares it, whose parameters may name the template's.
auto declared(const FunctionDecl* function) -> const FunctionDecl* {
    const auto* primary = function->getPrimaryTemplate();
    return primary ? primary->getTemplatedDecl() : function;
}

// Whether `type` is a forwarding reference `T&&` to a parameter of `function`'s own template.
auto is_forwarding(const FunctionDecl* function, QualType type) -> bool {
    const auto* owner = function->getDescribedFunctionTemplate();
    if (const auto* expansion = type->getAs<PackExpansionType>()) type = expansion->getPattern();
    const auto* reference = type->getAs<RValueReferenceType>();
    if (!owner || !reference) return false;
    const auto pointee = reference->getPointeeTypeAsWritten();
    const auto* parameter = pointee->getAs<TemplateTypeParmType>();
    return parameter && !pointee.hasQualifiers() && parameter->getDepth() == owner->getTemplateParameters()->getDepth();
}

// Whether `function`, whose parameter `index` is a `const T&`, has an
// overload with a `T&&` there and the same other parameters.
auto has_moving_overload(const FunctionDecl* function, unsigned index) -> bool {
    const auto* own = declared(function);
    if (index >= own->getNumParams()) return false;
    const auto pointee = own->getParamDecl(index)->getType().getCanonicalType().getNonReferenceType().getUnqualifiedType();
    const auto moves = [&](const NamedDecl* named) {
        const auto* other = named->getAsFunction();
        if (!other || other->isDeleted() || other->getNumParams() != own->getNumParams() ||
            (other->getDescribedFunctionTemplate() == nullptr) != (own->getDescribedFunctionTemplate() == nullptr)) {
            return false;
        }
        for (unsigned at = 0; at < own->getNumParams(); ++at) {
            const auto type = other->getParamDecl(at)->getType().getCanonicalType();
            if (at != index ? type != own->getParamDecl(at)->getType().getCanonicalType()
                            : !type->isRValueReferenceType() || is_forwarding(other, type) ||
                                  type.getNonReferenceType() != pointee) {
                return false;
            }
        }
        return true;
    };
    return std::ranges::any_of(own->getDeclContext()->getRedeclContext()->lookup(own->getDeclName()), moves);
}

// Whether `value` is `std::forward<T>(name)`, `static_cast<T&&>(name)` or, for a reference's own name, that.
auto forwards(const Expr* value, const ParmVarDecl* name) -> bool {
    value = referred(value);
    if (const auto* operand = idioms::moved_operand(value)) value = operand;
    else if (const auto* cast = dyn_cast<CXXStaticCastExpr>(value); cast && cast->getTypeAsWritten()->isReferenceType()) {
        value = cast->getSubExpr();
    }
    else return false;
    const auto* reference = dyn_cast<DeclRefExpr>(referred(value));
    return reference && reference->getDecl() == name;
}

}

auto referred(const Expr* value) -> const Expr* {
    while (true) {
        value = value->IgnoreParens();
        const auto* cast = dyn_cast<ImplicitCastExpr>(value);
        if (!cast || (cast->getCastKind() != CK_NoOp && cast->getCastKind() != CK_DerivedToBase &&
                      cast->getCastKind() != CK_UncheckedDerivedToBase)) {
            return value;
        }
        value = cast->getSubExpr();
    }
}

// Whether `value` names a destructured element that refers to another object,
// as each of `(a, b) := std::tie(x, y)` does.
static auto names_another(const Expr* value) -> bool {
    const auto* reference = dyn_cast<DeclRefExpr>(value);
    const auto* element = reference ? dyn_cast<BindingDecl>(reference->getDecl()) : nullptr;
    const auto* holder = element ? element->getHoldingVar() : nullptr;
    return holder && holder->getType()->isLValueReferenceType();
}

auto argument_copies::unmoved(const Expr* argument, const argument_fate& value) -> unmoved_argument {
    const auto* record = argument->getType()->getAsCXXRecordDecl();
    if (!argument->isLValue() || argument->getType().isConstQualified() || !record || !record->hasDefinition() ||
        record->isTriviallyCopyable() || names_another(argument)) {
        return unmoved_argument::none;
    }
    if (value.overloaded) return unmoved_argument::overloaded;
    return value.copied && has_move(value.copied) ? unmoved_argument::copied : unmoved_argument::none;
}

auto argument_copies::fate(const FunctionDecl* function, unsigned index) -> argument_fate {
    if (!function || index >= function->getNumParams()) return {};
    if (index == 0) {
        if (const auto* copied = copied_by(function)) return {.copied = copied};
    }
    if (const auto* constructor = dyn_cast<CXXConstructorDecl>(function); constructor && constructor->isInheritingConstructor()) {
        return fate(constructor->getInheritedConstructor().getConstructor(), index);
    }
    const auto type = function->getParamDecl(index)->getType();
    const auto* own = declared(function);
    // A pack's arguments are one parameter of the template.
    const auto written = std::min(index, own->getNumParams() - 1);
    if (own != function && is_forwarding(own, own->getParamDecl(written)->getType())) {
        const auto key = parameter{function->getCanonicalDecl(), index};
        if (const auto found = known_.find(key); found != known_.end()) return found->second;
        const auto step = chain<parameter>::step{reading_, key};
        if (!step.entered()) return {};
        return known_[key] = forwarded(function, index);
    }
    if (type->isLValueReferenceType() && type->getPointeeType().isConstQualified()) {
        return {.overloaded = has_moving_overload(function, index)};
    }
    return {};
}

auto argument_copies::forwarded(const FunctionDecl* function, unsigned index) -> argument_fate {
    const auto* name = function->getParamDecl(index);
    const FunctionDecl* definition = nullptr;
    if (!function->hasBody(definition)) return {};
    name = definition->getParamDecl(index);
    auto result = argument_fate{};
    const auto walk = [&](const auto& self, const Stmt* value) -> bool {
        if (!value) return false;
        const auto passes = [&](const FunctionDecl* callee, const auto& arguments, unsigned object) {
            for (unsigned at = object; at < arguments.size(); ++at) {
                if (!forwards(arguments[at], name)) continue;
                result = fate(callee, at - object);
                if (result.copied || result.overloaded) return true;
            }
            return false;
        };
        if (const auto* call = dyn_cast<CallExpr>(value); call && !idioms::moved_operand(call)) {
            const auto* method = dyn_cast_or_null<CXXMethodDecl>(call->getDirectCallee());
            const auto object = isa<CXXOperatorCallExpr>(call) && method && !method->isStatic() ? 1U : 0U;
            if (passes(call->getDirectCallee(), llvm::ArrayRef{call->getArgs(), call->getNumArgs()}, object)) return true;
        }
        if (const auto* construct = dyn_cast<CXXConstructExpr>(value)) {
            const auto arguments = llvm::ArrayRef{construct->getArgs(), construct->getNumArgs()};
            if (passes(construct->getConstructor(), arguments, 0)) return true;
        }
        return std::ranges::any_of(value->children(), [&](const Stmt* child) { return self(self, child); });
    };
    if (const auto* constructor = dyn_cast<CXXConstructorDecl>(definition)) {
        for (const auto* initializer : constructor->inits()) {
            if (walk(walk, initializer->getInit())) return result;
        }
    }
    walk(walk, definition->getBody());
    return result;
}

}
