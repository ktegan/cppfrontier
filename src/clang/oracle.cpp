#include "oracle.hpp"

#include "idioms.hpp"

#include <clang/AST/DeclCXX.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/StmtCXX.h>
#include <clang/Sema/Lookup.h>
#include <clang/Sema/Sema.h>

#include <algorithm>
#include <optional>

namespace cppfrontier {

using namespace clang;

namespace {

// The outermost namespace of `declaration` that is not inline: `std` for `std::__1::move`.
// The outermost namespace that `declaration` is in, such as `std` for `std::__1::move`.
auto outer_namespace(const Decl* declaration) -> llvm::StringRef {
    const NamespaceDecl* outermost = nullptr;
    for (const auto* scope = declaration->getDeclContext(); scope; scope = scope->getParent()) {
        if (const auto* space = dyn_cast<NamespaceDecl>(scope)) outermost = space;
    }
    return outermost && outermost->getIdentifier() ? outermost->getName() : llvm::StringRef{};
}

auto in_runtime(const FunctionDecl* function) -> bool {
    return llvm::StringRef{function->getQualifiedNameAsString()}.starts_with("cpp2::impl::");
}

template <typename F>
auto walk(const Stmt* value, F&& visit) -> void {
    if (!value || !visit(value)) return;
    for (const auto* child : value->children()) walk(child, visit);
}

auto fate(argument_binding binding, std::string reason, bool ill_formed = false) -> argument_fate {
    return {.ill_formed = ill_formed, .binding = binding, .reason = std::move(reason)};
}

// Whether `function`, the UFCS receiver's failure overload, asserts that the
// call works with its object as an lvalue (`cpp2:inout-last-use`): the
// `if constexpr` branch instantiated in its body.
auto asserts_inout_last_use(const FunctionDecl* function) -> bool {
    auto found = false;
    walk(function->getBody(), [&](const Stmt* value) {
        if (const auto* declared = dyn_cast<DeclStmt>(value)) {
            for (const auto* declaration : declared->decls()) {
                const auto* assertion = dyn_cast<StaticAssertDecl>(declaration);
                const auto* message = assertion ? dyn_cast_or_null<StringLiteral>(assertion->getMessage()) : nullptr;
                if (message && message->getString().starts_with("cpp2:inout-last-use")) found = true;
            }
        }
        return !found;
    });
    return found;
}

// Whether `function` is the receiver's overload for a call that no form takes.
auto is_ufcs_failure(const FunctionDecl* function) -> bool {
    const auto* record = function->getReturnType()->getAsCXXRecordDecl();
    return record && record->getIdentifier() && record->getName() == "ufcs_failure";
}

}

auto is_ufcs_member(const FunctionDecl* function, llvm::StringRef name) -> bool {
    const auto* method = dyn_cast_or_null<CXXMethodDecl>(function);
    if (!method) return false;
    const auto* record = method->getParent();
    return record->getIdentifier() && record->getName() == name && outer_namespace(record) == "cpp2";
}

auto is_move_helper(const FunctionDecl* function) -> bool {
    if (!function || !function->getIdentifier()) return false;
    const auto name = function->getName();
    if (name != "move" && name != "forward" && name != "poison_move" && !name.starts_with("last_use")) {
        return false;
    }
    const auto space = outer_namespace(function);
    return space == "std" || space == "cpp2";
}

call_oracle::call_oracle(ASTContext& context, Sema& sema, std::function<bool(const Expr*)> last_use)
    : context_{context}, sema_{sema}, last_use_{std::move(last_use)} {}

auto call_oracle::unmoved(const Expr* value) const -> Expr* {
    auto* result = const_cast<Expr*>(value);
    const auto* call = dyn_cast<CallExpr>(idioms::strip(value));
    if (call && call->getNumArgs() == 1 && is_move_helper(call->getDirectCallee()) && last_use_(call->getArg(0))) {
        return const_cast<Expr*>(call->getArg(0));
    }
    return result;
}

auto call_oracle::parameter(const FunctionDecl* function, unsigned index) -> argument_fate {
    const auto name = function->getQualifiedNameAsString();
    if (function->isDeleted()) return fate(argument_binding::unknown, "deleted " + name, true);
    if (function->isInvalidDecl()) return fate(argument_binding::unknown, "invalid " + name, true);
    if (index >= function->getNumParams()) return fate(argument_binding::unknown, "variadic " + name);
    const auto type = function->getParamDecl(index)->getType();
    const auto described = name + " [" + type.getAsString() + "]";
    // A runtime helper that forwards its parameter: what its body does with it.
    const auto through = [&]() -> std::optional<argument_fate> {
        if (!in_runtime(function)) return std::nullopt;
        const auto step = chain<std::pair<const FunctionDecl*, unsigned>>::step{seeing_, {function->getCanonicalDecl(), index}};
        if (!step.entered()) return std::nullopt;
        auto inner = see_through(function, index);
        if (inner.reason.empty()) return std::nullopt;
        inner.reason = name + " via " + inner.reason;
        return inner;
    };
    // A const one binds a moved argument too, but keeping it unmoved costs nothing, and
    // avoids a deleted rvalue overload, `std::cref(const T&&)`.
    if (!type->isLValueReferenceType()) {
        if (type->isRValueReferenceType()) {
            if (auto inner = through()) return *inner;
        }
        auto result = fate(argument_binding::other, described);
        result.takes_value = true;
        return result;
    }
    // A forwarding reference `T&&` of the function template's own `T`, deduced as `U&`.
    if (const auto* pattern = function->getTemplateInstantiationPattern();
        pattern && function->getPrimaryTemplate() && pattern->getNumParams() > 0) {
        const auto* described_template = pattern->getDescribedFunctionTemplate();
        const auto at = std::min<unsigned>(index, pattern->getNumParams() - 1);
        if (described_template && (index < pattern->getNumParams() || pattern->getParamDecl(at)->isParameterPack())) {
            auto written = pattern->getParamDecl(at)->getType();
            if (const auto* expansion = written->getAs<PackExpansionType>()) written = expansion->getPattern();
            if (const auto* rvalue = written->getAs<RValueReferenceType>()) {
                const auto pointee = rvalue->getPointeeTypeAsWritten();
                const auto* parameter = pointee->getAs<TemplateTypeParmType>();
                if (parameter && !pointee.hasQualifiers() &&
                    parameter->getDepth() == described_template->getTemplateParameters()->getDepth()) {
                    if (auto inner = through()) return *inner;
                    auto result = fate(argument_binding::other, "forwarding " + described);
                    result.takes_value = true;
                    return result;
                }
            }
        }
    }
    return fate(argument_binding::lvalue_reference, described);
}

auto call_oracle::see_through(const FunctionDecl* function, unsigned index) -> argument_fate {
    auto found = argument_fate{};
    const auto* forwarded = function->getParamDecl(index);
    const auto is_parameter = [&](const Expr* value) {
        value = idioms::strip(value);
        if (const auto* call = dyn_cast<CallExpr>(value);
            call && call->getNumArgs() == 1 && is_move_helper(call->getDirectCallee())) {
            value = idioms::strip(call->getArg(0));
        }
        const auto* reference = dyn_cast<DeclRefExpr>(value);
        return reference && reference->getDecl() == forwarded;
    };
    walk(function->getBody(), [&](const Stmt* value) {
        if (!found.reason.empty()) return false;
        if (const auto* call = dyn_cast<CallExpr>(value);
            call && call->getDirectCallee() && !is_move_helper(call->getDirectCallee())) {
            for (unsigned at = 0; at < call->getNumArgs(); ++at) {
                if (!is_parameter(call->getArg(at))) continue;
                auto position = at;
                if (isa<CXXOperatorCallExpr>(call) && isa<CXXMethodDecl>(call->getDirectCallee())) {
                    if (at == 0) {
                        found = fate(argument_binding::other, "object");
                        return false;
                    }
                    position = at - 1;
                }
                found = parameter(call->getDirectCallee(), position);
                return false;
            }
        }
        if (const auto* construct = dyn_cast<CXXConstructExpr>(value)) {
            for (unsigned at = 0; at < construct->getNumArgs(); ++at) {
                if (!is_parameter(construct->getArg(at))) continue;
                found = parameter(construct->getConstructor(), at);
                return false;
            }
        }
        if (const auto* recovery = dyn_cast<RecoveryExpr>(value)) {
            if (std::ranges::any_of(recovery->subExpressions(), is_parameter)) {
                found = fate(argument_binding::unknown, "a failed call", true);
                return false;
            }
        }
        return true;
    });
    return found;
}

auto call_oracle::ufcs_target(const CallExpr* outer, int index) -> argument_fate {
    const auto target = idioms::ufcs_decoder{context_}.decode(outer);
    if (!target.function) return fate(argument_binding::unknown, "UFCS call not decoded: " + target.failure);
    using form = idioms::ufcs_decoder::form;
    const auto method = isa<CXXMethodDecl>(target.function) && !cast<CXXMethodDecl>(target.function)->isStatic();
    const auto object = target.how == form::member || target.how == form::member_callable ||
        (target.how == form::operator_ && method);
    if (index < 0) {
        if (object) {
            auto result = fate(argument_binding::other, "object of " + target.function->getQualifiedNameAsString());
            const auto* member = dyn_cast<CXXMethodDecl>(target.function);
            result.takes_value = member && member->getRefQualifier() == RQ_RValue;
            return result;
        }
        return parameter(target.function, 0);
    }
    return parameter(target.function, static_cast<unsigned>(object ? index : index + 1));
}

auto call_oracle::ufcs(const CallExpr* outer, int index, const FunctionDecl* in) -> argument_fate {
    const auto* receiver = outer->getDirectCallee();
    if (!receiver || !is_ufcs_failure(receiver)) {
        auto result = ufcs_target(outer, index);
        result.ill_formed = false;
        return result;
    }
    // The implicit discard: the call works with its object as an lvalue.
    if (index < 0 && asserts_inout_last_use(receiver)) {
        return fate(argument_binding::lvalue_reference, "UFCS object taken only as an lvalue", true);
    }
    const auto* inner = dyn_cast_or_null<CallExpr>(idioms::strip(idioms::called(outer)));
    if (!inner || inner->getNumArgs() < 2) return fate(argument_binding::unknown, "UFCS call not read", true);
    auto arguments = std::vector<const Expr*>{};
    for (unsigned at = 1; at < outer->getNumArgs(); ++at) arguments.push_back(outer->getArg(at));
    return requery_ufcs(inner, arguments, index, in);
}

auto call_oracle::requery_ufcs(const CallExpr* inner, llvm::ArrayRef<const Expr*> arguments, int index,
                               const FunctionDecl* in) -> argument_fate {
    auto trap = Sema::TentativeAnalysisScope{sema_};
    auto scope = std::optional<Sema::ContextRAII>{};
    if (in) scope.emplace(sema_, const_cast<FunctionDecl*>(in));
    const auto location = inner->getBeginLoc();
    // CPP2_UFCS(f)(obj)(args...) again, with `obj` and the arguments as lvalues.
    Expr* object[] = {unmoved(inner->getArg(1))};
    const auto receiver = sema_.BuildCallExpr(nullptr, const_cast<Expr*>(inner->getArg(0)), location, object, location);
    if (receiver.isInvalid()) return fate(argument_binding::unknown, "UFCS query: no receiver", true);
    auto unmoved_arguments = llvm::SmallVector<Expr*>{};
    for (const auto* argument : arguments) unmoved_arguments.push_back(unmoved(argument));
    const auto call = sema_.BuildCallExpr(nullptr, receiver.get(), location, unmoved_arguments, location);
    if (call.isInvalid()) return fate(argument_binding::unknown, "UFCS query: invalid", true);
    const auto* outer = dyn_cast<CallExpr>(idioms::strip(call.get()));
    if (!outer || !outer->getDirectCallee()) return fate(argument_binding::unknown, "UFCS query: no call", true);
    // Not moving does not make it work either: the call is wrong as written.
    if (is_ufcs_failure(outer->getDirectCallee())) {
        auto result = fate(argument_binding::other, "UFCS query: fails unmoved too", true);
        result.fails_unmoved = true;
        return result;
    }
    auto result = ufcs_target(outer, index);
    result.ill_formed = true;
    result.reason = "UFCS query: " + result.reason;
    return result;
}

namespace {

// Keeps a query of a well-formed translation from reporting: the
// instantiations it makes at once, as of a constexpr function, are outside
// the trap of its tentative analysis, and so are those it queues, which
// would run after it; the UFCS failure overload's assertion is an error.
class quiet_query final {
public:
    explicit quiet_query(Sema& sema)
        : sema_{sema}, pending_{sema.PendingInstantiations.size()},
          local_{sema.PendingLocalImplicitInstantiations.size()},
          suppressed_{sema.getDiagnostics().getSuppressAllDiagnostics()} {
        sema.getDiagnostics().setSuppressAllDiagnostics(true);
    }
    quiet_query(const quiet_query&) = delete;
    auto operator=(const quiet_query&) -> quiet_query& = delete;
    ~quiet_query() {
        sema_.PendingInstantiations.resize(pending_);
        sema_.PendingLocalImplicitInstantiations.resize(local_);
        sema_.getDiagnostics().setSuppressAllDiagnostics(suppressed_);
    }

private:
    Sema& sema_;
    std::size_t pending_;
    std::size_t local_;
    bool suppressed_;
};

// `value` as the call wrote it: an argument without the construction of a
// by-value parameter from it and without implicit conversions.
auto as_written(const Expr* value) -> const Expr* {
    while (true) {
        value = value->IgnoreImplicit();
        const auto* construct = dyn_cast<CXXConstructExpr>(value);
        if (!construct || isa<CXXTemporaryObjectExpr>(construct) || construct->getNumArgs() != 1) break;
        value = construct->getArg(0);
    }
    return value;
}

}

auto call_oracle::construct_takes_unmoved(const CXXConstructExpr* construct, unsigned index, const FunctionDecl* in)
    -> std::optional<bool> {
    const auto quiet = quiet_query{sema_};
    auto arguments = llvm::SmallVector<const Expr*>{};
    for (const auto* value : construct->arguments()) arguments.push_back(as_written(value));
    const auto found = this->construct(construct->getType(), arguments, index, in);
    // A construction ill-formed with its last uses unmoved needs the move.
    if (!found) return true;
    if (found->binding == argument_binding::unknown) return std::nullopt;
    return found->takes_value;
}

auto call_oracle::takes_unmoved(const CallExpr* call, int index, const FunctionDecl* in) -> std::optional<bool> {
    const auto quiet = quiet_query{sema_};
    auto found = std::optional<argument_fate>{};
    if (is_ufcs_member(call->getDirectCallee(), "ufcs_receiver")) {
        const auto* inner = dyn_cast_or_null<CallExpr>(idioms::strip(idioms::called(call)));
        if (!inner || inner->getNumArgs() < 2) return std::nullopt;
        auto arguments = std::vector<const Expr*>{};
        for (unsigned at = 1; at < call->getNumArgs(); ++at) arguments.push_back(call->getArg(at));
        found = requery_ufcs(inner, arguments, index, in);
    }
    else if (const auto* operator_call = dyn_cast<CXXOperatorCallExpr>(call)) {
        if (operator_call->getOperator() != OO_Call || index < 0) return std::nullopt;
        auto parts = llvm::SmallVector<const Expr*>{};
        for (const auto* argument : call->arguments()) parts.push_back(as_written(argument));
        found = requery(parts, index, in);
    }
    else if (const auto* member_call = dyn_cast<CXXMemberCallExpr>(call)) {
        const auto* member = dyn_cast<MemberExpr>(member_call->getCallee()->IgnoreParens());
        if (!member || index < 0) return std::nullopt;
        auto trap = Sema::TentativeAnalysisScope{sema_};
        auto scope = std::optional<Sema::ContextRAII>{};
        if (in) scope.emplace(sema_, const_cast<FunctionDecl*>(in));
        // `x.f` again, whose overloads the rebuilt call resolves.
        auto qualifier = CXXScopeSpec{};
        qualifier.Adopt(member->getQualifierLoc());
        auto written = TemplateArgumentListInfo{};
        if (member->hasExplicitTemplateArgs()) member->copyTemplateArgumentsInto(written);
        auto* base = const_cast<Expr*>(member->getBase());
        const auto callee = sema_.BuildMemberReferenceExpr(
            base, base->getType(), member->getOperatorLoc(), member->isArrow(), qualifier, SourceLocation{},
            nullptr, member->getMemberNameInfo(), member->hasExplicitTemplateArgs() ? &written : nullptr, nullptr);
        if (callee.isInvalid()) return std::nullopt;
        auto parts = llvm::SmallVector<const Expr*>{callee.get()};
        for (const auto* argument : call->arguments()) parts.push_back(as_written(argument));
        found = requery(parts, index, in);
    }
    else if (index >= 0) {
        found = requery_call(call, static_cast<unsigned>(index), in, true);
    }
    if (!found || found->binding == argument_binding::unknown) return std::nullopt;
    return found->fails_unmoved || found->takes_value;
}

auto call_oracle::requery_call(const CallExpr* call, unsigned index, const FunctionDecl* in, bool adl)
    -> std::optional<argument_fate> {
    if (isa<CXXOperatorCallExpr>(call)) return std::nullopt;
    const auto* reference = dyn_cast<DeclRefExpr>(idioms::strip(call->getCallee()));
    const auto* function = reference ? dyn_cast<FunctionDecl>(reference->getDecl()) : nullptr;
    if (!function || isa<CXXMethodDecl>(function)) return std::nullopt;
    auto trap = Sema::TentativeAnalysisScope{sema_};
    auto scope = std::optional<Sema::ContextRAII>{};
    if (in) scope.emplace(sema_, const_cast<FunctionDecl*>(in));
    auto found = LookupResult{sema_, reference->getNameInfo(), Sema::LookupOrdinaryName};
    for (auto* overload : function->getDeclContext()->getRedeclContext()->lookup(function->getDeclName())) {
        if (isa<FunctionDecl, FunctionTemplateDecl>(overload)) found.addDecl(overload);
    }
    if (found.empty()) return std::nullopt;
    found.resolveKind();
    auto qualifier = CXXScopeSpec{};
    qualifier.Adopt(reference->getQualifierLoc());
    auto written = TemplateArgumentListInfo{};
    auto callee = ExprResult{};
    if (reference->hasExplicitTemplateArgs()) {
        reference->copyTemplateArgumentsInto(written);
        callee = sema_.BuildTemplateIdExpr(qualifier, SourceLocation{}, found, false, &written);
    } else {
        callee = sema_.BuildDeclarationNameExpr(qualifier, found, adl && !qualifier.isSet());
    }
    if (callee.isInvalid()) return std::nullopt;
    auto parts = llvm::SmallVector<const Expr*>{callee.get()};
    for (const auto* argument : call->arguments()) parts.push_back(adl ? as_written(argument) : argument);
    return requery(parts, static_cast<int>(index), in);
}

auto call_oracle::construct(QualType type, llvm::ArrayRef<const Expr*> arguments, unsigned index,
                            const FunctionDecl* in) -> std::optional<argument_fate> {
    if (type.isNull() || type->isDependentType() || !type->isRecordType() || index >= arguments.size()) {
        return std::nullopt;
    }
    auto trap = Sema::TentativeAnalysisScope{sema_};
    auto scope = std::optional<Sema::ContextRAII>{};
    if (in) scope.emplace(sema_, const_cast<FunctionDecl*>(in));
    const auto location = arguments[0]->getBeginLoc();
    auto unmoved_arguments = llvm::SmallVector<Expr*>{};
    for (const auto* argument : arguments) unmoved_arguments.push_back(unmoved(argument));
    auto* written = context_.getTrivialTypeSourceInfo(type, location);
    const auto built = sema_.BuildCXXTypeConstructExpr(written, location, unmoved_arguments, location, false);
    if (built.isInvalid()) return std::nullopt;
    const CXXConstructExpr* construction = nullptr;
    walk(built.get(), [&](const Stmt* value) {
        if (construction) return false;
        construction = dyn_cast<CXXConstructExpr>(value);
        return construction == nullptr;
    });
    if (!construction || construction->getNumArgs() != arguments.size()) return std::nullopt;
    auto result = parameter(construction->getConstructor(), index);
    result.ill_formed = true;
    result.reason = "query: " + result.reason;
    return result;
}

auto call_oracle::requery(llvm::ArrayRef<const Expr*> parts, int index, const FunctionDecl* in) -> argument_fate {
    if (parts.empty() || index + 1 >= static_cast<int>(parts.size())) {
        return fate(argument_binding::unknown, "not queried", true);
    }
    auto trap = Sema::TentativeAnalysisScope{sema_};
    auto scope = std::optional<Sema::ContextRAII>{};
    if (in) scope.emplace(sema_, const_cast<FunctionDecl*>(in));
    const auto location = parts[0]->getBeginLoc();
    // Every last use of the call unmoved together: `std::swap(x, y)` needs both as lvalues.
    auto arguments = llvm::SmallVector<Expr*>{};
    for (const auto* argument : parts.drop_front()) arguments.push_back(unmoved(argument));
    // A UFCS call that its CPP2_UFCS_NONLOCAL form, which has no failure overload, left unresolved.
    if (const auto* inner = dyn_cast<CallExpr>(idioms::strip(parts[0]));
        inner && inner->getNumArgs() == 2 && is_ufcs_member(inner->getDirectCallee(), "ufcs_function")) {
        return requery_ufcs(inner, parts.drop_front(), index, in);
    }
    const auto call = sema_.BuildCallExpr(nullptr, unmoved(parts[0]), location, arguments, location);
    // Ill-formed with its last uses unmoved too: the moves are not why.
    if (call.isInvalid()) {
        auto result = fate(argument_binding::other, "query: fails unmoved too", true);
        result.fails_unmoved = true;
        return result;
    }
    const auto* rebuilt = dyn_cast<CallExpr>(idioms::strip(call.get()));
    if (!rebuilt || !rebuilt->getDirectCallee()) return fate(argument_binding::unknown, "query: no callee", true);
    const auto* function = rebuilt->getDirectCallee();
    if (is_ufcs_member(function, "ufcs_receiver")) {
        auto result = ufcs_target(rebuilt, index);
        result.ill_formed = true;
        return result;
    }
    // The callee: an object whose `operator()` it calls binds as that operator's object.
    if (index < 0) {
        const auto* method = dyn_cast<CXXMethodDecl>(function);
        const auto lvalue = method && !method->isStatic() && method->getRefQualifier() == RQ_LValue &&
            !method->isConst();
        return fate(lvalue ? argument_binding::lvalue_reference : argument_binding::other,
                    "query: callee of " + function->getQualifiedNameAsString(), true);
    }
    const auto position = static_cast<unsigned>(index);
    auto result = parameter(function, position);
    result.ill_formed = true;
    result.reason = "query: " + result.reason;
    return result;
}

}
