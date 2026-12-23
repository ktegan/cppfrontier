#include "declared_noexcept.hpp"

#include "idioms.hpp"
#include "type_printer.hpp"

#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Basic/SourceManager.h>

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace cppfrontier {

using namespace clang;

namespace {

// What may throw.
struct cause final {
    enum class kind : std::uint8_t { call, destruction, throw_, cast };
    kind how = kind::call;
    // The function called; null for a call of a pointer, a `throw` and a cast.
    const FunctionDecl* function = nullptr;
};

auto in_runtime(const Decl* declaration) -> bool {
    const auto* scope = dyn_cast<NamespaceDecl>(declaration->getDeclContext()->getEnclosingNamespaceContext());
    while (scope && !scope->getParent()->getRedeclContext()->isTranslationUnit()) {
        scope = dyn_cast<NamespaceDecl>(scope->getParent());
    }
    return scope && scope->getIdentifier() && scope->getName() == "cpp2";
}

auto is_named(const FunctionDecl* function, StringRef name) -> bool {
    return function && function->getIdentifier() && function->getName() == name;
}

// Whether `function` is what an interpolated string literal calls.
auto makes_text(const FunctionDecl* function) -> bool {
    return function && in_runtime(function) && (is_named(function, "to_string") || is_named(function, "concat"));
}

// The name of the function or member that `call` calls, also in a template.
auto called_name(const CallExpr* call) -> StringRef {
    const auto* callee = call->getCallee()->IgnoreParenImpCasts();
    auto name = DeclarationName{};
    if (const auto* d = dyn_cast<DeclRefExpr>(callee)) name = d->getDecl()->getDeclName();
    else if (const auto* m = dyn_cast<MemberExpr>(callee)) name = m->getMemberDecl()->getDeclName();
    else if (const auto* o = dyn_cast<OverloadExpr>(callee)) name = o->getName();
    else if (const auto* s = dyn_cast<CXXDependentScopeMemberExpr>(callee)) name = s->getMember();
    return name.isIdentifier() && name.getAsIdentifierInfo() ? name.getAsIdentifierInfo()->getName() : StringRef{};
}

// Whether `value` holds, not in a nested lambda, a call that reports a contract violation.
auto reports_violation(const Stmt* value) -> bool {
    if (value == nullptr || isa<LambdaExpr>(value)) return false;
    if (const auto* call = dyn_cast<CallExpr>(value)) {
        const auto name = called_name(call);
        if (name == "report_violation" || name == "report_violation_at" ||
            name == "contract_violation_in_constant_evaluation") {
            return true;
        }
    }
    return std::ranges::any_of(value->children(), [](const Stmt* child) { return reports_violation(child); });
}

class checker final {
public:
    checker(Sema& sema, const lowered_unit& lowered)
        : sema_{sema}, context_{sema.Context}, sources_{context_.getSourceManager()}, lowered_{lowered},
          translated_{sources_, lowered} {}

    auto check(const FunctionDecl* function) -> void {
        if (function == nullptr || !function->doesThisDeclarationHaveABody() || function->isInvalidDecl() ||
            !function->getType()->castAs<FunctionProtoType>()->hasNoexceptExceptionSpec() ||
            !checked_.insert(function).second || !declared(function->getLocation())) {
            return;
        }
        for (const auto& [at, value] : read_body(function, false)) report(at, value);
    }

    [[nodiscard]] auto translated(SourceLocation location) -> bool { return translated_.contains(location); }

private:
    using finding = std::pair<SourceLocation, cause>;

    Sema& sema_;
    ASTContext& context_;
    const SourceManager& sources_;
    const lowered_unit& lowered_;
    idioms::translated_files translated_;
    std::set<const FunctionDecl*> checked_;
    std::set<std::pair<SourceLocation, std::string>> reported_;
    // The runtime's functions read, each with the first thing in it that may
    // throw; none while it is being read.
    std::map<const FunctionDecl*, std::optional<cause>> read_;

    // Reads what evaluating one function's body, or another expression in a
    // function, may throw. A lambda that lowering writes for a statement or
    // an expression is read where it is written, as part of the function.
    class reader final : public RecursiveASTVisitor<reader> {
    public:
        reader(checker& owner, bool runtime) : owner_{owner}, runtime_{runtime} {}

        [[nodiscard]] auto shouldVisitImplicitCode() const -> bool { return true; }

        std::vector<finding> found;

        auto read(const FunctionDecl* function) -> void {
            if (const auto* constructor = dyn_cast<CXXConstructorDecl>(function)) {
                for (const auto* initializer : constructor->inits()) {
                    const auto outer = std::exchange(at_, initializer->isWritten() ? at_ : function->getLocation());
                    TraverseStmt(initializer->getInit());
                    at_ = outer;
                }
            }
            TraverseStmt(function->getBody());
            if (const auto* destructor = dyn_cast<CXXDestructorDecl>(function)) {
                const auto* type = destructor->getParent();
                for (const auto* field : type->fields()) destroy(field->getType(), function->getLocation());
                for (const auto& base : type->bases()) destroy(base.getType(), function->getLocation());
            }
        }

        // Not evaluated, or evaluated by the compiler.
        auto TraverseTypeLoc(TypeLoc) -> bool { return true; }
        auto TraverseNestedNameSpecifierLoc(NestedNameSpecifierLoc) -> bool { return true; }
        auto TraverseTemplateArgumentLoc(const TemplateArgumentLoc&) -> bool { return true; }
        auto TraverseCXXNoexceptExpr(CXXNoexceptExpr*, DataRecursionQueue* = nullptr) -> bool { return true; }
        auto TraverseRequiresExpr(RequiresExpr*, DataRecursionQueue* = nullptr) -> bool { return true; }
        auto TraverseConceptSpecializationExpr(ConceptSpecializationExpr*, DataRecursionQueue* = nullptr) -> bool {
            return true;
        }
        auto TraverseUnaryExprOrTypeTraitExpr(UnaryExprOrTypeTraitExpr*, DataRecursionQueue* = nullptr) -> bool {
            return true;
        }
        auto TraverseCXXTypeidExpr(CXXTypeidExpr* value, DataRecursionQueue* = nullptr) -> bool {
            return value->isTypeOperand() || !value->isPotentiallyEvaluated() || TraverseStmt(value->getExprOperand());
        }
        auto TraverseConstantExpr(ConstantExpr*, DataRecursionQueue* = nullptr) -> bool { return true; }

        auto TraverseDecl(Decl* declaration) -> bool {
            auto* variable = dyn_cast_or_null<VarDecl>(declaration);
            if (variable == nullptr || variable->isConstexpr()) return true;
            TraverseStmt(variable->getInit());
            if (!variable->isStaticLocal()) destroy(variable->getType(), variable->getLocation());
            if (auto* decomposed = dyn_cast<DecompositionDecl>(variable)) {
                for (auto* binding : decomposed->bindings()) {
                    if (auto* holder = binding->getHoldingVar()) TraverseStmt(holder->getInit());
                }
            }
            return true;
        }

        auto TraverseInitListExpr(InitListExpr* list, DataRecursionQueue* = nullptr) -> bool {
            if (auto* semantic = list->isSemanticForm() ? list : list->getSemanticForm()) list = semantic;
            for (auto* value : list->inits()) TraverseStmt(value);
            return true;
        }

        auto TraverseLambdaExpr(LambdaExpr* lambda, DataRecursionQueue* = nullptr) -> bool {
            for (auto* value : lambda->capture_inits()) TraverseStmt(value);
            if (owner_.in_place(lambda->getCallOperator())) TraverseStmt(lambda->getBody());
            return true;
        }

        auto TraverseCXXTryStmt(CXXTryStmt* value, DataRecursionQueue* = nullptr) -> bool {
            auto handled = false;
            for (auto index = 0U; index < value->getNumHandlers(); ++index) {
                auto* handler = value->getHandler(index);
                handled = handled || handler->getExceptionDecl() == nullptr;
                TraverseStmt(handler);
            }
            if (!handled) TraverseStmt(value->getTryBlock());
            return true;
        }

        auto TraverseIfStmt(IfStmt* value, DataRecursionQueue* = nullptr) -> bool {
            if (value->getInit()) TraverseStmt(value->getInit());
            if (value->getConditionVariable()) TraverseDecl(value->getConditionVariable());
            if (value->isConstexpr() && !value->getCond()->isValueDependent()) {
                if (const auto taken = value->getNondiscardedCase(owner_.context_); taken && *taken) {
                    TraverseStmt(const_cast<Stmt*>(*taken));
                }
                return true;
            }
            const auto* condition = dyn_cast<CallExpr>(value->getCond()->IgnoreParenImpCasts());
            const auto contract = runtime_ ? reports_violation(value->getThen())
                                           : owner_.is_contract_check(value->getIfLoc());
            // The group's `is_active` is part of the contract.
            const auto outer = std::exchange(contract_, contract);
            if (!value->isConsteval()) TraverseStmt(value->getCond());
            contract_ = outer;
            const auto constant = value->isNonNegatedConsteval() ||
                (condition && called_name(condition) == "is_constant_evaluated");
            if (!contract && !constant) TraverseStmt(value->getThen());
            // A contract check may declare its group in an `if` for its flags.
            else if (contract && !constant && !runtime_ && isa<CompoundStmt>(value->getThen())) {
                for (auto* statement : cast<CompoundStmt>(value->getThen())->body()) {
                    if (isa<DeclStmt, IfStmt>(statement)) TraverseStmt(statement);
                }
            }
            if (value->getElse() && !value->isNegatedConsteval()) TraverseStmt(value->getElse());
            return true;
        }

        auto TraverseCXXDefaultArgExpr(CXXDefaultArgExpr* value, DataRecursionQueue* = nullptr) -> bool {
            return at_the(value, value->getExpr());
        }
        auto TraverseCXXDefaultInitExpr(CXXDefaultInitExpr* value, DataRecursionQueue* = nullptr) -> bool {
            return at_the(value, value->getExpr());
        }

        auto VisitCallExpr(CallExpr* call) -> bool {
            if (call->isTypeDependent() || call->getCallee()->isTypeDependent() || call->getBuiltinCallee() != 0 ||
                isa<CXXPseudoDestructorExpr>(call->getCallee()->IgnoreParenCasts()) ||
                (contract_ && called_name(call) == "is_active")) {
                return true;
            }
            add(call, owner_.may_throw(call, call->getDirectCallee(), cause::kind::call));
            return true;
        }
        auto VisitCXXConstructExpr(CXXConstructExpr* value) -> bool {
            if (value->isTypeDependent()) return true;
            add(value, owner_.may_throw(value, value->getConstructor(), cause::kind::call));
            return true;
        }
        auto VisitCXXInheritedCtorInitExpr(CXXInheritedCtorInitExpr* value) -> bool {
            add(value, owner_.may_throw(value, value->getConstructor(), cause::kind::call));
            return true;
        }
        auto VisitCXXBindTemporaryExpr(CXXBindTemporaryExpr* value) -> bool {
            destroy(value->getType(), value->getBeginLoc(), value);
            return true;
        }
        auto VisitCXXNewExpr(CXXNewExpr* value) -> bool {
            if (const auto* allocate = value->getOperatorNew(); allocate && !value->isTypeDependent()) {
                add(value, owner_.may_throw(value, allocate, cause::kind::call));
            }
            return true;
        }
        auto VisitCXXDeleteExpr(CXXDeleteExpr* value) -> bool {
            if (value->isTypeDependent()) return true;
            if (const auto* free = value->getOperatorDelete()) add(value, owner_.may_throw(value, free, cause::kind::call));
            if (const auto type = value->getDestroyedType(); !type.isNull()) destroy(type, value->getBeginLoc(), value);
            return true;
        }
        auto VisitCXXThrowExpr(CXXThrowExpr* value) -> bool {
            add(value, cause{cause::kind::throw_});
            return true;
        }
        // A failed cast to a reference throws `std::bad_cast`.
        auto VisitCXXDynamicCastExpr(CXXDynamicCastExpr* value) -> bool {
            if (value->getTypeAsWritten()->isReferenceType() && !value->isTypeDependent() &&
                value->getCastKind() == CK_Dynamic) {
                add(value, cause{cause::kind::cast});
            }
            return true;
        }

    private:
        checker& owner_;
        // In the runtime, the first finding is enough.
        bool runtime_;
        // In a contract check's condition.
        bool contract_ = false;
        // Where code that the function does not write is used, if in such code.
        SourceLocation at_;

        auto add(const Expr* value, const std::optional<cause>& throws) -> void {
            if (!throws) return;
            const auto at = value->getBeginLoc().isMacroID() ? value->getBeginLoc() : value->getExprLoc();
            // A `throw` or cast of the runtime's own is what the function called does.
            const auto* call = dyn_cast<CallExpr>(value);
            if (call && !runtime_ && (throws->function == nullptr || makes_text(call->getDirectCallee()))) add(at, {cause::kind::call, call->getDirectCallee()});
            else add(at, *throws);
        }
        auto add(SourceLocation at, const cause& throws) -> void {
            if (runtime_ && !found.empty()) return;
            found.emplace_back(owner_.sources_.getExpansionLoc(at_.isValid() ? at_ : at), throws);
        }
        auto at_the(const Expr* use, Expr* value) -> bool {
            const auto outer = std::exchange(at_, at_.isValid() ? at_ : use->getExprLoc());
            TraverseStmt(value);
            at_ = outer;
            return true;
        }
        auto destroy(QualType type, SourceLocation at, const Expr* value = nullptr) -> void {
            if (type->isDependentType() || type->isReferenceType()) return;
            const auto* record = owner_.context_.getBaseElementType(type)->getAsCXXRecordDecl();
            if (record == nullptr || !record->hasDefinition() || record->hasTrivialDestructor()) return;
            const auto* destructor = record->getDestructor();
            if (destructor == nullptr) return;
            if (const auto throws = owner_.may_throw(value, destructor, cause::kind::destruction, at)) add(at, *throws);
        }
    };

    // The findings in the body of `function`.
    auto read_body(const FunctionDecl* function, bool runtime) -> std::vector<finding> {
        auto body = reader{*this, runtime};
        body.read(function);
        return std::move(body.found);
    }

    // What may throw when `value` calls `function`, or, when that is null,
    // what its callee points to.
    auto may_throw(const Expr* value, const FunctionDecl* function, cause::kind how, SourceLocation at = {})
        -> std::optional<cause> {
        if (Sema::canCalleeThrow(sema_, value, function, at) != CT_Can) return std::nullopt;
        if (function == nullptr) return cause{};
        const auto* method = dyn_cast<CXXMethodDecl>(function);
        const auto lambda = method && method->getParent()->isLambda() && translated(function->getLocation());
        if (lambda ? in_place(method) : is_contract(function)) return std::nullopt;
        if (lambda ? is_function_expression(function->getLocation()) : !in_runtime(function)) return cause{how, function};
        const FunctionDecl* definition = nullptr;
        // In a template, the runtime's functions are read where it is instantiated.
        if (!function->hasBody(definition)) return std::nullopt;
        const auto [entry, added] = read_.try_emplace(definition);
        if (added) {
            if (const auto found = read_body(definition, true); !found.empty()) read_[definition] = found.front().second;
        }
        return read_[definition];
    }

    // The runtime's own checks and reports of contracts.
    static auto is_contract(const FunctionDecl* function) -> bool {
        const auto* method = dyn_cast<CXXMethodDecl>(function);
        const auto* type = method ? method->getParent() : nullptr;
        if (type == nullptr || !type->getIdentifier() || !in_runtime(type)) return false;
        return type->getName() == "finally_presuccess" ||
            (type->getName() == "contract_group" &&
             (is_named(function, "report_violation") || is_named(function, "enforce")));
    }

    // Whether `lambda`, a call operator in a translated file, is one that lowering writes for a
    // statement or an expression, and has its body where it is written.
    [[nodiscard]] auto in_place(const CXXMethodDecl* lambda) -> bool {
        return !lambda->isTemplated() && !lambda->isTemplateInstantiation() && translated(lambda->getLocation()) &&
            !is_function_expression(lambda->getLocation());
    }

    // The translated file that holds `location`, and the offset there.
    [[nodiscard]] auto place(SourceLocation location) -> std::pair<const lowered_file*, std::uint32_t> {
        const auto [file, offset] = sources_.getDecomposedExpansionLoc(location);
        if (file == sources_.getMainFileID() || file == sources_.getPreambleFileID()) return {&lowered_.main, offset};
        const auto entry = sources_.getFileEntryRefForID(file);
        for (const auto& header : lowered_.headers) {
            const auto path = sources_.getFileManager().getOptionalFileRef(header.path);
            if (entry && path && &path->getFileEntry() == &entry->getFileEntry()) return {&header, offset};
        }
        return {nullptr, offset};
    }

    // Whether the `if` at `location` is one that lowering writes for a contract.
    [[nodiscard]] auto is_contract_check(SourceLocation location) -> bool {
        const auto [file, offset] = place(location);
        const auto* range = file ? file->innermost(offset) : nullptr;
        return range && range->node.kind == node_kind::contract;
    }

    // A function expression's lambda begins its declaration's range.
    [[nodiscard]] auto is_function_expression(SourceLocation location) -> bool {
        const auto [file, offset] = place(location);
        const auto* range = file ? file->declaration_at(offset) : nullptr;
        return range && range->begin == offset;
    }

    // Whether the function at `location` is declared `noexcept`.
    [[nodiscard]] auto declared(SourceLocation location) -> bool {
        const auto [file, offset] = place(location);
        return file && file->in_declared_noexcept(offset);
    }

    auto report(SourceLocation at, const cause& value) -> void {
        using how = cause::kind;
        const auto* function = value.function;
        const auto* method = dyn_cast_or_null<CXXMethodDecl>(function);
        const auto* constructor = dyn_cast_or_null<CXXConstructorDecl>(function);
        const auto type = [&] { return "'" + cpp2_type_name(context_.getRecordType(method->getParent()), context_) + "'"; };
        // What may throw, and what its declaration is called.
        auto what = std::string{};
        auto name = std::string{};
        if (value.how == how::throw_) what = "this 'throw' leaves";
        else if (value.how == how::cast) what = "this cast";
        else if (function == nullptr) what = "this call of a function pointer";
        else if (method && method->getParent()->isLambda()) {
            what = "this function expression";
            name = "it";
        }
        else if (value.how == how::destruction) {
            what = "destroying a " + type();
            name = "its destructor";
        }
        else if (constructor) {
            what = std::string{constructor->isCopyConstructor() ? "copying a "
                               : constructor->isMoveConstructor() ? "moving a " : "constructing a "} + type();
            name = "its constructor";
        }
        else if (idioms::is_as_function(function)) what = "this 'as'";
        else if (makes_text(function)) what = "converting a value to text";
        else {
            what = "'" + function->getQualifiedNameAsString() + "'";
            name = "'" + function->getNameAsString() + "'";
        }
        const auto message = value.how == how::throw_
            ? "this 'throw' leaves a function declared 'noexcept' - handle it in a 'try' with a 'catch (_)', or remove "
              "'noexcept'"
            : what + " may throw in a function declared 'noexcept' - " +
                (function && translated(function->getLocation()) ? "declare " + name + " 'noexcept', " : "") +
                "handle what it throws in a 'try' with a 'catch (_)', or remove 'noexcept'";
        if (!reported_.emplace(at, message).second) return;
        auto& diagnostics = context_.getDiagnostics();
        diagnostics.Report(at, diagnostics.getCustomDiagID(DiagnosticsEngine::Error, "cpp2:%0: %1"))
            << noexcept_throws_code << message;
    }
};

// Each function defined in the translated files, function expressions and
// instantiations included.
class finder final : public RecursiveASTVisitor<finder> {
public:
    explicit finder(checker& check) : check_{check} {}

    [[nodiscard]] auto shouldVisitTemplateInstantiations() const -> bool { return true; }
    [[nodiscard]] auto shouldVisitImplicitCode() const -> bool { return true; }

    auto TraverseDecl(Decl* declaration) -> bool {
        if (declaration && !isa<TranslationUnitDecl>(declaration) && declaration->getLocation().isValid() &&
            !check_.translated(declaration->getLocation())) {
            return true;
        }
        return RecursiveASTVisitor::TraverseDecl(declaration);
    }

    auto VisitFunctionDecl(FunctionDecl* function) -> bool {
        check_.check(function);
        return true;
    }

    auto VisitLambdaExpr(LambdaExpr* lambda) -> bool {
        check_.check(lambda->getCallOperator());
        if (auto* pattern = lambda->getCallOperator()->getDescribedFunctionTemplate()) {
            for (auto* specialization : pattern->specializations()) TraverseDecl(specialization);
        }
        return true;
    }

private:
    checker& check_;
};

}

auto report_declared_noexcept(Sema& sema, const lowered_unit& lowered) -> void {
    const auto declares = [](const lowered_file& file) { return !file.declared_noexcept.empty(); };
    if (!declares(lowered.main) && std::ranges::none_of(lowered.headers, declares)) return;
    auto check = checker{sema, lowered};
    finder{check}.TraverseAST(sema.Context);
}

}
