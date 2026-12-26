#include "unread_capture.hpp"

#include "idioms.hpp"
#include "type_shape.hpp"
#include "unit_sources.hpp"

#include <clang/AST/RecursiveASTVisitor.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>

namespace cppfrontier {

using namespace clang;

namespace {

// The changes of each capture of one function expression, and those it reads.
class capture_uses final {
public:
    explicit capture_uses(const LambdaExpr* lambda) {
        for (const auto& capture : lambda->captures()) {
            if (lambda->isInitCapture(&capture)) captures_.insert(capture.getCapturedVar());
        }
        if (!captures_.empty()) statement(lambda->getBody());
    }

    // The first change of each capture that nothing reads.
    [[nodiscard]] auto unread() const -> std::map<const ValueDecl*, const Expr*> {
        auto result = changes_;
        for (const auto* read : reads_) result.erase(read);
        return result;
    }

private:
    std::set<const ValueDecl*> captures_;
    std::set<const ValueDecl*> reads_;
    std::map<const ValueDecl*, const Expr*> changes_;

    // The capture that `value` names, or null.
    [[nodiscard]] auto named(const Expr* value) const -> const ValueDecl* {
        const auto* name = dyn_cast_or_null<DeclRefExpr>(idioms::strip(value));
        return name && captures_.contains(name->getDecl()) ? name->getDecl() : nullptr;
    }

    // `value`, whose value is used.
    auto used(const Stmt* value) -> void {
        if (!value) return;
        if (const auto* name = dyn_cast<DeclRefExpr>(value)) {
            if (captures_.contains(name->getDecl())) reads_.insert(name->getDecl());
            return;
        }
        if (const auto* lambda = dyn_cast<LambdaExpr>(value)) {
            for (const auto* init : lambda->capture_inits()) used(init);
            statement(lambda->getBody());
            return;
        }
        if (isa<CompoundStmt>(value)) return statement(value);
        for (const auto* child : value->children()) used(child);
    }

    // `value`, whose value, if any, is discarded.
    auto statement(const Stmt* value) -> void {
        if (!value) return;
        if (const auto* cleanups = dyn_cast<ExprWithCleanups>(value)) return statement(cleanups->getSubExpr());
        if (const auto* parens = dyn_cast<ParenExpr>(value)) return statement(parens->getSubExpr());
        if (const auto* cast = dyn_cast<ExplicitCastExpr>(value); cast && cast->getType()->isVoidType()) {
            return statement(cast->getSubExpr());
        }
        if (const auto* loop = dyn_cast<ForStmt>(value)) {
            statement(loop->getInit());
            used(loop->getCond());
            statement(loop->getInc());
            return statement(loop->getBody());
        }
        // An assignment is no value in Cpp2, also as the body `:(x) = a$ += x`.
        if (const auto* returned = dyn_cast<ReturnStmt>(value)) {
            const auto* result = returned->getRetValue() ? returned->getRetValue()->IgnoreUnlessSpelledInSource() : nullptr;
            return result && changed(result) ? statement(result) : used(result);
        }
        if (const auto* target = changed(value)) {
            changes_.try_emplace(named(target), target);
            for (const auto* child : value->children()) {
                const auto* operand = dyn_cast_or_null<Expr>(child);
                if (!operand || !named(operand)) used(child);
                else if (operand != target && idioms::strip(operand) != idioms::strip(target)) used(child);
            }
            return;
        }
        if (isa<Expr>(value)) return used(value);
        // The condition of an `if` or a loop is an expression, and its body a statement.
        const auto* body = [&]() -> const Stmt* {
            if (const auto* loop = dyn_cast<WhileStmt>(value)) return loop->getBody();
            if (const auto* loop = dyn_cast<DoStmt>(value)) return loop->getBody();
            if (const auto* loop = dyn_cast<CXXForRangeStmt>(value)) return loop->getBody();
            if (const auto* choice = dyn_cast<IfStmt>(value)) return choice->getThen();
            return nullptr;
        }();
        const auto* otherwise = isa<IfStmt>(value) ? cast<IfStmt>(value)->getElse() : nullptr;
        const auto is_block = isa<CompoundStmt>(value) || isa<LabelStmt>(value) || isa<CXXTryStmt>(value) ||
            isa<CXXCatchStmt>(value) || isa<AttributedStmt>(value);
        for (const auto* child : value->children()) {
            if (is_block || (child && (child == body || child == otherwise))) statement(child);
            else used(child);
        }
    }

    // The capture that the expression `value` assigns, increments or decrements, or null.
    [[nodiscard]] auto changed(const Stmt* value) const -> const Expr* {
        const Expr* target = nullptr;
        if (const auto* binary = dyn_cast<BinaryOperator>(value)) {
            if (binary->isAssignmentOp()) target = binary->getLHS();
        }
        else if (const auto* unary = dyn_cast<UnaryOperator>(value)) {
            if (unary->isIncrementDecrementOp()) target = unary->getSubExpr();
        }
        else if (const auto* call = dyn_cast<CXXOperatorCallExpr>(value)) {
            if (call->isAssignmentOp()) target = call->getArg(0);
        }
        return target && named(target) ? target : nullptr;
    }
};

class finder final : public RecursiveASTVisitor<finder> {
public:
    finder(ASTContext& context, const lowered_unit& lowered)
        : context_{context}, files_{context.getSourceManager(), lowered}, shapes_{context, nullptr} {}

    [[nodiscard]] auto shouldVisitTemplateInstantiations() const -> bool { return true; }

    auto TraverseDecl(Decl* declaration) -> bool {
        if (declaration && !isa<TranslationUnitDecl>(declaration) && declaration->getLocation().isValid() &&
            !files_.contains(declaration->getLocation())) {
            return true;
        }
        return RecursiveASTVisitor::TraverseDecl(declaration);
    }

    auto VisitLambdaExpr(LambdaExpr* lambda) -> bool {
        const auto* range = files_.range_at(lambda->getBeginLoc());
        if (!range || range->role == piece_role::cpp1) return true;
        for (const auto& [capture, change] : capture_uses{lambda}.unread()) {
            if (is_plain(capture->getType())) report(cast<VarDecl>(capture), change);
        }
        return true;
    }

private:
    ASTContext& context_;
    unit_sources files_;
    type_shape shapes_;
    // Where the changes reported are, each of which an instantiation of a template has again.
    std::set<SourceLocation> reported_;

    // Whether assigning a `type` only changes the object.
    [[nodiscard]] auto is_plain(QualType type) -> bool {
        type = type.getCanonicalType();
        if (type->isScalarType()) return true;
        const auto* record = type->getAsCXXRecordDecl();
        if (!record || !record->hasDefinition() || !type_shape::in_library(record) || !shapes_.owns_elements(record)) return false;
        return std::ranges::all_of(type_shape::type_arguments(type), [&](QualType argument) {
            const auto* policy = argument->getAsCXXRecordDecl();
            return is_plain(argument) || (policy && policy->hasDefinition() && policy->isEmpty());
        });
    }

    auto report(const VarDecl* capture, const Expr* change) -> void {
        const auto* range = files_.range_at(change->getBeginLoc());
        if (!range || !reported_.insert(context_.getSourceManager().getExpansionLoc(change->getBeginLoc())).second) return;
        const auto* value = idioms::strip(capture->getInit());
        if (const auto* copied = dyn_cast_or_null<CXXConstructExpr>(value); copied && copied->getConstructor()->isCopyOrMoveConstructor()) {
            value = idioms::strip(copied->getArg(0));
        }
        if (const auto* moved = idioms::last_use_operand(value)) value = idioms::strip(moved);
        const auto* name = dyn_cast_or_null<DeclRefExpr>(value);
        static constexpr char message[] =
            "cpp2:%0: this changes the copy of %select{the captured value|'%2'}1 that the function expression holds, "
            "which nothing reads%select{| - write '%2&$*' to change '%2' itself}1";
        auto& diagnostics = context_.getDiagnostics();
        diagnostics.Report(change->getBeginLoc(), diagnostics.getCustomDiagID(DiagnosticsEngine::Error, message))
            << "unread-capture" << (name != nullptr) << (name ? name->getDecl()->getNameAsString() : std::string{});
    }
};

}

auto report_unread_captures(ASTContext& context, const lowered_unit& lowered) -> void {
    if (!context.getDiagnostics().hasErrorOccurred()) finder{context, lowered}.TraverseAST(context);
}

}
