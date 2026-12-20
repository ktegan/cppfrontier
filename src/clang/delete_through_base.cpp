#include "delete_through_base.hpp"

#include "idioms.hpp"

#include <clang/AST/DeclTemplate.h>
#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Basic/SourceManager.h>

#include <algorithm>
#include <map>
#include <optional>
#include <vector>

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

// The class that `type`, a `std::unique_ptr<D>` or a `D*`, owns, when it has a base.
auto owned(QualType type) -> const CXXRecordDecl* {
    type = type.getNonReferenceType();
    if (const auto* held = standard(type, "unique_ptr")) type = held->getTemplateArgs()[0].getAsType();
    else if (type->isPointerType()) type = type->getPointeeType();
    else return nullptr;
    const auto* derived = type->getAsCXXRecordDecl();
    return derived && derived->hasDefinition() && derived->getNumBases() > 0 ? derived : nullptr;
}

// Whether `type` is an owner of a class with a base, or a specialization
// that holds one in its template arguments, as `std::tuple<std::unique_ptr<D>&&>`.
auto carries_owner(QualType type) -> bool {
    if (owned(type)) return true;
    const auto* record =
        dyn_cast_or_null<ClassTemplateSpecializationDecl>(type.getNonReferenceType()->getAsCXXRecordDecl());
    if (record == nullptr) return false;
    const auto carries = [](const TemplateArgument& argument) {
        return argument.getKind() == TemplateArgument::Type && carries_owner(argument.getAsType());
    };
    return std::ranges::any_of(record->getTemplateArgs().asArray(), [&](const TemplateArgument& argument) {
        return argument.getKind() == TemplateArgument::Pack ? std::ranges::any_of(argument.pack_elements(), carries)
                                                             : carries(argument);
    });
}

// A conversion of `from`, an owner of a `derived`, to `owner`, a
// `std::unique_ptr<base>`.
struct conversion final {
    QualType from;
    QualType owner;
    const CXXRecordDecl* derived = nullptr;
    const CXXRecordDecl* base = nullptr;
};

// What a function defined outside the translated files does: its first
// conversion, and the functions outside them that it calls.
struct body final {
    std::optional<conversion> converts;
    std::vector<const FunctionDecl*> calls;
};

// Reads the translated files, or with `body`, one function outside them.
class finder final : public RecursiveASTVisitor<finder> {
public:
    finder(ASTContext& context, const lowered_unit& lowered, std::map<FileID, bool>& translated, body* read = nullptr)
        : context_{context}, sources_{context.getSourceManager()}, lowered_{lowered}, translated_{translated},
          body_{read} {}

    [[nodiscard]] auto shouldVisitTemplateInstantiations() const -> bool { return true; }
    [[nodiscard]] auto shouldVisitImplicitCode() const -> bool { return true; }

    auto TraverseDecl(Decl* declaration) -> bool {
        if (body_ == nullptr && declaration && !isa<TranslationUnitDecl>(declaration) &&
            declaration->getLocation().isValid() && !translated(declaration->getLocation())) {
            return true;
        }
        return RecursiveASTVisitor::TraverseDecl(declaration);
    }

    auto VisitCXXConstructExpr(CXXConstructExpr* value) -> bool {
        const auto* argument = value->getNumArgs() > 0 ? value->getArg(0) : nullptr;
        if (argument && found(argument, convert(value->getConstructor(), argument))) return body_ == nullptr;
        return enter(value->getConstructor(), argument ? argument : value, carry(value->arguments()));
    }

    // The constructor that an inherited constructor calls takes its arguments.
    auto VisitCXXInheritedCtorInitExpr(CXXInheritedCtorInitExpr* value) -> bool {
        return enter(value->getConstructor(), value, true);
    }

    auto VisitCallExpr(CallExpr* call) -> bool {
        const auto* method = dyn_cast_or_null<CXXMethodDecl>(call->getDirectCallee());
        // An operator call's first argument is its object.
        const auto first = method && isa<CXXOperatorCallExpr>(call) ? 1U : 0U;
        const auto* argument = call->getNumArgs() > first ? call->getArg(first) : nullptr;
        if (method && argument &&
            (method->getOverloadedOperator() == OO_Equal || (method->getIdentifier() && method->getName() == "reset")) &&
            found(argument, convert(method, argument))) {
            return body_ == nullptr;
        }
        return enter(call->getDirectCallee(), argument ? argument : call, carry(call->arguments()));
    }

    // The calls of functions outside the translated files, and where each is.
    [[nodiscard]] auto calls() const -> const std::vector<std::pair<const FunctionDecl*, const Expr*>>& { return calls_; }

    auto report(const Expr* at, const conversion& value) -> void {
        static constexpr char message[] =
            "cpp2:delete-through-base: converting %0 to %1 deletes the %2 it owns as a %3, whose destructor is not "
            "virtual - make %3 @polymorphic_base or give it a virtual destructor, or hold it in a std::shared_ptr, "
            "which deletes it as a %2";
        auto& diagnostics = context_.getDiagnostics();
        diagnostics.Report(at->getBeginLoc(), diagnostics.getCustomDiagID(DiagnosticsEngine::Warning, message))
            << value.from << value.owner << context_.getRecordType(value.derived)
            << context_.getRecordType(value.base);
    }

private:
    ASTContext& context_;
    const SourceManager& sources_;
    const lowered_unit& lowered_;
    std::map<FileID, bool>& translated_;
    body* body_;
    std::vector<std::pair<const FunctionDecl*, const Expr*>> calls_;

    // In the main file, or a lowered header.
    [[nodiscard]] auto translated(SourceLocation location) -> bool {
        const auto file = sources_.getFileID(sources_.getExpansionLoc(location));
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

    // Whether `value` converts: a conversion that the call itself makes is not
    // looked for again in the function it calls.
    auto found(const Expr* at, const std::optional<conversion>& value) -> bool {
        if (!value) return false;
        if (body_ == nullptr) report(at, *value);
        else if (!body_->converts) body_->converts = value;
        return true;
    }

    // Whether one of `arguments` carries an owner of a class with a base,
    // which the function they are passed to may convert.
    template <typename Arguments>
    [[nodiscard]] static auto carry(Arguments arguments) -> bool {
        return std::ranges::any_of(arguments, [](const Expr* argument) { return carries_owner(argument->getType()); });
    }

    // A call of `function` at `at`, whose arguments carry an owner when
    // `carried`: a function defined outside the translated files, which may
    // convert it. The translated files' own are read in place. A function
    // that converts calls nothing more that matters.
    auto enter(const FunctionDecl* function, const Expr* at, bool carried) -> bool {
        const FunctionDecl* definition = nullptr;
        if (carried && function != nullptr && function->hasBody(definition) &&
            !translated(definition->getLocation())) {
            if (body_ == nullptr) calls_.emplace_back(definition, at);
            else body_->calls.push_back(definition);
        }
        return body_ == nullptr || !body_->converts;
    }

    // `method` of `std::unique_ptr<B>` taking `argument`, an owner of a D.
    [[nodiscard]] auto convert(const CXXMethodDecl* method, const Expr* argument) const -> std::optional<conversion> {
        if (method == nullptr) return std::nullopt;
        const auto* owner = standard(context_.getRecordType(method->getParent()), "unique_ptr");
        if (owner == nullptr || owner->getTemplateArgs().size() != 2) return std::nullopt;
        const auto* base = owner->getTemplateArgs()[0].getAsType()->getAsCXXRecordDecl();
        if (base == nullptr || !standard(owner->getTemplateArgs()[1].getAsType(), "default_delete")) return std::nullopt;
        const auto* value = idioms::strip(argument);
        const auto* derived = owned(value->getType());
        if (derived == nullptr || !base->hasDefinition() ||
            derived->getCanonicalDecl() == base->getCanonicalDecl() || !derived->isDerivedFrom(base) ||
            virtual_destructor(base)) {
            return std::nullopt;
        }
        return conversion{value->getType().getNonReferenceType(), context_.getRecordType(method->getParent()),
                          derived, base};
    }
};

}

auto report_delete_through_base(ASTContext& context, const lowered_unit& lowered) -> void {
    auto translated = std::map<FileID, bool>{};
    auto files = finder{context, lowered, translated};
    files.TraverseAST(context);
    // The functions outside that the translated files call, and those they call.
    auto bodies = std::map<const FunctionDecl*, body>{};
    auto pending = std::vector<const FunctionDecl*>{};
    for (const auto& [function, at] : files.calls()) pending.push_back(function);
    while (!pending.empty()) {
        const auto* function = pending.back();
        pending.pop_back();
        const auto [entry, added] = bodies.try_emplace(function);
        if (!added) continue;
        finder{context, lowered, translated, &entry->second}.TraverseDecl(const_cast<FunctionDecl*>(function));
        pending.insert(pending.end(), entry->second.calls.begin(), entry->second.calls.end());
    }
    // A function converts when one it calls does.
    auto callers = std::map<const FunctionDecl*, std::vector<const FunctionDecl*>>{};
    for (const auto& [function, read] : bodies) {
        if (read.converts) pending.push_back(function);
        for (const auto* callee : read.calls) callers[callee].push_back(function);
    }
    while (!pending.empty()) {
        const auto* function = pending.back();
        pending.pop_back();
        for (const auto* caller : callers[function]) {
            if (bodies[caller].converts) continue;
            bodies[caller].converts = bodies[function].converts;
            pending.push_back(caller);
        }
    }
    for (const auto& [function, at] : files.calls()) {
        if (const auto& value = bodies[function].converts) files.report(at, *value);
    }
}

}
