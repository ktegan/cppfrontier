#include "idioms.hpp"
#include "../name_spelling.hpp"

#include <clang/AST/DeclCXX.h>
#include <clang/AST/ExprConcepts.h>
#include <clang/AST/StmtCXX.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Lex/Lexer.h>
#include <llvm/ADT/StringExtras.h>

#include <algorithm>
#include <cctype>

namespace cppfrontier::idioms {

using namespace clang;

auto strip(const Expr* value) -> const Expr* {
    while (value) {
        const auto* next = value->IgnoreImplicit()->IgnoreParens();
        if (const auto* temporary = dyn_cast<MaterializeTemporaryExpr>(next)) next = temporary->getSubExpr();
        else if (const auto* bound = dyn_cast<CXXBindTemporaryExpr>(next)) next = bound->getSubExpr();
        if (next == value) break;
        value = next;
    }
    return value;
}

auto called(const CallExpr* call) -> const Expr* {
    if (const auto* op = dyn_cast<CXXOperatorCallExpr>(call)) {
        return op->getOperator() == OO_Call && op->getNumArgs() > 0 ? op->getArg(0) : nullptr;
    }
    return call->getCallee();
}

auto moved_operand(const Expr* value) -> const Expr* {
    const auto* call = dyn_cast_or_null<CallExpr>(strip(value));
    if (!call || call->getNumArgs() != 1) return nullptr;
    const auto* function = call->getDirectCallee();
    if (!function || !function->getIdentifier()) return nullptr;
    const auto name = function->getName();
    if (name != "move" && name != "forward") return nullptr;
    const auto* scope = dyn_cast<NamespaceDecl>(function->getDeclContext()->getEnclosingNamespaceContext());
    while (scope && scope->isInline()) scope = dyn_cast<NamespaceDecl>(scope->getParent());
    if (!scope || !scope->getIdentifier()) return nullptr;
    const auto outer = scope->getName();
    if (outer != "std" && outer != "cpp2" && outer != "impl") return nullptr;
    return call->getArg(0);
}

auto head_location(const Expr* callee) -> SourceLocation {
    callee = strip(callee);
    if (!callee) return {};
    if (const auto* operand = moved_operand(callee)) return head_location(operand);
    if (const auto* d = dyn_cast<DeclRefExpr>(callee)) return d->getLocation();
    if (const auto* m = dyn_cast<MemberExpr>(callee)) return m->getMemberLoc();
    if (const auto* u = dyn_cast<UnresolvedLookupExpr>(callee)) return u->getNameLoc();
    if (const auto* u = dyn_cast<UnresolvedMemberExpr>(callee)) return u->getMemberLoc();
    if (const auto* d = dyn_cast<DependentScopeDeclRefExpr>(callee)) return d->getLocation();
    if (const auto* d = dyn_cast<CXXDependentScopeMemberExpr>(callee)) return d->getMemberLoc();
    return {};
}

namespace {

auto nonlocal_ufcs(const Expr* value) -> const DeclRefExpr* {
    const auto* reference = dyn_cast_or_null<DeclRefExpr>(strip(value));
    return reference && reference->getDecl()->getDeclName().isIdentifier() &&
                   reference->getDecl()->getName().starts_with(ufcs_object_prefix)
        ? reference : nullptr;
}

auto find_lambda(const Stmt* value) -> const LambdaExpr* {
    if (!value) return nullptr;
    if (const auto* lambda = dyn_cast<LambdaExpr>(value)) return lambda;
    for (const auto* child : value->children()) {
        if (const auto* lambda = find_lambda(child)) return lambda;
    }
    return nullptr;
}

// The value of the first `return` that is reached, skipping `requires`.
auto first_return(const Stmt* value) -> const Expr* {
    if (!value || isa<RequiresExpr>(value)) return nullptr;
    if (const auto* result = dyn_cast<ReturnStmt>(value)) {
        return result->getRetValue() ? strip(result->getRetValue()) : nullptr;
    }
    if (const auto* branch = dyn_cast<IfStmt>(value)) {
        if (const auto* found = first_return(branch->getThen())) return found;
        return first_return(branch->getElse());
    }
    for (const auto* child : value->children()) {
        if (const auto* found = first_return(child)) return found;
    }
    return nullptr;
}

auto name_of(const Expr* value) -> std::string {
    value = strip(value);
    if (const auto* d = dyn_cast_or_null<DeclRefExpr>(value)) return d->getDecl()->getNameAsString();
    if (const auto* m = dyn_cast_or_null<MemberExpr>(value)) return m->getMemberDecl()->getNameAsString();
    return {};
}

// `f` of `[&]() { using ...; return f; }()`, else `value`.
auto returned_function(const Expr* value) -> const Expr* {
    const auto* call = dyn_cast_or_null<CallExpr>(strip(value));
    const auto* lambda = call ? dyn_cast_or_null<LambdaExpr>(strip(called(call))) : nullptr;
    const auto* body = lambda ? dyn_cast_or_null<CompoundStmt>(lambda->getBody()) : nullptr;
    if (!body || body->size() < 2) return value;
    const auto* declaration = dyn_cast<DeclStmt>(body->body_front());
    const auto* returned = dyn_cast<ReturnStmt>(body->body_back());
    return declaration && declaration->isSingleDecl() && isa<UsingDecl>(declaration->getSingleDecl()) && returned
        ? returned->getRetValue() : value;
}

}

ufcs_decoder::ufcs_decoder(ASTContext& context) : context_{context}, sources_{context.getSourceManager()} {}

auto ufcs_decoder::offset_in(FileID file, SourceLocation location) const -> std::optional<unsigned> {
    if (location.isInvalid()) return std::nullopt;
    const auto [found, offset] = sources_.getDecomposedLoc(sources_.getSpellingLoc(location));
    if (found != file) return std::nullopt;
    return offset;
}

auto ufcs_decoder::in_macro(SourceLocation location) const -> bool {
    while (location.isMacroID()) {
        if (Lexer::getImmediateMacroName(location, sources_, context_.getLangOpts()).starts_with(ufcs_macro_name)) {
            return true;
        }
        location = sources_.getImmediateMacroCallerLoc(location);
    }
    return false;
}

auto ufcs_decoder::is_function(const Expr* value) const -> bool {
    value = returned_function(value);
    if (nonlocal_ufcs(value)) return true;
    value = strip(value);
    return value && !isa<CallExpr>(value) && in_macro(value->getBeginLoc());
}

auto ufcs_decoder::parts(const CallExpr* call) const -> std::optional<ufcs_parts> {
    const auto* inner = dyn_cast_or_null<CallExpr>(strip(called(call)));
    if (!inner || !is_function(called(inner))) return std::nullopt;
    return ufcs_parts{call, returned_function(called(inner))};
}

auto ufcs_decoder::name_location(const ufcs_parts& parts) const -> SourceLocation {
    if (const auto* reference = nonlocal_ufcs(parts.function)) return sources_.getSpellingLoc(reference->getLocation());
    const auto written = sources_.getExpansionLoc(strip(parts.function)->getBeginLoc());
    const auto file = sources_.getFileID(written);
    // The names the lambda's body spells from the macro's arguments are in the
    // file the call is written in; the function's is the last.
    auto best = std::optional<unsigned>{};
    const auto visit = [&](const auto& self, const Stmt* value) -> void {
        if (!value) return;
        auto location = SourceLocation{};
        if (const auto* d = dyn_cast<DeclRefExpr>(value)) location = d->getLocation();
        else if (const auto* m = dyn_cast<MemberExpr>(value)) location = m->getMemberLoc();
        else if (const auto* u = dyn_cast<UnresolvedLookupExpr>(value)) location = u->getNameLoc();
        else if (const auto* u = dyn_cast<UnresolvedMemberExpr>(value)) location = u->getMemberLoc();
        else if (const auto* d = dyn_cast<DependentScopeDeclRefExpr>(value)) location = d->getLocation();
        else if (const auto* d = dyn_cast<CXXDependentScopeMemberExpr>(value)) location = d->getMemberLoc();
        if (const auto at = offset_in(file, location); at && (!best || *at > *best)) best = at;
        for (const auto* child : value->children()) self(self, child);
    };
    if (const auto* lambda = find_lambda(parts.function)) visit(visit, lambda->getBody());
    if (best) return sources_.getComposedLoc(file, *best);
    // Else the last identifier inside `CPP2_UFCS...(...)`.
    const auto begin = offset_in(file, written);
    if (!begin) return {};
    const auto buffer = sources_.getBufferData(file);
    const auto word = [&](std::size_t at) {
        return std::isalnum(static_cast<unsigned char>(buffer[at])) || buffer[at] == '_';
    };
    auto at = std::size_t{*begin};
    while (at < buffer.size() && word(at)) ++at;
    while (at < buffer.size() && std::isspace(static_cast<unsigned char>(buffer[at]))) ++at;
    if (at >= buffer.size() || buffer[at] != '(') return {};
    auto depth = 0;
    for (; at < buffer.size(); ++at) {
        if (buffer[at] == '(') ++depth;
        else if (buffer[at] == ')' && --depth == 0) break;
        else if (std::isalpha(static_cast<unsigned char>(buffer[at])) || buffer[at] == '_') {
            const auto start = at;
            while (at + 1 < buffer.size() && word(at + 1)) ++at;
            if (buffer.substr(start, at + 1 - start) != "template") best = static_cast<unsigned>(start);
        }
    }
    return best ? sources_.getComposedLoc(file, *best) : SourceLocation{};
}

auto ufcs_decoder::decode(const CallExpr* call) const -> target {
    auto result = target{};
    const auto* receiver = call->getDirectCallee();
    if (!receiver || !receiver->getBody()) {
        result.failure = "no receiver body";
        return result;
    }
    const auto* to_lambda = dyn_cast_or_null<CallExpr>(first_return(receiver->getBody()));
    if (!to_lambda || !to_lambda->getDirectCallee() || !to_lambda->getDirectCallee()->getBody()) {
        result.failure = "no lambda call";
        return result;
    }
    const auto* chosen = first_return(to_lambda->getDirectCallee()->getBody());
    const auto* taken = dyn_cast_or_null<CallExpr>(chosen);
    if (!taken) {
        result.failure = chosen ? std::string{"returns "} + chosen->getStmtClassName() : "no branch";
        return result;
    }
    if (isa<CXXMemberCallExpr>(taken)) result.how = form::member;
    else if (const auto* op = dyn_cast<CXXOperatorCallExpr>(taken)) {
        result.how = op->getOperator() == OO_Call ? form::member_callable : form::operator_;
        if (result.how == form::member_callable) result.member = name_of(called(taken));
    }
    result.function = taken->getDirectCallee();
    result.call = taken;
    if (!result.function) result.failure = "indirect";
    return result;
}

auto inspect_lambda(const CallExpr* call) -> const LambdaExpr* {
    const auto* lambda = dyn_cast_or_null<LambdaExpr>(strip(called(call)));
    if (!lambda) return nullptr;
    const auto* op = lambda->getCallOperator();
    if (op->getNumParams() == 0) return lambda;
    if (op->getNumParams() == 1 && op->getParamDecl(0)->getIdentifier() &&
        op->getParamDecl(0)->getName() == StringRef{inspect_subject}) {
        return lambda;
    }
    return nullptr;
}

auto is_as_function(const FunctionDecl* function) -> bool {
    if (!function || !function->getIdentifier()) return false;
    const auto name = function->getName();
    if (name != "is" && name != "as" && name != "as_" && name != "is_value" && name != "type_is") return false;
    const auto* scope = dyn_cast<NamespaceDecl>(function->getDeclContext()->getEnclosingNamespaceContext());
    return scope && scope->getIdentifier() && (scope->getName() == "impl" || scope->getName() == "cpp2");
}

auto is_binding_function(const FunctionDecl* function) -> bool {
    if (is_as_function(function)) return function->getName().starts_with("as");
    if (!function || !function->getIdentifier() || function->getName() != "bound_value") return false;
    const auto* scope = dyn_cast<NamespaceDecl>(function->getDeclContext());
    return scope && scope->getIdentifier() && scope->getName() == "impl";
}

auto braced_construction(const Expr* value) -> const CXXConstructExpr* {
    const auto* call = dyn_cast_or_null<CallExpr>(strip(value));
    const auto* function = call ? call->getDirectCallee() : nullptr;
    if (!function || !function->getIdentifier() || function->getName() != "braced") return nullptr;
    const auto* scope = dyn_cast<NamespaceDecl>(function->getDeclContext());
    if (!scope || !scope->getIdentifier() || scope->getName() != "impl") return nullptr;
    const auto* returned = first_return(function->getBody());
    if (const auto* cast = dyn_cast_or_null<CXXFunctionalCastExpr>(returned)) returned = strip(cast->getSubExpr());
    return dyn_cast_or_null<CXXConstructExpr>(returned);
}

auto subscript_step(const FunctionDecl* function) -> bool {
    if (!function) return false;
    const auto* method = dyn_cast<CXXMethodDecl>(function);
    const auto* named = method ? static_cast<const NamedDecl*>(method->getParent()) : function;
    if (!named->getIdentifier()) return false;
    const auto name = named->getName();
    if (method ? name != "in_bounds_subscript" : name != "assert_in_bounds") return false;
    const auto* scope = dyn_cast<NamespaceDecl>(named->getDeclContext()->getEnclosingNamespaceContext());
    return scope && scope->getIdentifier() && scope->getName() == "impl";
}

auto checked_subscript(const CallExpr* call) -> const FunctionDecl* {
    const auto* function = call->getDirectCallee();
    // Each step returns the next one's call, last the subscript; a step
    // called again ends none.
    auto followed = std::vector<const FunctionDecl*>{};
    while (subscript_step(function) && std::ranges::find(followed, function) == followed.end()) {
        followed.push_back(function);
        const auto* body = dyn_cast_or_null<CompoundStmt>(function->getBody());
        const auto* last = body && !body->body_empty() ? dyn_cast<ReturnStmt>(body->body_back()) : nullptr;
        const auto* next = last ? dyn_cast_or_null<CallExpr>(strip(last->getRetValue())) : nullptr;
        if (!next) return nullptr;
        function = next->getDirectCallee();
        if (const auto* op = dyn_cast<CXXOperatorCallExpr>(next); op && op->getOperator() == OO_Subscript) {
            return function;
        }
    }
    return nullptr;
}

auto checked_operator(const CallExpr* call, const FunctionDecl*& target) -> bool {
    target = nullptr;
    const auto* function = call->getDirectCallee();
    // A helper, or an operator of a helper class such as `checked_shift_operand`.
    const auto* method = dyn_cast_or_null<CXXMethodDecl>(function);
    const NamedDecl* named = method ? static_cast<const NamedDecl*>(method->getParent()) : function;
    if (!named || !named->getIdentifier() || !named->getName().starts_with("checked_")) return false;
    const auto* scope = dyn_cast<NamespaceDecl>(function->getDeclContext()->getEnclosingNamespaceContext());
    if (!scope || !scope->getIdentifier() || scope->getName() != "cpp2" ||
        !scope->getDeclContext()->getRedeclContext()->isTranslationUnit()) {
        return false;
    }
    // The plain operator's overload is `return std::forward<A>(a) + std::forward<B>(b);`.
    const auto* body = dyn_cast_or_null<CompoundStmt>(function->getBody());
    const auto* only = body && body->size() == 1 ? dyn_cast<ReturnStmt>(body->body_front()) : nullptr;
    if (const auto* op = only ? dyn_cast_or_null<CXXOperatorCallExpr>(strip(only->getRetValue())) : nullptr) {
        target = op->getDirectCallee();
    }
    return true;
}

auto initialized_member(const CXXCtorInitializer* initializer) -> const FieldDecl* {
    return initializer->isWritten() ? initializer->getMember() : nullptr;
}

auto ufcs_arguments(const CallExpr* call, const CallExpr* inner) -> std::vector<ufcs_argument> {
    auto written = std::vector<const Expr*>{};
    const auto* receiver = dyn_cast_or_null<CallExpr>(strip(called(call)));
    if (!isa<CXXMemberCallExpr>(inner) && receiver && receiver->getNumArgs() > 0) {
        written.push_back(receiver->getArg(receiver->getNumArgs() - 1));
    }
    // An operator call's first argument is the callable.
    for (auto index = isa<CXXOperatorCallExpr>(call) ? 1U : 0U; index < call->getNumArgs(); ++index) {
        written.push_back(call->getArg(index));
    }
    const auto* method = dyn_cast_or_null<CXXMethodDecl>(inner->getDirectCallee());
    const auto objects = isa<CXXOperatorCallExpr>(inner) && method && !method->isStatic() ? 1U : 0U;
    auto result = std::vector<ufcs_argument>{};
    for (unsigned at = 0; at < written.size() && at < inner->getNumArgs(); ++at) {
        result.push_back({written[at], inner->getArg(at), at < objects ? std::nullopt : std::optional{at - objects}});
    }
    return result;
}

auto template_parameter_value(const SubstNonTypeTemplateParmExpr* value, const ASTContext& context)
    -> std::optional<std::string> {
    const auto* replacement = value->getReplacement();
    if (!replacement || replacement->isValueDependent()) return std::nullopt;
    if (const auto integer = replacement->getIntegerConstantExpr(context)) return llvm::toString(*integer, 10);
    return std::nullopt;
}

}
