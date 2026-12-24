#include "unknown_holder.hpp"

#include "idioms.hpp"
#include "type_shape.hpp"
#include "unit_sources.hpp"

#include <clang/AST/DeclTemplate.h>
#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Lex/Lexer.h>

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace cppfrontier {

using namespace clang;

namespace {

// A holder that a last use's trait names: `decltype(h)`, also as
// `std::remove_reference_t<decltype(h)>`, or `taken_over<decltype(p)>`.
struct holder final {
    std::string name;
    // The type the trait decides, and the holder's declared type.
    QualType type;
    QualType declared;
    bool taken_over = false;
};

// A holder of a last use whose type owns its data only by the trait's default,
// the class of its data that the default was applied to and that refers,
// and the holder of its set used later, which may be made from it.
struct finding final {
    holder held;
    QualType part;
    std::string later;
};

// The expressions that may be moved from: bound to an rvalue reference
// parameter, or the object of a `&&` member function, also through
// `std::move` and `std::forward`. A forwarding reference `T&&` of a function
// template moves its argument where the instantiated body moves the parameter,
// and a function's result made braced, `return {a, std::forward<T>(p)};`, the
// argument of `p` where a member function of it moves the reference member
// that `p` initializes. So a `CPP2_UFCS` call's object and arguments are
// followed into its lambda's body.
class moves final {
public:
    auto call(const CallExpr* value) -> void {
        // `std::move(x)` and `std::forward<T>(x)` are seen through.
        if (strip(value) != value) return;
        const auto* function = value->getDirectCallee();
        const auto* method = dyn_cast_or_null<CXXMethodDecl>(function);
        // A member operator's first argument is its object.
        const auto object = isa<CXXOperatorCallExpr>(value) && method && method->isInstance() ? 1u : 0u;
        const auto* member = dyn_cast<CXXMemberCallExpr>(value);
        const auto* receiver = member ? member->getImplicitObjectArgument()
            : object == 1 && value->getNumArgs() > 0 ? value->getArg(0) : nullptr;
        if (receiver != nullptr && method != nullptr) {
            if (method->getRefQualifier() == RQ_RValue) consume(receiver);
            hand_over(receiver, method);
        }
        if (function == nullptr || object > value->getNumArgs()) return;
        bind(function, value->getArgs() + object, value->getNumArgs() - object);
    }

    auto construct(const CXXConstructExpr* value) -> void {
        bind(value->getConstructor(), value->getArgs(), value->getNumArgs());
    }

    // Whether `value` may be moved from.
    auto moved(const Expr* value) -> bool { return moved_key(key(value)); }

private:
    // A parameter of a function's definition, or a member of the object of a
    // member function, that the function may move from.
    struct target final {
        const FunctionDecl* function;
        const ValueDecl* moved;
        auto operator<=>(const target&) const = default;
    };
    // The keys of what is moved: a parameter, a member of `this`, or another expression.
    std::set<const void*> consumed_;
    std::multimap<const void*, target> links_;
    std::set<const FunctionDecl*> scanned_;
    std::map<target, bool> results_;
    // Each function's braced result's reference members that its parameters initialize.
    std::map<const FunctionDecl*, std::vector<std::pair<unsigned, const FieldDecl*>>> braced_;

    // A body, whose moves this records; an unevaluated operand moves nothing.
    class body final : public RecursiveASTVisitor<body> {
    public:
        explicit body(moves& found) : found_{found} {}
        auto VisitCallExpr(CallExpr* value) -> bool {
            found_.call(value);
            return true;
        }
        auto VisitCXXConstructExpr(CXXConstructExpr* value) -> bool {
            found_.construct(value);
            return true;
        }
        auto TraverseRequiresExpr(RequiresExpr*) -> bool { return true; }
        auto TraverseUnaryExprOrTypeTraitExpr(UnaryExprOrTypeTraitExpr*) -> bool { return true; }
        auto TraverseCXXNoexceptExpr(CXXNoexceptExpr*) -> bool { return true; }

    private:
        moves& found_;
    };

    // `value` without parentheses, implicit conversions and `std::move` or
    // `std::forward`.
    static auto strip(const Expr* value) -> const Expr* {
        for (;;) {
            value = value->IgnoreParenImpCasts();
            const auto* call = dyn_cast<CallExpr>(value);
            const auto* function = call ? call->getDirectCallee() : nullptr;
            if (function == nullptr || call->getNumArgs() != 1 || !function->isInStdNamespace() ||
                !function->getIdentifier() || (function->getName() != "move" && function->getName() != "forward")) {
                return value;
            }
            value = call->getArg(0);
        }
    }

    // What moving `value` moves: the parameter or member of `this` it names, else `value` itself.
    static auto key(const Expr* value) -> const void* {
        value = strip(value);
        if (const auto* reference = dyn_cast<DeclRefExpr>(value); reference && isa<ParmVarDecl>(reference->getDecl())) {
            return reference->getDecl();
        }
        if (const auto* member = dyn_cast<MemberExpr>(value); member && isa<CXXThisExpr>(member->getBase()->IgnoreParenImpCasts())) {
            return member->getMemberDecl();
        }
        return value;
    }

    auto consume(const Expr* value) -> void {
        if (value != nullptr) consumed_.insert(key(value));
    }

    auto link(const Expr* value, const FunctionDecl* function, const ValueDecl* moved) -> void {
        links_.emplace(key(value), target{function, moved});
    }

    auto moved_key(const void* found) -> bool {
        if (consumed_.contains(found)) return true;
        auto targets = std::vector<target>{};
        for (auto [at, end] = links_.equal_range(found); at != end; ++at) targets.push_back(at->second);
        return std::ranges::any_of(targets, [&](const target& value) { return moves_through(value); });
    }

    // Whether the body of `value.function` moves from `value.moved`. A
    // function that reaches itself again is taken not to.
    auto moves_through(const target& value) -> bool {
        if (const auto found = results_.find(value); found != results_.end()) return found->second;
        results_.emplace(value, false);
        if (scanned_.insert(value.function).second) {
            auto visitor = body{*this};
            if (const auto* constructor = dyn_cast<CXXConstructorDecl>(value.function)) {
                for (const auto* initializer : constructor->inits()) visitor.TraverseStmt(initializer->getInit());
            }
            visitor.TraverseStmt(value.function->getBody());
        }
        return results_[value] = moved_key(value.moved);
    }

    // The arguments of `function` that bind its rvalue reference parameters;
    // a forwarding reference's, where the body that Clang has moves it.
    auto bind(const FunctionDecl* function, const Expr* const* arguments, unsigned count) -> void {
        const FunctionDecl* definition = nullptr;
        const auto body = function->hasBody(definition) && definition->getNumParams() == function->getNumParams();
        for (unsigned index = 0; index < count && index < function->getNumParams(); ++index) {
            if (!function->getParamDecl(index)->getType()->isRValueReferenceType()) continue;
            if (body && forwarding(function, index)) link(arguments[index], definition, definition->getParamDecl(index));
            else consume(arguments[index]);
        }
    }

    // Whether parameter `index` of `function` is a forwarding reference of
    // the function template it is a specialization of.
    static auto forwarding(const FunctionDecl* function, unsigned index) -> bool {
        const auto* primary = function->getPrimaryTemplate();
        if (primary == nullptr) return false;
        const auto* pattern = primary->getTemplatedDecl();
        const auto depth = primary->getTemplateParameters()->getDepth();
        auto at = 0u;
        for (const auto* written : pattern->parameters()) {
            const auto count = written->isParameterPack() ? function->getNumParams() + 1 - pattern->getNumParams() : 1u;
            if (index < at + count) {
                auto type = written->getType();
                if (const auto* pack = type->getAs<PackExpansionType>()) type = pack->getPattern();
                const auto* reference = type->getAs<RValueReferenceType>();
                if (reference == nullptr || reference->getPointeeType().hasQualifiers()) return false;
                const auto* parameter = reference->getPointeeType()->getAs<TemplateTypeParmType>();
                return parameter != nullptr && parameter->getDepth() == depth;
            }
            at += count;
        }
        return false;
    }

    // An object `made` by a call whose function returns it braced: each
    // argument that initializes a reference member is moved where `method`,
    // called on the object, moves that member.
    auto hand_over(const Expr* made, const CXXMethodDecl* method) -> void {
        const auto* call = dyn_cast<CallExpr>(idioms::strip(made));
        const auto* function = call ? call->getDirectCallee() : nullptr;
        if (function == nullptr) return;
        const auto* maker = dyn_cast<CXXMethodDecl>(function);
        const auto object = isa<CXXOperatorCallExpr>(call) && maker && maker->isInstance() ? 1u : 0u;
        for (const auto& [index, field] : braced(function)) {
            if (index + object < call->getNumArgs() && field->getParent() == method->getParent()) {
                link(call->getArg(index + object), method, field);
            }
        }
    }

    // The parameters of `function` that its braced result's reference
    // members bind, `return {a, std::forward<T>(p)};`, with those members.
    auto braced(const FunctionDecl* function) -> const std::vector<std::pair<unsigned, const FieldDecl*>>& {
        if (const auto found = braced_.find(function); found != braced_.end()) return found->second;
        auto& result = braced_[function];
        const auto* record = function->getReturnType()->getAsCXXRecordDecl();
        if (record == nullptr || !record->hasDefinition() ||
            std::ranges::none_of(record->fields(), [](const FieldDecl* field) { return field->getType()->isReferenceType(); })) {
            return result;
        }
        const auto* body = dyn_cast_or_null<CompoundStmt>(function->getBody());
        const auto* last = body != nullptr && !body->body_empty() ? dyn_cast<ReturnStmt>(body->body_back()) : nullptr;
        const auto* list = last != nullptr && last->getRetValue() ? dyn_cast<InitListExpr>(idioms::strip(last->getRetValue())) : nullptr;
        if (list == nullptr) return result;
        auto index = 0u;
        for (const auto* field : record->getDefinition()->fields()) {
            if (index >= list->getNumInits()) break;
            const auto* reference = dyn_cast<DeclRefExpr>(strip(list->getInit(index++)));
            const auto* parameter = reference ? dyn_cast<ParmVarDecl>(reference->getDecl()) : nullptr;
            if (field->getType()->isReferenceType() && parameter && parameter->getDeclContext() == function) {
                result.emplace_back(parameter->getFunctionScopeIndex(), field);
            }
        }
        return result;
    }
};

class finder final : public RecursiveASTVisitor<finder> {
public:
    finder(ASTContext& context, const lowered_unit& lowered)
        : context_{context}, translated_{context.getSourceManager(), lowered}, shapes_{context, lowered.rules.get()} {}

    [[nodiscard]] auto shouldVisitTemplateInstantiations() const -> bool { return true; }
    [[nodiscard]] auto shouldVisitImplicitCode() const -> bool { return true; }

    auto TraverseDecl(Decl* declaration) -> bool {
        if (declaration && !isa<TranslationUnitDecl>(declaration) && declaration->getLocation().isValid() &&
            !translated_.contains(declaration->getLocation())) {
            return true;
        }
        return RecursiveASTVisitor::TraverseDecl(declaration);
    }

    // `cpp2::impl::last_use<H...>(s)`, `last_use_forward<D, H...>(s)`,
    // `last_use_argument<H...>(s)` or `last_use_move_only<H...>(s)`: each
    // set of holders `H` must own its data for `s` to move.
    auto VisitCallExpr(CallExpr* call) -> bool {
        moves_.call(call);
        const auto* function = call->getDirectCallee();
        if (function == nullptr || !function->getIdentifier() || !function->getName().starts_with("last_use") ||
            call->getNumArgs() != 1 || call->isInstantiationDependent()) {
            return true;
        }
        const auto name = function->getName();
        const auto forward = name == "last_use_forward";
        const auto* space = dyn_cast<NamespaceDecl>(function->getDeclContext());
        if ((name != "last_use" && !forward && name != "last_use_argument" && name != "last_use_move_only") ||
            space == nullptr || !space->getIdentifier() || space->getName() != "impl") {
            return true;
        }
        const auto* reference = dyn_cast<DeclRefExpr>(call->getCallee()->IgnoreImpCasts());
        if (reference == nullptr) return true;
        space_ = space;
        // A trivially copyable `s` is the same after a move.
        if (call->getArg(0)->getType().isTriviallyCopyableType(context_)) return true;
        const auto arguments = reference->template_arguments();
        for (std::size_t index = forward ? 1 : 0; index < arguments.size(); ++index) {
            const auto& written = arguments[index].getArgument();
            if (written.getKind() != TemplateArgument::Type) continue;
            if (const auto found = referring(written.getAsType())) {
                found_.push_back({call, reference, *found});
                break;
            }
        }
        return true;
    }

    auto VisitCXXConstructExpr(CXXConstructExpr* construct) -> bool {
        moves_.construct(construct);
        return true;
    }

    // Reports the last uses found whose `s` a call or constructor may move
    // from, each place once over a template's instantiations.
    auto report_moved() -> void {
        for (const auto& [call, reference, found] : found_) {
            if (moves_.moved(call) && reported_.insert(reference->getLocation().getRawEncoding()).second) {
                report(reference, call->getArg(0), found);
            }
        }
    }

private:
    ASTContext& context_;
    unit_sources translated_;
    type_shape shapes_;
    // The runtime's `cpp2::impl`, and its `owner` and `cpp2::owns_data`.
    const NamespaceDecl* space_ = nullptr;
    VarTemplateDecl* owner_ = nullptr;
    ClassTemplateDecl* owns_data_ = nullptr;
    std::set<SourceLocation::UIntTy> reported_;
    // The last uses whose holders refer.
    struct candidate final {
        const CallExpr* call;
        const DeclRefExpr* reference;
        finding found;
    };
    std::vector<candidate> found_;
    moves moves_;

    // The holder of the set `written` whose type owns its data only by the
    // default and refers, when no holder of the set owns its data otherwise
    // and the set's `owner` holds, so that the last use moves.
    auto referring(QualType written) -> std::optional<finding> {
        auto holders = std::vector<holder>{};
        if (const auto* set = runtime_template(written); set && template_name(set) == "known_owner") return std::nullopt;
        else if (set && template_name(set) == "any_owner") {
            for (const auto& argument : set->template_arguments()) {
                if (argument.getKind() == TemplateArgument::Type) holders.push_back(holder_of(argument.getAsType()));
            }
        }
        else holders.push_back(holder_of(written));
        if (owner(written.getCanonicalType()) != true) return std::nullopt;
        auto result = std::optional<finding>{};
        for (const auto& value : holders) {
            // A holder whose own answer is unknown may own its data.
            const auto owns = holders.size() == 1 ? std::optional{true} : owner(value.type);
            if (!owns) return std::nullopt;
            if (!*owns) continue;
            if (value.taken_over) return std::nullopt;
            auto parts = std::vector<QualType>{};
            auto path = std::vector<const CXXRecordDecl*>{};
            defaulted_parts(value.type, parts, path);
            const auto refers = std::ranges::find_if(parts, [&](QualType part) { return shapes_.refers(part); });
            if (refers == parts.end()) return std::nullopt;
            if (!result) result = finding{value, *refers, holders.back().name};
        }
        return result;
    }

    // The runtime's class or alias template that `written` names before a
    // `decltype`: `any_owner`, `known_owner`, `taken_over` or
    // `std::remove_reference_t`.
    auto runtime_template(QualType written) const -> const TemplateSpecializationType* {
        for (auto type = written; !type.isNull();) {
            if (isa<DecltypeType>(type.getTypePtr())) return nullptr;
            if (const auto* specialization = dyn_cast<TemplateSpecializationType>(type.getTypePtr())) {
                const auto name = template_name(specialization);
                return name == "any_owner" || name == "known_owner" || name == "taken_over" ||
                        name == "remove_reference_t"
                    ? specialization
                    : nullptr;
            }
            const auto next = type.getSingleStepDesugaredType(context_);
            if (next == type) return nullptr;
            type = next;
        }
        return nullptr;
    }

    static auto template_name(const TemplateSpecializationType* type) -> StringRef {
        const auto* declaration = type->getTemplateName().getAsTemplateDecl();
        return declaration != nullptr && declaration->getIdentifier() ? declaration->getName() : StringRef{};
    }

    auto holder_of(QualType written) const -> holder {
        auto result = holder{.type = written.getCanonicalType()};
        auto type = written;
        while (const auto* wrapper = runtime_template(type)) {
            if (template_name(wrapper) == "taken_over") result.taken_over = true;
            const auto arguments = wrapper->template_arguments();
            if (arguments.size() != 1 || arguments[0].getKind() != TemplateArgument::Type) break;
            type = arguments[0].getAsType();
        }
        for (; !type.isNull(); type = type.getSingleStepDesugaredType(context_)) {
            if (const auto* named = dyn_cast<DecltypeType>(type.getTypePtr())) {
                if (const auto* name = dyn_cast<DeclRefExpr>(named->getUnderlyingExpr()->IgnoreParens())) {
                    result.name = name->getDecl()->getName().str();
                    result.declared = name->getDecl()->getType().getNonReferenceType();
                }
                break;
            }
            if (type.getSingleStepDesugaredType(context_) == type) break;
        }
        if (result.declared.isNull()) result.declared = result.type;
        return result;
    }

    // The value of `cpp2::impl::owner<type>` where the translation instantiated it.
    auto owner(QualType type) -> std::optional<bool> {
        if (owner_ == nullptr) {
            for (auto* found : space_->getPrimaryContext()->lookup(&context_.Idents.get("owner"))) {
                if ((owner_ = dyn_cast<VarTemplateDecl>(found)) != nullptr) break;
            }
            if (owner_ == nullptr) return std::nullopt;
        }
        void* position = nullptr;
        const auto argument = TemplateArgument{type};
        auto* specialization = owner_->findSpecialization(ArrayRef{argument}, position);
        const auto* value = specialization != nullptr ? specialization->evaluateValue() : nullptr;
        if (value == nullptr || !value->isInt()) return std::nullopt;
        return value->getInt().getBoolValue();
    }

    // A member `name` of `record` or of a base, as `U::name` finds it.
    auto member(const CXXRecordDecl* record, StringRef name) const -> const NamedDecl* {
        if (record == nullptr || !record->hasDefinition()) return nullptr;
        record = record->getDefinition();
        if (const auto found = record->lookup(&context_.Idents.get(name)); !found.empty()) return found.front();
        for (const auto& base : record->bases()) {
            if (const auto* found = member(base.getType()->getAsCXXRecordDecl(), name)) return found;
        }
        return nullptr;
    }

    // The types that a member type alias `name` of `record`, as
    // `data_of<M...>`, lists; none when it has none.
    auto listed(const CXXRecordDecl* record, StringRef name) const -> std::optional<std::vector<QualType>> {
        const auto* alias = dyn_cast_or_null<TypedefNameDecl>(member(record, name));
        if (alias == nullptr) return std::nullopt;
        return type_shape::type_arguments(alias->getUnderlyingType().getCanonicalType());
    }

    // The specialization `cpp2::owns_data<type>` that the trait read, if any.
    auto owns_data(QualType type) -> const CXXRecordDecl* {
        if (owns_data_ == nullptr) {
            const auto* outer = dyn_cast<NamespaceDecl>(space_->getParent());
            if (outer == nullptr) return nullptr;
            for (auto* found : outer->getPrimaryContext()->lookup(&context_.Idents.get("owns_data"))) {
                if ((owns_data_ = dyn_cast<ClassTemplateDecl>(found)) != nullptr) break;
            }
            if (owns_data_ == nullptr) return nullptr;
        }
        void* position = nullptr;
        const auto argument = TemplateArgument{type};
        return owns_data_->findSpecialization(ArrayRef{argument}, position);
    }

    // Whether `type` is the runtime's class `cpp2::impl::name`, or a specialization of it.
    auto runtime_class(QualType type, StringRef name) const -> bool {
        const auto* record = type->getAsCXXRecordDecl();
        return record != nullptr && record->getIdentifier() && record->getName() == name &&
            record->getDeclContext()->getRedeclContext()->Equals(space_);
    }

    // `T` of `cpp2::impl::pointee<T>`.
    auto pointee(QualType type) const -> std::optional<QualType> {
        if (!runtime_class(type, "pointee")) return std::nullopt;
        const auto arguments = type_shape::type_arguments(type);
        return arguments.size() == 1 ? std::optional{arguments.front()} : std::nullopt;
    }

    // The classes of `type`'s data that `cpp2::impl::owner`, holding for
    // `type`, takes to own their data by its default for a class it does
    // not know (`owns<true, T, Seen>` in runtime/cpp2util.h): a class with
    // no `owns_data` specialization and no `__cpp2_data`, or a class template
    // specialization so, whose type arguments own theirs. `path` holds the
    // classes whose listed data is being decided; one listed again within its
    // own data adds nothing more.
    auto defaulted_parts(QualType type, std::vector<QualType>& parts, std::vector<const CXXRecordDecl*>& path)
        -> void {
        type = type.getCanonicalType();
        if (type->isReferenceType()) return;
        type = type.getUnqualifiedType();
        const auto walk = [&](const std::vector<QualType>& types) {
            for (const auto part : types) defaulted_parts(part, parts, path);
        };
        if (const auto* specialization = owns_data(type)) {
            if (member(specialization, "value") != nullptr) return;
            if (const auto data = listed(specialization, "data")) {
                const auto* listing = specialization->getCanonicalDecl();
                if (std::ranges::find(path, listing) != path.end()) return;
                // A smart pointer's `pointee<T>` of a class with a virtual function lists
                // `unknown`, which stands for the class it points to, decided as `T` is.
                if (const auto pointed = pointee(type); pointed && data->size() == 1 && runtime_class((*data)[0], "unknown")) {
                    return parts.push_back(*pointed);
                }
                path.push_back(listing);
                walk(*data);
                path.pop_back();
                return;
            }
        }
        if (type->isPointerType()) return;
        if (const auto* array = context_.getAsArrayType(type)) {
            return defaulted_parts(array->getElementType(), parts, path);
        }
        if (type->isVoidType()) return parts.push_back(type);
        const auto* record = type->getAsCXXRecordDecl();
        if (record == nullptr) return;
        if (const auto data = listed(record, "__cpp2_data")) {
            if (std::ranges::find(path, record->getCanonicalDecl()) != path.end()) return;
            path.push_back(record->getCanonicalDecl());
            walk(*data);
            path.pop_back();
            return;
        }
        parts.push_back(type);
        const auto* specialization = dyn_cast<ClassTemplateSpecializationDecl>(record);
        if (specialization == nullptr) return;
        const auto all_types = [](const TemplateArgument& argument) {
            return argument.getKind() == TemplateArgument::Type ||
                (argument.getKind() == TemplateArgument::Pack &&
                 std::ranges::all_of(argument.pack_elements(), [](const TemplateArgument& element) {
                     return element.getKind() == TemplateArgument::Type;
                 }));
        };
        if (std::ranges::all_of(specialization->getTemplateArgs().asArray(), all_types)) {
            walk(type_shape::type_arguments(type));
        }
    }

    auto report(const DeclRefExpr* at, const Expr* moved, const finding& value) -> void {
        static constexpr char message[] =
            "cpp2:unknown-holder-last-use: '%0' is moved at its last use while '%1'%select{|, made from '%2',}7 is "
            "used later$LATER, and %select{the type of '%2', %3,|%4, a part of the type of '%2', %3,}5 is a Cpp1 "
            "class that may point into '%0' and that 'cpp2::owns_data' does not describe, so moving '%0' would "
            "leave '%1' pointing into a moved-from object - specialize 'cpp2::owns_data<%6>' as "
            "'std::false_type', which copies '%0' at such last uses, or as 'std::true_type' if the class owns "
            "what it points to, or copy '%0' at this use, as 'std::as_const(%0)'";
        const auto& sources = context_.getSourceManager();
        const auto name = Lexer::getSourceText(CharSourceRange::getTokenRange(moved->getSourceRange()), sources,
                                               context_.getLangOpts());
        auto policy = PrintingPolicy{context_.getLangOpts()};
        policy.SuppressTagKeyword = true;
        const auto whole = value.part == value.held.type.getUnqualifiedType();
        auto& diagnostics = context_.getDiagnostics();
        diagnostics.Report(at->getLocation(), diagnostics.getCustomDiagID(DiagnosticsEngine::Error, message))
            << name << value.later << value.held.name << value.held.declared << value.part << (whole ? 0 : 1)
            << value.part.getAsString(policy) << (value.later == value.held.name ? 0 : 1);
    }
};

}

auto report_unknown_holders(ASTContext& context, const lowered_unit& lowered) -> void {
    // Only a lowered file that calls the runtime's `last_use` can report.
    const auto calls = [](const lowered_file& file) { return file.text.find("cpp2::impl::last_use") != std::string::npos; };
    if (!calls(lowered.main) && std::ranges::none_of(lowered.headers, calls)) return;
    auto files = finder{context, lowered};
    files.TraverseAST(context);
    files.report_moved();
}

}
