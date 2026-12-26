#include "body_summary.hpp"

#include "idioms.hpp"

#include <clang/AST/ASTContext.h>
#include <clang/AST/Attr.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/ExprCXX.h>
#include <clang/AST/RecursiveASTVisitor.h>

#include <algorithm>
#include <map>
#include <optional>
#include <set>

namespace cppfrontier {

using namespace clang;

namespace {

using place = body_effect::place;

constexpr auto object_operand = body_effect::object_operand;
constexpr auto global_operand = body_effect::global_operand;
// The deepest depth told apart, as invalidated-view's deepest owner level.
constexpr auto deepest = 3;

// An operand's place. `sealed`: in an owner, whose members are one place
// and whose pointers point into what it owns. Or with `holder`, a place of
// the local that construction initializes, which holds pointers to places
// of operands: below depth 0 the local's own, and from 0, past a pointer it
// holds, those places' (past one it holds in what its members own, deeper).
struct reach final {
    std::int32_t operand = object_operand;
    int depth = 0;
    std::string path;
    bool known = true;
    bool sealed = false;
    // A constructor call, a call whose result holds pointers to operands'
    // places, or a local that assignments give such values (`held`).
    const Expr* holder = nullptr;
    // `place::capture`, or of the `holder`, a lambda.
    int capture = -1;
    // Reached through a holder only assumed to keep the argument (`held_by`).
    bool assumed = false;
    // `place::borrows`.
    bool borrows = false;
    // Since the last pointer, a member of an object, and one of a class that
    // owns what its pointers point to (`manages`).
    bool member = false;
    bool managed = false;

    // Whether a pointer there is a borrow that the object holds.
    [[nodiscard]] auto borrow() const -> bool { return member && !sealed && !managed; }
};

auto join(std::string left, llvm::StringRef right) -> std::string {
    if (left.empty()) return right.str();
    if (!right.empty()) left += "." + right.str();
    return left;
}

// The longest member path that both paths are in.
auto common(std::string_view left, std::string_view right) -> std::string {
    auto length = std::size_t{0};
    for (std::size_t at = 0; at <= std::min(left.size(), right.size()); ++at) {
        const auto left_ends = at == left.size() || left[at] == '.';
        const auto right_ends = at == right.size() || right[at] == '.';
        if (left_ends && right_ends) length = at;
        if (at == left.size() || at == right.size() || left[at] != right[at]) break;
    }
    return std::string{left.substr(0, length)};
}

// The name of the namespace-scope or static object that a path of `global_operand` begins with.
auto global_name(const std::string& path) -> std::string { return path.substr(0, path.find('.')); }

auto place_of(const reach& value) -> place {
    const auto unknown = value.operand == global_operand ? global_name(value.path) : std::string{};
    return {.operand = value.operand, .depth = static_cast<std::uint8_t>(value.depth),
            .path = value.known ? value.path : unknown, .known = value.known, .borrows = value.borrows, .capture = value.capture};
}

auto record_of(QualType type) -> const CXXRecordDecl* {
    if (type.isNull()) return nullptr;
    const auto* record = type.getCanonicalType().getNonReferenceType()->getAsCXXRecordDecl();
    return record ? record->getDefinition() : nullptr;
}

// A class marked `gsl::Owner`, by attribute or borrow rule, as the standard containers and strings.
auto owner_type(type_shape& shapes, QualType type) -> bool {
    const auto* record = record_of(type);
    return record && shapes.attribute(record) == gsl_category::owner;
}

// An owner, or a class with one among its members and bases.
auto holds(type_shape& shapes, QualType type) -> bool {
    if (type.isNull() || type->isReferenceType() || type->isPointerType()) return false;
    if (const auto* array = type.getCanonicalType()->getAsArrayTypeUnsafe()) {
        return holds(shapes, array->getElementType());
    }
    if (owner_type(shapes, type)) return true;
    const auto* record = record_of(type);
    if (!record) return false;
    return std::ranges::any_of(record->bases(), [&](const CXXBaseSpecifier& base) { return holds(shapes, base.getType()); }) ||
        std::ranges::any_of(record->fields(), [&](const FieldDecl* field) { return holds(shapes, field->getType()); });
}

// The paths of the members of `record` that a const member function may
// change: its mutable members that hold an owner, its members' and bases'.
auto mutable_owners(type_shape& shapes, const CXXRecordDecl* record, const std::string& prefix,
                    std::vector<std::string>& into) -> void {
    if (record == nullptr) return;
    for (const auto& base : record->bases()) mutable_owners(shapes, record_of(base.getType()), prefix, into);
    for (const auto* field : record->fields()) {
        const auto path = join(prefix, field->getName());
        if (field->isMutable() && holds(shapes, field->getType())) into.push_back(path);
        else if (!field->isMutable() && !field->getType()->isReferenceType()) {
            mutable_owners(shapes, record_of(field->getType()), path, into);
        }
    }
}

// `value` `by` pointers further. From an operand's place, a pointer an
// owner holds points into what it owns, so the place stays in its member;
// another may point anywhere. From a local that holds an operand's place,
// back to that place. `owner`: whether the place reached is an owner.
auto deeper(std::optional<reach> value, int by, bool owner = false) -> std::optional<reach> {
    if (!value) return value;
    if (value->depth >= 0 && by > 0) {
        value->borrows = value->borrows || value->borrow();
        value->member = value->managed = false;
        value->known = value->known && value->sealed;
        value->sealed = owner;
    }
    value->depth = std::clamp(value->depth + by, std::min(value->depth, 0), deepest);
    return value;
}

// The place `inner` of a callee's operand, as a place of `outer`, where
// that operand is. `owner`: whether the place reached is an owner. One
// pointer from a place in an owner is one the owner holds, wherever in it.
auto within(std::optional<reach> outer, const place& inner, bool owner = false) -> std::optional<reach> {
    if (!outer) return outer;
    if (outer->capture < 0 && outer->depth <= 0 && outer->path.empty()) outer->capture = inner.capture;
    if (outer->depth >= 0 || outer->depth + inner.depth > 0) {
        if (outer->depth == 0 && !outer->sealed) outer->path = join(outer->path, inner.path);
        outer->known = outer->known && (inner.known || (outer->sealed && outer->depth >= 0 && inner.depth == 1));
    }
    if (inner.depth > 0) {
        outer->sealed = owner;
        outer->member = outer->managed = false;
    }
    else {
        outer->sealed = outer->sealed || owner;
        outer->member = outer->member || !inner.path.empty();
    }
    outer->borrows = outer->borrows || inner.borrows;
    outer->depth = std::clamp(outer->depth + inner.depth, std::min(outer->depth, 0), deepest);
    return outer;
}

// `place` with `value` too: the shallower, in the member both are in.
auto merge(std::optional<place>& into, const place& value) -> void {
    if (!into) {
        into = value;
        return;
    }
    into->depth = std::min(into->depth, value.depth);
    into->known = into->known && value.known;
    into->path = into->known ? common(into->path, value.path) : std::string{};
    into->assumed = into->assumed && value.assumed;
    if (into->capture != value.capture) into->capture = -1;
    into->borrows = into->borrows && value.borrows;
}

// Whether a result of type `type` may refer to an object: a reference, a
// pointer to an object, or a class that refers.
auto refers_to_object(type_shape& shapes, QualType type) -> bool {
    if (type.isNull() || type->isDependentType()) return false;
    if (type->isReferenceType()) return true;
    if (type->isPointerType()) return !type->isFunctionPointerType();
    return type->isRecordType() && shapes.refers(type);
}

// A class marked `gsl::Pointer` none of whose members or bases refers, as
// a cursor that holds an index: what its values refer into is not in them.
auto marked_only(type_shape& shapes, QualType type) -> bool {
    const auto* record = record_of(type);
    if (!record || shapes.attribute(record) != gsl_category::pointer) return false;
    return std::ranges::none_of(record->bases(), [&](const CXXBaseSpecifier& base) { return shapes.refers(base.getType()); }) &&
        std::ranges::none_of(record->fields(), [&](const FieldDecl* field) { return shapes.refers(field->getType()); });
}

// The types of the objects that a value of a type is, has as a part, or
// reaches through its pointers, references and type arguments; `unknown`
// through an incomplete class, a pointer to `void` or a polymorphic class
// whose objects may be parts of a derived one.
struct reached_types final {
    std::set<const Type*> types;
    bool unknown = false;

    auto add(QualType type) -> void {
        if (unknown || type.isNull()) return;
        type = type.getCanonicalType().getUnqualifiedType();
        if (type->isReferenceType() || type->isPointerType()) {
            const auto pointee = type->getPointeeType();
            if (pointee->isVoidType() || type->isDependentType()) unknown = true;
            else if (!pointee->isFunctionType()) add(pointee);
            return;
        }
        if (const auto* array = type->getAsArrayTypeUnsafe()) {
            add(array->getElementType());
            return;
        }
        if (!types.insert(type.getTypePtr()).second) return;
        const auto* record = type->getAsCXXRecordDecl();
        if (!record) return;
        record = record->getDefinition();
        if (!record || (record->isPolymorphic() && !record->hasAttr<FinalAttr>())) {
            unknown = true;
            return;
        }
        for (const auto& base : record->bases()) add(base.getType());
        for (const auto* field : record->fields()) add(field->getType());
        if (const auto* special = dyn_cast<ClassTemplateSpecializationDecl>(record)) {
            for (const auto& argument : special->getTemplateArgs().asArray()) {
                if (argument.getKind() == TemplateArgument::Type) add(argument.getAsType());
            }
        }
    }
};

// A type whose object any byte view may view.
auto bytes(QualType type) -> bool {
    return type->isVoidType() || type->isCharType() || type->isStdByteType();
}

// The types of the objects that a value of type `type` refers to, the
// pointees of it, of its parts or of its type arguments, as a vector's
// elements; `unknown` for a class whose borrows are not in its members, as
// one an attribute or rule marks. `seen`: the classes read.
auto referents(type_shape& shapes, QualType type, reached_types& into, std::set<const Type*>& seen) -> void {
    type = type.getCanonicalType().getUnqualifiedType();
    if (type->isReferenceType() || type->isPointerType()) {
        into.types.insert(type->getPointeeType().getCanonicalType().getUnqualifiedType().getTypePtr());
        return;
    }
    if (const auto* array = type->getAsArrayTypeUnsafe()) return referents(shapes, array->getElementType(), into, seen);
    const auto* record = type->getAsCXXRecordDecl();
    if (!record || !seen.insert(type.getTypePtr()).second) return;
    record = record->getDefinition();
    if (!record || marked_only(shapes, type)) {
        into.unknown = true;
        return;
    }
    for (const auto& base : record->bases()) referents(shapes, base.getType(), into, seen);
    for (const auto* field : record->fields()) referents(shapes, field->getType(), into, seen);
    for (const auto argument : type_shape::type_arguments(type)) referents(shapes, argument, into, seen);
}

auto referents(type_shape& shapes, QualType type) -> reached_types {
    auto result = reached_types{};
    auto seen = std::set<const Type*>{};
    referents(shapes, type, result, seen);
    return result;
}

// Whether an argument of type `type` is, has as a part or reaches an object
// of a type in `referred`, or one whose bytes a type there may view.
auto reaches(const reached_types& referred, QualType type) -> bool {
    if (referred.unknown) return true;
    auto reached = reached_types{};
    reached.add(type);
    if (reached.unknown) return true;
    return std::ranges::any_of(referred.types, [&](const Type* each) {
        if (!bytes(QualType{each, 0})) return reached.types.contains(each);
        return each->isVoidType() || std::ranges::any_of(reached.types, [](const Type* part) {
            return !part->isScalarType() || bytes(QualType{part, 0});
        });
    });
}

// P1179's default output pset: the result of `function` refers into its
// object and into what each parameter binds, points to or refers to that
// is a reference, a pointer to an object or a class that refers, and whose
// type can reach an object of a type the result refers to: has it as a
// part, or as a part of what it points to. `assumed`: for a call that runs
// no body known here.
auto default_returns(type_shape& shapes, const FunctionDecl& function, bool assumed, body_effect& into) -> void {
    const auto result = function.getReturnType();
    into.returns_parameters.resize(function.getNumParams());
    if (!refers_to_object(shapes, result)) return;
    const auto referred = referents(shapes, result);
    const auto add = [&](std::optional<place>& at, std::int32_t operand, std::uint8_t depth) {
        auto value = place{operand, depth, "", false};
        value.assumed = assumed;
        merge(at, value);
    };
    const auto* method = dyn_cast<CXXMethodDecl>(&function);
    if (method && method->isImplicitObjectMemberFunction() && !isa<CXXConstructorDecl>(method)) {
        add(into.returns_object, object_operand, 0);
    }
    for (unsigned index = 0; index < function.getNumParams(); ++index) {
        const auto type = function.getParamDecl(index)->getType();
        const auto operand = static_cast<std::int32_t>(index);
        if (type->isReferenceType() || (type->isPointerType() && !type->isFunctionPointerType())) {
            if (reaches(referred, type)) {
                add(into.returns_parameters[index], operand, type->isPointerType() ? std::uint8_t{1} : std::uint8_t{0});
            }
        }
        else if (type->isRecordType() && shapes.refers(type) && reaches(referred, type)) {
            add(into.returns_parameters[index], operand, 1);
        }
    }
}

// A public member function of an owner, whose body does not show where in the
// object its result refers, refers into what the owner owns, as an element,
// not into the members that hold it. One that returns the class itself is `*this`.
auto refer_to_element(type_shape& shapes, const FunctionDecl& function, body_effect& into) -> void {
    const auto* method = dyn_cast<CXXMethodDecl>(&function);
    auto& at = into.returns_object;
    if (!method || !at || at->known || at->depth > 0 || method->getAccess() != AS_public) return;
    const auto* owner = method->getParent();
    if (shapes.attribute(owner) != gsl_category::owner) return;
    const auto* result = record_of(function.getReturnType().getNonReferenceType());
    if (result && result->getCanonicalDecl() == owner->getCanonicalDecl()) return;
    at = place{object_operand, 1};
}

// What the borrow markings of `function`, by a rule or attribute, say in place
// of what its body does: which borrows a call invalidates, what its result
// refers into and that it stores none.
auto apply_marks(type_shape& shapes, const FunctionDecl& function, body_effect& into) -> void {
    const auto marks = shapes.marks(&function);
    const auto* method = dyn_cast<CXXMethodDecl>(&function);
    const auto object = method && method->isImplicitObjectMemberFunction();
    if (marks.stores_nothing) {
        into.stores.clear();
        into.stores_known = true;
    }
    if (marks.stores_global && object) {
        into.stores.push_back({place{global_operand, 0}, place{.operand = object_operand, .depth = 1, .borrows = true}});
    }
    if (marks.effect != borrow_effect::unset) {
        if (!into.known) into.stores_known = marks.stores_nothing;
        into.known = true;
        into.changes.clear();
        const auto all = marks.effect == borrow_effect::invalidates;
        const auto add = [&](std::int32_t operand) {
            into.changes.push_back({operand, 0, "", true, true, false, marks.effect != borrow_effect::keeps_handles,
                                    marks.effect == borrow_effect::keeps_addresses});
        };
        if (object && marks.effect != borrow_effect::lifetime_const && (all || !method->isConst())) add(object_operand);
        for (unsigned index = 0; index < function.getNumParams(); ++index) {
            const auto type = function.getParamDecl(index)->getType();
            if (marks.effect != borrow_effect::lifetime_const && type->isReferenceType() &&
                (all || !type->getPointeeType().isConstQualified()) && owner_type(shapes, type->getPointeeType())) {
                add(static_cast<std::int32_t>(index));
            }
        }
    }
    const auto of_object = object && (marks.this_bound || (marks.result != borrow_result::unset &&
                                                           marks.result != borrow_result::nothing));
    if (isa<CXXConstructorDecl>(function) ||
        (marks.result != borrow_result::nothing && !of_object && marks.bound.empty())) {
        return;
    }
    // Where in an operand the result refers is the body's, when it says so.
    const auto object_place = std::exchange(into.returns_object, std::nullopt);
    const auto places = std::exchange(into.returns_parameters, {});
    into.returns_parameters.resize(function.getNumParams());
    if (marks.result == borrow_result::nothing) return;
    const auto marked = [](const std::optional<place>& body, std::int32_t operand, std::uint8_t depth) {
        auto result = body.value_or(place{operand, depth, "", false});
        result.assumed = false;
        return result;
    };
    if (of_object) into.returns_object = marked(object_place, object_operand, 0);
    for (const auto index : marks.bound) {
        if (index >= function.getNumParams()) continue;
        const auto reference = function.getParamDecl(static_cast<unsigned>(index))->getType()->isReferenceType();
        into.returns_parameters[index] = marked(index < places.size() ? places[index] : std::nullopt,
                                                static_cast<std::int32_t>(index), reference ? std::uint8_t{0} : std::uint8_t{1});
    }
}

// What a call of `function`, which runs no body known here, may store
// (assumed): a borrow of what each argument of a reference, pointer or
// referring class parameter binds or refers to, into what each other
// argument it may change, a non-const lvalue reference or pointer to a type
// that refers, or its non-const object of such a class holds, when the
// first's type can reach an object the second may refer to. None for a
// constructor, whose object `held_by` assumes, or a function marked
// `cpp2::stores("none")` or with parameters marked
// `clang::lifetime_capture_by`, whose markings say what it stores.
auto assumed_stores(type_shape& shapes, const FunctionDecl& function, body_effect& into) -> void {
    if (isa<CXXConstructorDecl>(function)) return;
    const auto marks = shapes.marks(&function);
    if (marks.stores_nothing || marks.stores_global || marks.captures || !marks.captured.empty() ||
        std::ranges::any_of(function.parameters(), [](const ParmVarDecl* parameter) {
            const auto* capture = parameter->getAttr<LifetimeCaptureByAttr>();
            return capture != nullptr && !capture->isImplicit();
        })) {
        return;
    }
    // Each place a borrow may be stored into, with the types of what it may refer to.
    auto targets = std::vector<std::pair<place, reached_types>>{};
    const auto target = [&](std::int32_t operand, std::uint8_t depth, QualType type) {
        if (type.isConstQualified() || !shapes.refers(type)) return;
        auto reached = reached_types{};
        reached.add(type);
        targets.emplace_back(place{operand, depth, "", false}, std::move(reached));
    };
    const auto* method = dyn_cast<CXXMethodDecl>(&function);
    if (method && method->isImplicitObjectMemberFunction() && !method->isConst()) {
        target(object_operand, 0, QualType{method->getParent()->getTypeForDecl(), 0});
    }
    for (unsigned index = 0; index < function.getNumParams(); ++index) {
        const auto type = function.getParamDecl(index)->getType();
        if (type->isLValueReferenceType() || (type->isPointerType() && !type->isFunctionPointerType())) {
            target(static_cast<std::int32_t>(index), type->isPointerType() ? 1 : 0, type->getPointeeType());
        }
    }
    for (unsigned index = 0; index < function.getNumParams() && !targets.empty(); ++index) {
        const auto type = function.getParamDecl(index)->getType();
        const auto operand = static_cast<std::int32_t>(index);
        auto depths = std::vector<std::uint8_t>{};
        auto pointee = type;
        if (type->isReferenceType() || (type->isPointerType() && !type->isFunctionPointerType())) {
            depths.push_back(type->isPointerType() ? 1 : 0);
            pointee = type->getPointeeType();
        }
        if (pointee->isRecordType() && shapes.refers(pointee)) depths.push_back(depths.empty() ? 1 : depths.back() + 1);
        if (depths.empty()) continue;
        auto reached = reached_types{};
        reached.add(type);
        for (const auto& [at, kinds] : targets) {
            if (at.operand == operand) continue;
            const auto reaches = reached.unknown || kinds.unknown ||
                std::ranges::any_of(reached.types, [&](const Type* each) { return kinds.types.contains(each); });
            if (!reaches) continue;
            for (const auto depth : depths) {
                auto from = place{operand, depth, "", false};
                from.assumed = true;
                into.stores.push_back({at, from});
            }
        }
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
        // A scalar initialized from a braced value, `p{x}`.
        if (const auto* list = dyn_cast<InitListExpr>(node); list && list->getNumInits() == 1 && list->getType()->isScalarType()) {
            node = list->getInit(0);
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

// A member initializer's value, the class's default one for a member it does not initialize.
auto initial(const CXXCtorInitializer& init) -> const Expr* {
    const auto* value = init.getInit();
    if (const auto* fallback = dyn_cast_or_null<CXXDefaultInitExpr>(value)) value = fallback->getExpr();
    return value;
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

// `nullptr`, `0` or a value-initialized pointer.
auto null_pointer(const Expr* value) -> bool {
    const auto* cast = dyn_cast<CastExpr>(designated(value));
    return (cast && cast->getCastKind() == CK_NullToPointer) || isa<CXXScalarValueInitExpr>(designated(value)) ||
        isa<ImplicitValueInitExpr>(designated(value));
}

class body_reader final : public RecursiveASTVisitor<body_reader> {
public:
    body_reader(body_summaries& summaries, const FunctionDecl& function, body_effect& result)
        : summaries_{summaries}, function_{function}, result_{result} {
        const auto* method = dyn_cast<CXXMethodDecl>(&function);
        if (method && method->getParent()->isLambda()) method->getParent()->getCaptureFields(captures_, captured_this_);
    }

    // The bodies of defaulted functions, as a defaulted `operator=`.
    [[nodiscard]] auto shouldVisitImplicitCode() const -> bool { return true; }

    // A generic lambda runs its call operator's specializations, not its
    // dependent pattern.
    auto TraverseLambdaExpr(LambdaExpr* lambda) -> bool {
        ++lambdas_;
        auto result = true;
        if (const auto* generic = lambda->getCallOperator()->getDescribedFunctionTemplate()) {
            for (auto* init : lambda->capture_inits()) {
                if (init != nullptr && !TraverseStmt(init)) result = false;
            }
            for (const auto* specialization : generic->specializations()) {
                if (specialization->hasBody() && !TraverseStmt(specialization->getBody())) result = false;
            }
        }
        else result = RecursiveASTVisitor::TraverseLambdaExpr(lambda);
        --lambdas_;
        return result;
    }

    // Types, as a function's with its `noexcept`, and unevaluated operands run nothing.
    template<class... Rest>
    auto TraverseTypeLoc(TypeLoc, Rest...) -> bool { return true; }

    // What a branch, loop body or handler does may not follow the stores made
    // before it, and nothing follows those made before a `return`.
    auto TraverseStmt(Stmt* node) -> bool {
        if (isa_and_nonnull<UnaryExprOrTypeTraitExpr, CXXNoexceptExpr, RequiresExpr>(node)) return true;
        if (const auto* type = dyn_cast_or_null<CXXTypeidExpr>(node); type && !type->isPotentiallyEvaluated()) return true;
        const auto outer = branch_;
        if (branches_.contains(node)) branch_ = result_.stores.size();
        const auto result = RecursiveASTVisitor::TraverseStmt(node);
        branch_ = outer;
        if (isa_and_nonnull<ReturnStmt>(node)) returned_ = result_.stores.size();
        return result;
    }
    auto VisitIfStmt(IfStmt* node) -> bool { return branches({node->getThen(), node->getElse()}); }
    auto VisitConditionalOperator(ConditionalOperator* node) -> bool { return branches({node->getLHS(), node->getRHS()}); }
    auto VisitSwitchCase(SwitchCase* node) -> bool { return branches({node->getSubStmt()}); }
    auto VisitWhileStmt(WhileStmt* node) -> bool { return branches({node->getBody()}); }
    auto VisitForStmt(ForStmt* node) -> bool { return branches({node->getBody(), node->getInc()}); }
    auto VisitCXXForRangeStmt(CXXForRangeStmt* node) -> bool { return branches({node->getBody()}); }
    auto VisitCXXCatchStmt(CXXCatchStmt* node) -> bool { return branches({node->getHandlerBlock()}); }

    // A member's or base's initializer: a borrow it stores, and the part a constructor call constructs.
    auto TraverseConstructorInitializer(CXXCtorInitializer* init) -> bool {
        if (const auto* value = initial(*init)) {
            auto part = std::optional{this_reach()};
            if (const auto* member = init->getAnyMember()) {
                part = field_of(part, *member);
                const auto type = member->getType();
                if (type->isReferenceType()) keep(part, operand_of(value), *value);
                else if (type->isPointerType()) keep(part, pointee_operand(value), *value);
            }
            else if (const auto* base = init->getBaseClass()) {
                part->sealed = part->sealed || owner_class(QualType{base, 0});
            }
            if (const auto* construct = dyn_cast<CXXConstructExpr>(designated(value))) constructed_[construct] = part;
            else if (const auto* call = holder_of(value)) keep_referred(part, *call);
        }
        return RecursiveASTVisitor::TraverseConstructorInitializer(init);
    }

    // An inherited constructor passes its parameters to its base's.
    auto VisitCXXInheritedCtorInitExpr(CXXInheritedCtorInitExpr* node) -> bool {
        const auto& effect = summaries_.of(node->getConstructor());
        auto object = this_reach();
        object.sealed = object.sealed || owner_class(node->getType());
        const auto here = [&](const place& value) -> std::optional<reach> {
            if (value.operand == object_operand) return within(object, value);
            return reach{.operand = value.operand, .depth = value.depth, .path = value.path, .known = value.known,
                         .capture = value.capture, .borrows = value.borrows};
        };
        for (const auto& changed : effect.changes) {
            if (changed.operand >= 0) {
                change(here(changed), changed.owns, changed.assumed, changed.ends, changed.positions);
            }
        }
        for (const auto& [into, from] : effect.stores) store(here(into), here(from), from.assumed);
        given(object, effect);
        return true;
    }

    auto VisitBinaryOperator(BinaryOperator* node) -> bool {
        if (node->isLogicalOp()) branches({node->getRHS()});
        if (!node->isAssignmentOp()) return true;
        // Pointer arithmetic, `p += n`, stays in what `p` points into.
        if (!node->getLHS()->getType()->isPointerType() || node->getOpcode() == BO_Assign) {
            reassign(node->getLHS(), node->getOpcode() == BO_Assign ? node->getRHS() : nullptr);
        }
        const auto target = operand_of(node->getLHS());
        change(target, holds_owner(node->getLHS()->getType()), false, false);
        if (node->getOpcode() == BO_Assign) {
            for (const auto& each : operands(target)) taken(place_of(each), true);
        }
        if (node->getOpcode() == BO_Assign && node->getLHS()->getType()->isPointerType()) {
            keep(target, pointee_operand(node->getRHS()), *node->getRHS());
        }
        return true;
    }

    auto VisitImplicitCastExpr(ImplicitCastExpr* node) -> bool {
        if (holds_borrows_ && node->getCastKind() == CK_LValueToRValue) read_past(operand_of(node->getSubExpr()));
        return true;
    }

    auto VisitUnaryOperator(UnaryOperator* node) -> bool {
        if (node->isIncrementDecrementOp()) {
            change(operand_of(node->getSubExpr()), holds_owner(node->getSubExpr()->getType()), false, false);
        }
        return true;
    }

    // Placement new initializes the object its address points to: a pointer
    // value stores a borrow there, as an assignment does, and a constructor
    // constructs that object.
    auto VisitCXXNewExpr(CXXNewExpr* node) -> bool {
        const auto* value = node->getInitializer();
        if (node->isArray() || value == nullptr || node->getNumPlacementArgs() != 1 || node->getOperatorNew() == nullptr ||
            !node->getOperatorNew()->isReservedGlobalPlacementOperator()) {
            return true;
        }
        const auto target = pointee_operand(node->getPlacementArg(0));
        if (node->getAllocatedType()->isPointerType()) keep(target, pointee_operand(value), *value);
        else if (const auto* construct = dyn_cast<CXXConstructExpr>(designated(value))) constructed_[construct] = target;
        else if (const auto* call = holder_of(value)) keep_referred(target, *call);
        return true;
    }

    auto VisitCXXDeleteExpr(CXXDeleteExpr* node) -> bool {
        end(pointee_operand(node->getArgument()));
        return true;
    }

    auto VisitCallExpr(CallExpr* call) -> bool {
        const auto* callee = call->getDirectCallee();
        const auto* method = dyn_cast_or_null<CXXMethodDecl>(callee);
        if (const auto* assigned = dyn_cast<CXXOperatorCallExpr>(call);
            assigned && assigned->isAssignmentOp() && assigned->getNumArgs() > 0) {
            reassign(assigned->getArg(0), assigned->getOperator() == OO_Equal && assigned->getNumArgs() == 2
                                              ? assigned->getArg(1) : nullptr);
        }
        const auto operands = operands_of(*call);
        if (operands.object && isa_and_nonnull<CXXDestructorDecl>(method)) end(operands.object);
        else if (operands.object && method && method->isImplicitObjectMemberFunction()) {
            const auto* object = isa<CXXMemberCallExpr>(call) ? cast<CXXMemberCallExpr>(call)->getImplicitObjectArgument()
                                                               : call->getArg(0);
            const auto dispatched = !operands.qualified && dispatches(*method, object);
            const auto& effect = dispatched ? summaries_.without_body(method) : summaries_.of(method);
            if (!effect.known) change(operands.object, true, true);
            for (const auto& changed : effect.changes) {
                if (changed.operand == object_operand && changes_structure(changed, method->getParent())) {
                    change(within(operands.object, changed), changed.owns, changed.assumed, changed.ends, changed.positions,
                           takes(effect));
                }
            }
            given(operands.object, effect);
            read_by(operands.object, effect, object_operand);
        }
        if (callee == nullptr) indirect(*call, operands);
        else pass(callee, operands);
        return true;
    }

    auto VisitCXXConstructExpr(CXXConstructExpr* node) -> bool {
        const auto found = constructed_.find(node);
        const auto object = found != constructed_.end() ? found->second : std::nullopt;
        pass(node->getConstructor(), {object, {node->arg_begin(), node->arg_end()}, false});
        if (object) given(object, summaries_.of(node->getConstructor()));
        return true;
    }

    auto VisitReturnStmt(ReturnStmt* node) -> bool {
        if (lambdas_ == 0 && node->getRetValue()) returned_values_.push_back(node->getRetValue());
        return true;
    }

    // A defaulted copy of a union, which has no initializers, holds what the union it copies does.
    auto copy_union() -> void {
        const auto* method = dyn_cast<CXXMethodDecl>(&function_);
        if (!method || !method->isDefaulted() || !method->getParent()->isUnion()) return;
        const auto* constructor = dyn_cast<CXXConstructorDecl>(method);
        if (constructor ? !constructor->isCopyOrMoveConstructor()
                        : !method->isCopyAssignmentOperator() && !method->isMoveAssignmentOperator()) {
            return;
        }
        if (!summaries_.shapes().refers(QualType{method->getParent()->getTypeForDecl(), 0}, true)) return;
        store(this_reach(), borrowed_by(0));
    }

    // An owner, or a class that erases the type of what it holds, as
    // `std::function`, copied or moved from another, or a handle from one of its
    // template, as a `std::shared_ptr` to a base, keeps what that one's
    // borrows refer into: it takes, shares or copies what that one owns.
    auto copy_owner() -> void {
        const auto* method = dyn_cast<CXXMethodDecl>(&function_);
        if (!method || method->getNumParams() == 0 ||
            !(isa<CXXConstructorDecl>(method) || method->getOverloadedOperator() == OO_Equal)) {
            return;
        }
        const auto* made = method->getParent();
        const auto* from = record_of(method->getParamDecl(0)->getType());
        if (!from || !method->getParamDecl(0)->getType()->isReferenceType()) return;
        const auto same = made->getCanonicalDecl() == from->getCanonicalDecl();
        const auto* made_from = dyn_cast<ClassTemplateSpecializationDecl>(made);
        const auto* other_from = dyn_cast<ClassTemplateSpecializationDecl>(from);
        if (!same && !(made_from && other_from && summaries_.shapes().handle(made) && made_from->getSpecializedTemplate()->getCanonicalDecl() ==
                                                      other_from->getSpecializedTemplate()->getCanonicalDecl())) {
            return;
        }
        auto& shapes = summaries_.shapes();
        if (shapes.attribute(made) != gsl_category::owner && !manages(made) && !shapes.marks(made).erases) return;
        std::erase_if(result_.stores, [](const body_effect::store& value) { return value.from.operand == 0; });
        result_.stores_known = true;
        if (shapes.refers(QualType{made->getTypeForDecl(), 0}, true)) store(this_reach(), borrowed_by(0));
    }

    // What the result refers into, once the body is read: what each
    // returned value's reference binds, pointer points to or borrows refer
    // to among the operands' places. A value these rules do not follow
    // refers into what the default does (`default_returns`), assumed when
    // a call that runs no body known here made it.
    auto finish() -> void {
        const auto type = function_.getReturnType();
        // A class that erases the type of what it holds, as `std::any`, refers as the value it holds does.
        if (!refers_to_object(summaries_.shapes(), type) &&
            !(type->isRecordType() && summaries_.shapes().refers(type, true))) {
            return;
        }
        auto lost = lost_value{};
        auto* outer = std::exchange(lost_, &lost);
        for (const auto* value : returned_values_) {
            for (const auto& each : resolved(value)) {
                if (each.depth < 0 || each.operand == global_operand) continue;
                auto found = place_of(each);
                found.assumed = each.assumed;
                merge(each.operand == object_operand ? result_.returns_object
                                                     : result_.returns_parameters[static_cast<std::size_t>(each.operand)],
                      found);
            }
        }
        lost_ = outer;
        if (lost.any) default_returns(summaries_.shapes(), function_, lost.assumed, result_);
    }

private:
    // A call's object, its operand when it is one, and its arguments.
    struct call_operands final {
        std::optional<reach> object;
        std::vector<const Expr*> arguments;
        // A member call qualified with its class, which runs no override.
        bool qualified = false;
    };

    // The object of a member function: an owner's members are one place.
    [[nodiscard]] auto this_reach() const -> reach {
        const auto* method = dyn_cast<CXXMethodDecl>(&function_);
        return {object_operand, 0, "", true, method && owner_class(method->getThisType()->getPointeeType())};
    }

    // The member of a lambda's object that holds what `name` captures, or null.
    [[nodiscard]] auto captured(const DeclRefExpr& name) const -> const FieldDecl* {
        const auto* variable = dyn_cast<ValueDecl>(name.getDecl());
        const auto found = captures_.find(variable);
        return found != captures_.end() ? found->second : nullptr;
    }

    // `field` of the object at `object`.
    auto field_of(std::optional<reach> object, const FieldDecl& field) -> std::optional<reach> {
        if (!object) return object;
        const auto* parent = dyn_cast<CXXRecordDecl>(field.getParent());
        if (parent && parent->isLambda() && object->depth == 0) object->capture = static_cast<int>(field.getFieldIndex());
        if (object->depth == 0 && !object->sealed) object->path = join(object->path, field.getName());
        object->member = true;
        object->managed = object->managed || manages(parent);
        object->sealed = object->sealed || (!field.getType()->isReferenceType() && owner_class(field.getType()));
        return object;
    }

    // What the pointer or reference member `field` of the object at `holder`
    // refers to, one pointer further.
    auto follow(std::optional<reach> holder, const FieldDecl& field) -> std::optional<reach> {
        return deeper(field_of(holder, field), 1, owner_class(field.getType()->getPointeeType()));
    }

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

    // `inner`, a place of an operand of type `type` that is at `outer`: in an
    // owner, a pointer that a part holds is the owner's.
    auto seen(const reach& outer, place inner, QualType type) -> place {
        if (!owner_class(type) && !manages(record_of(type)) && (outer.sealed || outer.managed)) inner.borrows = false;
        return inner;
    }

    // The place `inner` of the object at `object` that `callee`, a member function, is called on.
    auto of_object(const std::optional<reach>& object, const place& inner, const FunctionDecl& callee, bool owner)
        -> std::optional<reach> {
        const auto* method = dyn_cast<CXXMethodDecl>(&callee);
        if (!object || !method) return within(object, inner, owner);
        return within(object, seen(*object, inner, QualType{method->getParent()->getTypeForDecl(), 0}), owner);
    }

    // The place in this body of a callee's operand's place.
    auto mapped(const place& value, const FunctionDecl& callee, const call_operands& operands, bool owner = false)
        -> std::optional<reach> {
        if (value.operand == object_operand) return of_object(operands.object, value, callee, owner);
        if (value.operand == global_operand) return reach{global_operand, value.depth, value.path, value.known};
        const auto index = static_cast<std::size_t>(value.operand);
        if (index >= operands.arguments.size() || index >= callee.getNumParams()) return std::nullopt;
        const auto type = callee.getParamDecl(static_cast<unsigned>(index))->getType();
        const auto* argument = operands.arguments[index];
        if (type->isReferenceType()) {
            if (auto found = operand_of(argument)) {
                // The parameter binds a pointer.
                if (value.depth > 0 && type->getPointeeType()->isPointerType()) found->borrows = found->borrows || found->borrow();
                return within(found, seen(*found, value, type), owner);
            }
            // A parameter of this function that is a class taken by value refers to what its argument does.
            if (const auto* parameter = value.depth > 0 ? by_value(argument) : nullptr) {
                auto inner = value;
                --inner.depth;
                return within(original(*parameter), inner, owner);
            }
            // A reference to a pointer that is no operand's place, as a
            // pointer parameter: past it is what it points to.
            if (value.depth == 0 || !argument->getType()->isPointerType()) return std::nullopt;
        }
        else if (!type->isPointerType()) {
            // A class taken by value refers to what its argument, which makes it, does.
            const auto* made = value.depth > 0 ? holder_of(argument) : nullptr;
            return within(holder_reach(made), value, owner);
        }
        // A pointer parameter's object is at depth 1; at 0, only a change by
        // ending its object's lifetime is recorded.
        const auto pointee = pointee_operand(argument);
        if (value.depth == 0) return deeper(pointee, -1);
        auto inner = value;
        --inner.depth;
        return within(pointee, inner, owner);
    }

    // The parameter of this function that `node` names, a class that refers
    // taken by value, which this body does not make refer elsewhere, or null.
    [[nodiscard]] auto by_value(const Expr* node) const -> const ParmVarDecl* {
        while (const auto* operand = idioms::last_use_operand(node)) node = operand;
        const auto* name = dyn_cast<DeclRefExpr>(designated(node));
        const auto* parameter = name ? dyn_cast<ParmVarDecl>(name->getDecl()) : nullptr;
        return parameter && parameter->getDeclContext() == &function_ && parameter->getType()->isRecordType() &&
                !reassigned_.contains(parameter) && summaries_.shapes().refers(parameter->getType())
            ? parameter : nullptr;
    }

    // Whether `changed`, of an operand of class `type`, may be a change of
    // the structure of what it refers to: a lambda's body that writes an
    // object that owns nothing writes one variable, which its effect does not
    // name among those it captures.
    [[nodiscard]] static auto changes_structure(const place& changed, const CXXRecordDecl* type) -> bool {
        return changed.owns || type == nullptr || !type->isLambda();
    }

    // The structure of the object at `found` may change; `owns`: whether
    // that object may own anything, as the owner a place in one is does;
    // `assumed`: whether a call that runs no body known here is assumed to
    // change it; `ends`: whether the change may end the lifetime of what it
    // owns, rather than only move it or point elsewhere; `positions`: whether
    // it keeps the addresses of what it owns; `takes`: whether it may take
    // away what is stored there, as one that ends lifetimes may.
    auto change(const std::optional<reach>& found, bool owns = true, bool assumed = false, bool ends = true,
                bool positions = false, bool takes = false) -> void {
        for (const auto& each : operands(found)) {
            if (each.depth >= 0 && (ends || (takes && each.operand != object_operand))) taken(place_of(each), false);
            if (each.depth < 0 || each.operand == global_operand) continue;
            auto value = place_of(each);
            value.borrows = false;
            value.owns = owns || each.sealed;
            value.assumed = assumed || each.assumed;
            value.ends = ends;
            value.positions = positions;
            const auto same = std::ranges::find_if(result_.changes, [&](place other) {
                other.assumed = value.assumed;
                other.ends = ends;
                other.positions = positions;
                return other == value;
            });
            if (same == result_.changes.end()) result_.changes.push_back(std::move(value));
            else {
                same->assumed = same->assumed && value.assumed;
                same->ends = same->ends || ends;
                same->positions = same->positions && positions;
            }
        }
    }

    // The object at `found` is read, past a borrow of an operand's when it is there.
    auto read_past(const std::optional<reach>& found) -> void {
        for (const auto& each : operands(found)) {
            if (each.depth <= 0 || !each.borrows || each.operand == global_operand) continue;
            const auto read = std::pair{each.operand, static_cast<std::uint8_t>(each.depth)};
            if (std::ranges::find(result_.reads, read) == result_.reads.end()) result_.reads.push_back(read);
        }
    }

    // The object at `found` is the operand `index` of a callee whose body has
    // `effect`, which may read past the borrows it holds.
    auto read_by(const std::optional<reach>& found, const body_effect& effect, std::int32_t index) -> void {
        if (!holds_borrows_ || !found) return;
        read_past(found);
        for (const auto& [operand, depth] : effect.reads) {
            if (operand == index) read_past(within(found, place{.depth = depth, .known = false, .borrows = true}));
        }
    }

    // The lifetime of the object at `found` ends, which changes what holds
    // it; an operand's own ending counts as a change to it. Ending an object
    // that this body has moved from, as relocating it does, ends nothing it
    // owned.
    auto end(const std::optional<reach>& found) -> void { change(deeper(found, -1), true, false, !moved(found)); }

    // Whether this body has moved from each object at `found`: given it as an
    // xvalue to an rvalue reference parameter, as `T(std::move(x))`.
    [[nodiscard]] auto moved(const std::optional<reach>& found) -> bool {
        const auto each = operands(found);
        return !each.empty() && std::ranges::all_of(each, [&](const reach& value) {
            return std::ranges::any_of(moved_, [&](const place& other) { return other == place_of(value); });
        });
    }

    auto branches(std::initializer_list<const Stmt*> nodes) -> bool {
        branches_.insert(nodes);
        return true;
    }

    // Whether a change by a call with `effect`, which stores nothing, as `pop_back()` or `clear()`, may take away
    // what was stored in a parameter's or namespace-scope object's place.
    static auto takes(const body_effect& effect) -> bool { return effect.known && effect.stores.empty(); }

    // Removes the stores that a change at `at` follows and may take away: an
    // assignment of the place stored into, `whole`, or a change that may end
    // the lifetime of what it owns, as `pop_back()` does. A store made later
    // in the body stays.
    auto taken(const place& at, bool whole) -> void {
        if (at.operand == global_operand) clears(global_name(at.path));
        const auto within = [](const std::string& inner, const std::string& outer) {
            return outer.empty() || inner == outer || inner.starts_with(outer + ".");
        };
        const auto first = result_.stores.begin() + static_cast<std::ptrdiff_t>(std::max(branch_, returned_));
        result_.stores.erase(std::remove_if(first, result_.stores.end(), [&](const body_effect::store& value) {
            const auto& into = value.into;
            return into.operand == at.operand &&
                (!at.known || !into.known || within(into.path, at.path) || within(at.path, into.path)) &&
                (whole ? into.depth == at.depth : into.depth > at.depth);
        }), result_.stores.end());
    }

    auto store(const std::optional<reach>& into, const std::optional<reach>& from, bool assumed = false) -> void {
        // A pointer to an object made here, as by `new T(x)`: that object holds what it does one pointer further.
        if (from && from->holder && from->depth < 0) {
            const auto step = chain<const Expr*>::step{holders_followed_, from->holder};
            if (!step.entered()) return;
            for (const auto& [depth, held] : held(*from->holder, assumed)) store(deeper(into, depth + 1), held, assumed);
            return;
        }
        const auto sources = operands(from);
        for (const auto& target : operands(into)) {
            for (const auto& source : sources) {
                if (target.depth < 0 || source.depth < 0 || target.operand == source.operand ||
                    source.operand == global_operand) {
                    continue;
                }
                auto value = body_effect::store{place_of(target), place_of(source)};
                value.from.assumed = assumed || source.assumed;
                const auto same = [&](const body_effect::store& other) { return other.into == value.into && other.from == value.from; };
                if (std::ranges::none_of(result_.stores, same)) result_.stores.push_back(std::move(value));
            }
        }
    }

    // A pointer that `value` designates or points to, from `from`, stored into `into`.
    auto keep(const std::optional<reach>& into, const std::optional<reach>& from, const Expr& value) -> void {
        if (from) store(into, from);
        else if (!(value.getType()->isPointerType() ? points_to_nothing(&value) : is_nothing(&value))) unknown_store(into);
    }

    // What the class value that `call` returns refers to, stored into `into`.
    auto keep_referred(const std::optional<reach>& into, const Expr& call) -> void {
        auto lost = lost_value{};
        auto* outer = std::exchange(lost_, &lost);
        for (const auto& each : referred(&call)) store(into, each);
        lost_ = outer;
        if (lost.any) unknown_store(into);
    }

    // What the object's own pointer and reference members hold, outside an
    // owner, may be other than its stores say.
    auto unknown_store(const std::optional<reach>& into) -> void {
        for (const auto& each : operands(into)) {
            if (each.operand == object_operand && each.depth == 0 && !each.sealed) result_.stores_known = false;
        }
    }

    // `part` given to a callee whose `effect` may store what its stores do not say.
    auto given(const std::optional<reach>& part, const body_effect& effect) -> void {
        if (!effect.known || !effect.stores_known) unknown_store(part);
    }

    // A call through a pointer, which runs no body known here: it changes
    // what its prototype takes by non-const reference or pointer, and any
    // argument without one.
    auto indirect(const CallExpr& call, const call_operands& operands) -> void {
        const auto* prototype = call.getCallee()->getType()->getPointeeOrArrayElementType()->getAs<FunctionProtoType>();
        if (prototype == nullptr) prototype = call.getCallee()->getType()->getAs<FunctionProtoType>();
        for (std::size_t index = 0; index < operands.arguments.size(); ++index) {
            if (prototype != nullptr && index < prototype->getNumParams() &&
                !writable(prototype->getParamType(static_cast<unsigned>(index)))) {
                continue;
            }
            reassign(operands.arguments[index]);
            change(operand_of(operands.arguments[index]), true, true);
            unknown_store(operand_of(operands.arguments[index]));
        }
    }

    // Each argument passed to a parameter that may change it, and the borrows the callee stores.
    auto pass(const FunctionDecl* callee, const call_operands& operands) -> void {
        const auto& effect = summaries_.of(callee);
        for (const auto& name : effect.clears) {
            for (const auto whole : {true, false}) taken(place{global_operand, 0, name}, whole);
        }
        // A deallocation function frees storage; it runs no destructor.
        const auto deallocates = callee->isReplaceableGlobalAllocationFunction() &&
            (callee->getOverloadedOperator() == OO_Delete || callee->getOverloadedOperator() == OO_Array_Delete);
        result_.may_clear_any = result_.may_clear_any || (!effect.known && !deallocates) || effect.may_clear_any;
        for (std::size_t index = 0; index < operands.arguments.size() && index < callee->getNumParams(); ++index) {
            const auto type = callee->getParamDecl(static_cast<unsigned>(index))->getType();
            const auto* argument = operands.arguments[index];
            const auto changed = !effect.known || std::ranges::any_of(effect.changes, [&](const body_effect::place& each) {
                return each.operand == static_cast<std::int32_t>(index) && each.depth == 0;
            });
            if (type->isLValueReferenceType() && !type->getPointeeType().isConstQualified() && changed) reassign(argument);
            if (type->isRValueReferenceType() && argument->isXValue() && argument->getType()->isRecordType()) {
                for (const auto& each : this->operands(operand_of(argument))) moved_.push_back(place_of(each));
            }
            if (type->isReferenceType() && holds_borrows_) read_by(operand_of(argument), effect, static_cast<std::int32_t>(index));
            if (!effect.known) {
                // Unknown: what a reference binds changes, or what a pointer points to ends.
                if (!writable(type)) continue;
                const auto operand = static_cast<std::int32_t>(index);
                change(mapped({operand, 0, "", true}, *callee, operands), true, true, !deallocates);
                unknown_store(mapped({operand, static_cast<std::uint8_t>(type->isPointerType() ? 1 : 0), "", true},
                                     *callee, operands));
                continue;
            }
            for (const auto& changed : effect.changes) {
                if (changed.operand != static_cast<std::int32_t>(index) || !changes_structure(changed, record_of(type))) continue;
                // At depth 0 of a pointer parameter, the end of what it points to.
                const auto relocated = changed.depth == 0 && type->isPointerType() && moved(pointee_operand(argument));
                change(mapped(changed, *callee, operands), changed.owns, changed.assumed, changed.ends && !relocated,
                       changed.positions, takes(effect));
            }
        }
        // A borrow of what is not an operand here, as a by-value argument, is not one the effect can say.
        for (const auto& [into, from] : effect.stores) {
            const auto target = mapped(into, *callee, operands);
            if (const auto source = mapped(from, *callee, operands)) store(target, source, from.assumed);
            else unknown_store(target);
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
        const auto type = call.getType();
        const auto owner = owner_class(type->isPointerType() ? type->getPointeeType() : type);
        const auto assumed = [](std::optional<reach> found, const place& value) {
            if (found) found->assumed = found->assumed || value.assumed;
            return found;
        };
        if (summary.returns_object) {
            if (const auto found = within(operands.object, *summary.returns_object, owner)) {
                return assumed(found, *summary.returns_object);
            }
        }
        for (const auto& value : summary.returns_parameters) {
            if (!value) continue;
            if (const auto found = mapped(*value, *callee, operands, owner)) return assumed(found, *value);
        }
        return std::nullopt;
    }

    // What the local that `construct` initializes holds: what its
    // constructor stores from its arguments into the object, or when that is
    // not known, each argument with a place here that it may keep
    // (`assumed`, `may_keep`).
    auto held_by(const CXXConstructExpr& construct, bool& assumed) -> std::vector<body_effect::store> {
        const auto* constructor = construct.getConstructor();
        if (auto held = held_arguments(summaries_.of(constructor))) return *held;
        assumed = true;
        // A local constructed from itself, `T x(x)`, holds nothing of itself.
        if (!holding_.insert(&construct).second) return {};
        auto result = std::vector<body_effect::store>{};
        const auto operands = call_operands{std::nullopt, {construct.arg_begin(), construct.arg_end()}, false};
        for (auto index = 0u; index < construct.getNumArgs() && index < constructor->getNumParams(); ++index) {
            const auto type = constructor->getParamDecl(index)->getType();
            const auto from = place{static_cast<std::int32_t>(index), type->isPointerType() ? std::uint8_t{1} : std::uint8_t{0}};
            if (may_keep(summaries_.shapes(), *constructor, index) && mapped(from, *constructor, operands)) {
                result.push_back({place{}, from});
            }
        }
        holding_.erase(&construct);
        return result;
    }

    // What the object that `made` makes holds: for a constructor call, the
    // places of its arguments that its body stores pointers to (`held_by`),
    // each with the depth in the object of the pointer that holds it; for a
    // call whose result is a class that refers, the places it refers to
    // (`returned_all`), at depth 0; for a lambda, only in the capture `capture`
    // unless that is -1.
    auto held(const Expr& made, bool& assumed, int capture = -1) -> std::vector<std::pair<int, std::optional<reach>>> {
        auto result = std::vector<std::pair<int, std::optional<reach>>>{};
        if (const auto* construct = dyn_cast<CXXConstructExpr>(&made)) {
            const auto arguments = call_operands{std::nullopt, {construct->arg_begin(), construct->arg_end()}, false};
            for (const auto& [into, from] : held_by(*construct, assumed)) {
                result.emplace_back(into.depth, mapped(from, *construct->getConstructor(), arguments));
            }
            return result;
        }
        if (const auto* lambda = dyn_cast<LambdaExpr>(&made)) {
            for (auto& each : captures_of(*lambda, capture)) result.emplace_back(0, std::move(each));
            return result;
        }
        if (isa<InitListExpr, CXXParenListInitExpr>(made)) {
            for (auto& each : referred(&made)) result.emplace_back(0, std::move(each));
            return result;
        }
        if (const auto* name = dyn_cast<DeclRefExpr>(&made)) {
            const auto* variable = cast<VarDecl>(name->getDecl());
            const auto step = chain<const VarDecl*>::step{variables_followed_, variable};
            if (!step.entered()) return result;
            if (const auto* parameter = dyn_cast<ParmVarDecl>(variable)) result.emplace_back(0, original(*parameter));
            auto values = assigned_.at(variable);
            if (variable->getInit()) values.push_back(variable->getInit());
            for (std::size_t index = 0; index < values.size(); ++index) {
                const auto* value = designated(values[index]);
                if (const auto* choice = dyn_cast<ConditionalOperator>(value)) {
                    values.push_back(choice->getTrueExpr());
                    values.push_back(choice->getFalseExpr());
                    continue;
                }
                if (variable->getType()->isPointerType()) {
                    if (auto found = pointee_operand(value)) result.emplace_back(0, std::move(found));
                    else if (!points_to_nothing(value)) lose();
                }
                else if (const auto* holder = holder_of(value)) std::ranges::move(held(*holder, assumed), std::back_inserter(result));
                else for (auto& each : referred(value)) result.emplace_back(0, std::move(each));
            }
            return result;
        }
        for (auto& each : returned_all(cast<CallExpr>(made))) result.emplace_back(0, std::move(each));
        return result;
    }

    // The constructor call, lambda or call returning a class that refers, a
    // holder, that initializes a local from `init`, or null.
    auto holder_of(const Expr* init) -> const Expr* {
        init = init->IgnoreImplicit();
        if (isa<CXXConstructExpr, LambdaExpr>(init)) return init;
        const auto* call = dyn_cast<CallExpr>(init);
        return call && call->getType()->isRecordType() && summaries_.shapes().refers(call->getType()) ? call : nullptr;
    }

    // The operands' places that `found` is: itself, or for a place of a
    // local holder, the places past each pointer it holds, as a callee's
    // place is in its caller's.
    auto operands(const std::optional<reach>& found) -> std::vector<reach> {
        if (!found) return {};
        if (!found->holder) return {*found};
        const auto step = chain<const Expr*>::step{holders_followed_, found->holder};
        if (!step.entered()) return {};
        auto result = std::vector<reach>{};
        auto assumed = found->assumed;
        for (const auto& [depth, from] : held(*found->holder, assumed, found->capture)) {
            const auto past = found->depth - depth;
            if (past < 0) continue;
            const auto inner = place{.operand = 0, .depth = static_cast<std::uint8_t>(past),
                                     .path = depth == 0 ? found->path : std::string{}, .known = found->known,
                                     .borrows = past > 0 && found->borrows};
            for (auto each : operands(within(from, inner))) {
                each.sealed = found->sealed;
                each.assumed = each.assumed || assumed;
                result.push_back(std::move(each));
            }
        }
        return result;
    }

    // The operands' places that the object `made` makes holds pointers to,
    // however deep in what it owns.
    auto kept(const Expr& made) -> std::vector<reach> {
        const auto step = chain<const Expr*>::step{holders_followed_, &made};
        if (!step.entered()) return {};
        auto result = std::vector<reach>{};
        auto assumed = false;
        for (const auto& [depth, from] : held(made, assumed)) {
            for (auto each : from && from->holder && from->depth < 0 ? kept(*from->holder) : operands(from)) {
                each.assumed = each.assumed || assumed;
                result.push_back(std::move(each));
            }
        }
        // A class that erases the type of what it holds, as `std::function`, holds a copy of it.
        const auto* construct = dyn_cast<CXXConstructExpr>(&made);
        if (const auto* record = record_of(made.getType()); construct && record && summaries_.shapes().marks(record).erases) {
            for (const auto* argument : construct->arguments()) {
                if (summaries_.shapes().refers(argument->getType(), true) && argument->getType()->isRecordType()) {
                    std::ranges::move(referred(argument), std::back_inserter(result));
                }
            }
        }
        return result;
    }

    // A returned value these rules do not follow, while `finish` finds what
    // the result refers into; `assumed`, when a call that runs no body known
    // here made it.
    auto lose(bool assumed = false) -> void {
        if (lost_ == nullptr) return;
        lost_->any = true;
        lost_->assumed = lost_->assumed || assumed;
    }

    // The body may take away what is stored in the namespace-scope or static object `name`.
    auto clears(const std::string& name) -> void {
        if (std::ranges::find(result_.clears, name) == result_.clears.end()) result_.clears.push_back(name);
    }

    // A local or by-value parameter that `node` names, which an assignment or
    // a non-const reference argument may point elsewhere than its initializer
    // does: to what `value` refers to, when it is a plain assignment's.
    auto reassign(const Expr* node, const Expr* value = nullptr) -> void {
        const auto* name = dyn_cast<DeclRefExpr>(designated(node));
        const auto* variable = name ? dyn_cast<VarDecl>(name->getDecl()) : nullptr;
        if (variable && !captured(*name) && variable->hasLocalStorage() && !variable->getType()->isReferenceType()) {
            reassigned_.insert(variable);
            if (value) assigned_[variable].push_back(value);
            else unknown_.insert(variable);
        }
        else if (variable && variable->hasGlobalStorage()) clears(variable->getName().str());
    }

    // Whether `name` names a parameter of this function or a local with an
    // initializer, not a reference, that only plain assignments give other values.
    [[nodiscard]] auto assigned(const DeclRefExpr& name) const -> bool {
        const auto* variable = dyn_cast<VarDecl>(name.getDecl());
        if (!variable || !variable->hasLocalStorage() || variable->getType()->isReferenceType()) return false;
        if (const auto* parameter = dyn_cast<ParmVarDecl>(variable); parameter && parameter->getDeclContext() != &function_) return false;
        if (!isa<ParmVarDecl>(variable) && !variable->getInit()) return false;
        return assigned_.contains(variable) && !unknown_.contains(variable);
    }

    // What the by-value pointer or class `parameter` points or refers to as the call begins.
    [[nodiscard]] auto original(const ParmVarDecl& parameter) const -> reach {
        const auto index = static_cast<std::int32_t>(parameter.getFunctionScopeIndex());
        if (parameter.getType()->isPointerType()) {
            return reach{index, 1, "", true, owner_class(parameter.getType()->getPointeeType())};
        }
        return borrowed_by(index);
    }

    // What the borrows that the object of the class parameter `index` holds refer into.
    static auto borrowed_by(std::int32_t index) -> reach {
        return {.operand = index, .depth = 1, .known = false, .borrows = true};
    }

    // Whether `finish` does not follow the variable `name` names, which this
    // body may point elsewhere.
    auto moved_elsewhere(const DeclRefExpr& name) -> bool {
        if (lost_ == nullptr || !reassigned_.contains(name.getDecl())) return false;
        lose();
        return true;
    }

    // The operands' places that a returned `value` refers into (`finish`).
    auto resolved(const Expr* value) -> std::vector<reach> {
        value = designated(value);
        if (const auto* choice = dyn_cast<ConditionalOperator>(value)) {
            auto result = resolved(choice->getTrueExpr());
            std::ranges::move(resolved(choice->getFalseExpr()), std::back_inserter(result));
            return result;
        }
        const auto type = function_.getReturnType();
        if (!type->isReferenceType() && !type->isPointerType()) return referred(value);
        if (type->isPointerType()) value = converted(value);
        if (const auto* call = dyn_cast<CallExpr>(value)) return returned_all(*call);
        const auto found = type->isReferenceType() ? operand_of(value) : pointee_operand(value);
        if (!found && !(type->isReferenceType() ? is_nothing(value) : points_to_nothing(value))) lose();
        return operands(found);
    }

    // The places of the objects that the result of `call` refers to: what
    // its reference binds, its pointer points to or its borrows refer to.
    auto returned_all(const CallExpr& call) -> std::vector<reach> {
        const auto* callee = call.getDirectCallee();
        if (!callee) {
            lose(true);
            return {};
        }
        const auto operands = operands_of(call);
        const auto* method = dyn_cast<CXXMethodDecl>(callee);
        const auto* object = !method || !method->isImplicitObjectMemberFunction() ? nullptr
            : isa<CXXMemberCallExpr>(call)                                       ? cast<CXXMemberCallExpr>(call).getImplicitObjectArgument()
            : isa<CXXOperatorCallExpr>(call) && call.getNumArgs() > 0             ? call.getArg(0) : nullptr;
        const auto dispatched = object != nullptr && !operands.qualified && dispatches(*method, object);
        const auto& summary = dispatched ? summaries_.without_body(callee) : summaries_.of(callee);
        const auto type = call.getType();
        const auto owner = owner_class(type->isPointerType() ? type->getPointeeType() : type);
        auto result = std::vector<reach>{};
        const auto add = [&](const std::optional<reach>& found, bool assumed) {
            for (auto each : this->operands(found)) {
                each.assumed = each.assumed || assumed;
                result.push_back(std::move(each));
            }
        };
        if (summary.returns_object) {
            add(of_object(operands.object, *summary.returns_object, *callee, owner), summary.returns_object->assumed);
        }
        for (std::size_t index = 0; index < summary.returns_parameters.size(); ++index) {
            const auto& value = summary.returns_parameters[index];
            if (!value || index >= operands.arguments.size() || index >= callee->getNumParams()) continue;
            const auto parameter = callee->getParamDecl(static_cast<unsigned>(index))->getType();
            if (!parameter->isReferenceType() && !parameter->isPointerType()) {
                // A class parameter taken by value refers to what its argument does.
                auto inner = *value;
                inner.depth = static_cast<std::uint8_t>(std::max(0, inner.depth - 1));
                for (const auto& each : referred(operands.arguments[index])) add(within(each, inner, owner), value->assumed);
                continue;
            }
            add(mapped(*value, *callee, operands, owner), value->assumed);
        }
        return result;
    }

    // The places of the objects that the borrows of the class value `value`
    // refer to: what its constructor's body stores into it, what the call
    // that returns it refers to, what the value it copies refers to, one
    // pointer past another object.
    auto referred(const Expr* value) -> std::vector<reach> {
        value = designated(value);
        const auto step = chain<const Expr*>::step{referring_, value};
        if (!step.entered()) return {};
        if (marked_only(summaries_.shapes(), value->getType())) {
            lose();
            return {};
        }
        if (const auto* temporary = dyn_cast<MaterializeTemporaryExpr>(value)) return referred(temporary->getSubExpr());
        if (const auto* bound = dyn_cast<CXXBindTemporaryExpr>(value)) return referred(bound->getSubExpr());
        if (const auto* cast = dyn_cast<CastExpr>(value)) {
            switch (cast->getCastKind()) {
            case CK_ConstructorConversion:
            case CK_UserDefinedConversion:
            case CK_LValueToRValue:
            case CK_NoOp: return referred(cast->getSubExpr());
            default: break;
            }
        }
        if (const auto* choice = dyn_cast<ConditionalOperator>(value)) {
            auto result = referred(choice->getTrueExpr());
            std::ranges::move(referred(choice->getFalseExpr()), std::back_inserter(result));
            return result;
        }
        if (const auto* construct = dyn_cast<CXXConstructExpr>(value)) {
            if (construct->getConstructor()->isCopyOrMoveConstructor() && construct->getNumArgs() > 0) {
                return referred(construct->getArg(0));
            }
            return kept(*construct);
        }
        if (const auto* list = dyn_cast<InitListExpr>(value)) {
            return listed(list->getType(), list->inits(), list->getInitializedFieldInUnion());
        }
        if (const auto* list = dyn_cast<CXXParenListInitExpr>(value)) {
            return listed(list->getType(), list->getInitExprs(), list->getInitializedFieldInUnion());
        }
        if (const auto* lambda = dyn_cast<LambdaExpr>(value)) return captures_of(*lambda, -1);
        const auto* call = dyn_cast<CallExpr>(value);
        if (call && !value->isGLValue()) return returned_all(*call);
        if (const auto* name = dyn_cast<DeclRefExpr>(value); name && !captured(*name)) {
            const auto* variable = dyn_cast<VarDecl>(name->getDecl());
            if (!variable || !variable->hasLocalStorage()) return {};
            const auto* parameter = dyn_cast<ParmVarDecl>(variable);
            // A class local or parameter refers to what its initial value and each assignment to it do.
            if (assigned(*name)) {
                auto result = parameter ? std::vector<reach>{original(*parameter)} : referred(variable->getInit());
                for (const auto* each : assigned_.at(variable)) std::ranges::move(referred(each), std::back_inserter(result));
                return result;
            }
            if (moved_elsewhere(*name)) return {};
            if (parameter && parameter->getDeclContext() == &function_ && !parameter->getType()->isReferenceType()) {
                return {borrowed_by(static_cast<std::int32_t>(parameter->getFunctionScopeIndex()))};
            }
            if (!parameter && !variable->getType()->isReferenceType()) {
                return variable->getInit() != nullptr ? referred(variable->getInit()) : std::vector<reach>{};
            }
        }
        if (const auto* parameter = by_value(value)) return {original(*parameter)};
        // Another object's borrows refer one pointer past it.
        if (value->isGLValue()) {
            const auto past = [&](std::optional<reach> object) {
                auto found = deeper(std::move(object), 1);
                if (found) found->borrows = true;
                return operands(found);
            };
            auto result = std::vector<reach>{};
            if (call) {
                for (auto& each : returned_all(*call)) std::ranges::move(past(std::move(each)), std::back_inserter(result));
                if (!result.empty()) return result;
            }
            if (auto found = operand_of(value)) return past(std::move(found));
            if (is_nothing(value)) return {};
        }
        lose();
        return {};
    }

    // `referred` of an aggregate of type `made` initialized by the list
    // `inits`, a union's as its member `active`: what each pointer member
    // points to, what each reference member binds and what each member or
    // base that refers refers to.
    auto listed(QualType made, llvm::ArrayRef<Expr*> inits, const FieldDecl* active) -> std::vector<reach> {
        auto result = std::vector<reach>{};
        const auto* record = record_of(made);
        if (record == nullptr) return result;
        // `C{c}` of a class with constructors is the value of its one element.
        if (inits.size() == 1 && !record->isAggregate()) return referred(inits.front());
        const auto bases = record->getNumBases();
        auto field = record->field_begin();
        for (std::size_t index = 0; index < inits.size(); ++index) {
            const auto* init = inits[index];
            auto found = std::vector<reach>{};
            if (index < bases) found = referred(init);
            else {
                const FieldDecl* member = record->isUnion() ? active : nullptr;
                while (!member && field != record->field_end() && field->isUnnamedBitField()) ++field;
                if (!member && field != record->field_end()) member = *field++;
                found = initialized(member ? member->getType() : init->getType(), *init);
            }
            std::ranges::move(found, std::back_inserter(result));
        }
        return result;
    }

    // What the captures of `lambda`, or only the capture `index` unless that
    // is -1, refer to.
    auto captures_of(const LambdaExpr& lambda, int index) -> std::vector<reach> {
        auto result = std::vector<reach>{};
        auto field = lambda.getLambdaClass()->field_begin();
        for (const auto* init : lambda.capture_inits()) {
            const auto wanted = index < 0 || static_cast<int>(field->getFieldIndex()) == index;
            if (init != nullptr && wanted) std::ranges::move(initialized(field->getType(), *init), std::back_inserter(result));
            ++field;
        }
        return result;
    }

    // What a member of type `type` that `init` initializes refers to.
    auto initialized(QualType type, const Expr& init) -> std::vector<reach> {
        if (type->isReferenceType()) return operands(operand_of(&init));
        if (type->isPointerType()) return operands(pointee_operand(&init));
        if (type->isRecordType() && summaries_.shapes().refers(type, true)) return referred(&init);
        return {};
    }

    // Whether the object `value` designates is none of the operands': a
    // variable, also a by-value parameter, a temporary, a string literal,
    // or a part of one.
    [[nodiscard]] auto is_nothing(const Expr* value) const -> bool {
        value = designated(value);
        if (isa<StringLiteral, MaterializeTemporaryExpr, CXXBindTemporaryExpr, CompoundLiteralExpr>(value)) return true;
        if (const auto* member = dyn_cast<MemberExpr>(value)) {
            return isa<VarDecl>(member->getMemberDecl()) || (!member->isArrow() && is_nothing(member->getBase()));
        }
        const auto* name = dyn_cast<DeclRefExpr>(value);
        const auto* variable = name ? dyn_cast<VarDecl>(name->getDecl()) : nullptr;
        return variable && !variable->getType()->isReferenceType();
    }

    // Whether the pointer `value` points to none of the operands' objects:
    // a null pointer, `new`, a function, the address of an object that is
    // none of theirs, or a namespace-scope pointer or a local one this body
    // initializes so and does not point elsewhere.
    auto points_to_nothing(const Expr* value) -> bool {
        value = converted(value);
        if (const auto* call = dyn_cast<CallExpr>(value); call && call->getDirectCallee()) return returned_all(*call).empty();
        if (const auto* cast = dyn_cast<ImplicitCastExpr>(value)) {
            switch (cast->getCastKind()) {
            case CK_LValueToRValue: return points_to_nothing(cast->getSubExpr());
            case CK_ArrayToPointerDecay: return is_nothing(cast->getSubExpr());
            case CK_FunctionToPointerDecay: return true;
            default: break;
            }
        }
        if (null_pointer(value) || isa<CXXNewExpr>(value)) return true;
        if (const auto* unary = dyn_cast<UnaryOperator>(value); unary && unary->getOpcode() == UO_AddrOf) {
            return is_nothing(unary->getSubExpr());
        }
        const auto* name = dyn_cast<DeclRefExpr>(value);
        const auto* variable = name ? dyn_cast<VarDecl>(name->getDecl()) : nullptr;
        if (!variable || variable->getType()->isReferenceType()) return false;
        if (!variable->hasLocalStorage()) return true;
        if (isa<ParmVarDecl>(variable) || variable->getInit() == nullptr) return false;
        if (reassigned_.contains(variable) && !assigned(*name)) return false;
        const auto step = chain<const VarDecl*>::step{variables_followed_, variable};
        if (!step.entered()) return true;
        if (assigned_.contains(variable) &&
            !std::ranges::all_of(assigned_.at(variable), [&](const Expr* each) { return points_to_nothing(each); })) {
            return false;
        }
        return points_to_nothing(variable->getInit());
    }

    // The pointer that the pointer `value` converts, as `static_cast<T*>(p)`
    // does `p`, or `value`.
    static auto converted(const Expr* value) -> const Expr* {
        value = designated(value);
        while (const auto* cast = dyn_cast<CastExpr>(value)) {
            if (cast->getCastKind() != CK_BitCast || !cast->getSubExpr()->getType()->isPointerType()) break;
            value = designated(cast->getSubExpr());
        }
        return value;
    }

    // The place of the object that `node` designates.
    auto operand_of(const Expr* node) -> std::optional<reach> {
        node = designated(node);
        const auto step = chain<std::pair<const Expr*, bool>>::step{designating_, {node, false}};
        if (!step.entered()) return std::nullopt;
        // A temporary holds what its constructor keeps or the call that returns it refers to.
        if (const auto* temporary = dyn_cast<MaterializeTemporaryExpr>(node)) return operand_of(temporary->getSubExpr());
        if (const auto* bound = dyn_cast<CXXBindTemporaryExpr>(node)) return operand_of(bound->getSubExpr());
        if (isa<CXXConstructExpr, LambdaExpr>(node)) return holder_reach(node);
        if (const auto* member = dyn_cast<MemberExpr>(node)) {
            const auto* field = dyn_cast<FieldDecl>(member->getMemberDecl());
            if (!field) return std::nullopt;
            const auto object = member->isArrow() ? pointee_operand(member->getBase())
                                                  : operand_of(member->getBase());
            // A reference member is a pointer that is never null.
            return field->getType()->isReferenceType() ? follow(object, *field) : field_of(object, *field);
        }
        if (const auto* unary = dyn_cast<UnaryOperator>(node)) {
            return unary->getOpcode() == UO_Deref ? pointee_operand(unary->getSubExpr()) : std::nullopt;
        }
        if (const auto* subscript = dyn_cast<ArraySubscriptExpr>(node)) {
            return pointee_operand(subscript->getBase());
        }
        if (const auto* name = dyn_cast<DeclRefExpr>(node)) {
            if (const auto* field = captured(*name)) {
                return field->getType()->isReferenceType() ? follow(this_reach(), *field) : field_of(this_reach(), *field);
            }
            if (const auto* parameter = dyn_cast<ParmVarDecl>(name->getDecl())) {
                if (parameter->getDeclContext() != &function_ || !parameter->getType()->isReferenceType()) {
                    return std::nullopt;
                }
                return reach{static_cast<std::int32_t>(parameter->getFunctionScopeIndex()), 0, "", true,
                             owner_class(parameter->getType())};
            }
            if (const auto* variable = dyn_cast<VarDecl>(name->getDecl());
                variable && variable->hasGlobalStorage() && !variable->getType()->isReferenceType()) {
                return reach{global_operand, 0, variable->getName().str(), true, owner_class(variable->getType())};
            }
            const auto* init = alias_of(node);
            if (init && assigned(*name)) return holder_reach(name);
            if (!init || moved_elsewhere(*name)) return std::nullopt;
            if (name->getDecl()->getType()->isReferenceType()) return operand_of(init);
            // A local constructed with operands holds what its constructor
            // keeps of them, and one a call returns what the call's result
            // refers to; its own members are not theirs.
            return holder_reach(holder_of(init));
        }
        const auto* call = dyn_cast<CallExpr>(node);
        const auto* callee = call ? call->getDirectCallee() : nullptr;
        if (call && !callee) lose(true);
        if (!callee) return std::nullopt;
        if (callee->getReturnType()->isReferenceType()) return returned(*call);
        // A temporary that a call returns, of a class that refers, holds what the result refers to.
        return holder_reach(holder_of(call));
    }

    // The place of the local or temporary that `made` makes, a holder of the
    // places it holds (`held`), when it holds any.
    auto holder_reach(const Expr* made) -> std::optional<reach> {
        auto assumed = false;
        if (made == nullptr || held(*made, assumed).empty()) return std::nullopt;
        return reach{object_operand, -1, "", true, true, made};
    }

    // The place of the object that the pointer `node` points to: `this`,
    // `&x`, a pointer parameter's object, a local pointer, or one deeper, a
    // pointer one reaches or an element of an array one reaches.
    auto pointee_operand(const Expr* node) -> std::optional<reach> {
        node = designated(node);
        const auto step = chain<std::pair<const Expr*, bool>>::step{designating_, {node, true}};
        if (!step.entered()) return std::nullopt;
        // A pointer converted to point to another type, as a `void*`, points
        // to what the pointer it converts does, or an object placed there.
        if (const auto* cast = dyn_cast<CastExpr>(node); cast && cast->getCastKind() == CK_BitCast &&
            cast->getType()->isPointerType() && cast->getSubExpr()->getType()->isPointerType()) {
            return pointee_operand(cast->getSubExpr());
        }
        if (const auto* cast = dyn_cast<ImplicitCastExpr>(node)) {
            // An array's elements are in its member.
            if (cast->getCastKind() == CK_ArrayToPointerDecay) {
                auto found = operand_of(cast->getSubExpr());
                if (found) {
                    found->depth = std::clamp(found->depth + 1, std::min(found->depth, 0), deepest);
                    found->sealed = owner_class(node->getType()->getPointeeType());
                }
                return found;
            }
            if (cast->getCastKind() == CK_LValueToRValue) node = designated(cast->getSubExpr());
        }
        if (isa<CXXThisExpr>(node)) {
            if (!captured_this_) return this_reach();
            return captured_this_->getType()->isPointerType() ? follow(this_reach(), *captured_this_)
                                                              : field_of(this_reach(), *captured_this_);
        }
        if (const auto* made = dyn_cast<CXXNewExpr>(node)) {
            const auto* value = made->isArray() ? nullptr : made->getInitializer();
            if (value) value = designated(value);
            if (!value || !summaries_.shapes().refers(made->getAllocatedType(), true)) return std::nullopt;
            return holder_reach(isa<InitListExpr, CXXParenListInitExpr>(value) ? value : holder_of(value));
        }
        // A temporary pointer, as `&x` bound to a reference parameter, points where its value does.
        if (const auto* temporary = dyn_cast<MaterializeTemporaryExpr>(node)) return pointee_operand(temporary->getSubExpr());
        if (const auto* unary = dyn_cast<UnaryOperator>(node); unary && unary->getOpcode() == UO_AddrOf) {
            return operand_of(unary->getSubExpr());
        }
        if (const auto* binary = dyn_cast<BinaryOperator>(node); binary && binary->isAdditiveOp()) {
            const auto* pointer = binary->getLHS()->getType()->isPointerType() ? binary->getLHS() : binary->getRHS();
            return pointer->getType()->isPointerType() ? pointee_operand(pointer) : std::nullopt;
        }
        if (const auto* call = dyn_cast<CallExpr>(node);
            call && call->getDirectCallee() && call->getDirectCallee()->getReturnType()->isPointerType()) {
            return returned(*call);
        }
        if (const auto* call = dyn_cast<CallExpr>(node); call && !call->getDirectCallee()) lose(true);
        // A call that returns the pointer its argument binds, as `assert_not_null(p)`, points where it does.
        if (const auto* call = dyn_cast<CallExpr>(node); call && call->getDirectCallee() && !isa<CXXMemberCallExpr>(call)) {
            const auto& returns = summaries_.of(call->getDirectCallee()).returns_parameters;
            const auto operands = operands_of(*call);
            for (std::size_t index = 0; index < returns.size() && index < operands.arguments.size(); ++index) {
                if (returns[index] && returns[index]->depth == 0 && returns[index]->path.empty() &&
                    operands.arguments[index]->getType()->isPointerType()) {
                    return pointee_operand(operands.arguments[index]);
                }
            }
        }
        if (const auto* name = dyn_cast<DeclRefExpr>(node); name && !captured(*name)) {
            // A local pointer points to what its initializer and each assignment to it do.
            if (node->getType()->isPointerType() && assigned(*name)) {
                auto ignored = false;
                if (held(*name, ignored).empty()) return std::nullopt;
                return reach{object_operand, 0, "", true, false, name};
            }
            if (moved_elsewhere(*name)) return std::nullopt;
            if (const auto* parameter = dyn_cast<ParmVarDecl>(name->getDecl());
                parameter && parameter->getDeclContext() == &function_ && parameter->getType()->isPointerType()) {
                return reach{static_cast<std::int32_t>(parameter->getFunctionScopeIndex()), 1, "", true,
                             owner_class(parameter->getType()->getPointeeType())};
            }
            if (const auto* init = alias_of(node); init && node->getType()->isPointerType()) {
                return pointee_operand(init);
            }
        }
        if (const auto* member = dyn_cast<MemberExpr>(node)) {
            if (const auto* field = dyn_cast<FieldDecl>(member->getMemberDecl()); field && field->getType()->isPointerType()) {
                return follow(member->isArrow() ? pointee_operand(member->getBase())
                                                : operand_of(member->getBase()),
                              *field);
            }
        }
        return node->isGLValue() && node->getType()->isPointerType()
            ? deeper(operand_of(node), 1, owner_class(node->getType()->getPointeeType()))
            : std::nullopt;
    }

    // Whether `record`, not marked, owns what its pointers point to: its
    // elements, or what its own destructor may release.
    [[nodiscard]] auto manages(const CXXRecordDecl* record) const -> bool {
        auto& shapes = summaries_.shapes();
        if (!record || !record->hasDefinition() || shapes.attribute(record) != gsl_category::none) return false;
        if (shapes.owns_elements(record)) return true;
        if (!record->hasUserDeclaredDestructor()) return false;
        const auto& own = shapes.reads(record->getDefinition());
        return own.all || !own.members.empty();
    }
    [[nodiscard]] auto owner_class(QualType type) const -> bool { return owner_type(summaries_.shapes(), type); }
    [[nodiscard]] auto holds_owner(QualType type) const -> bool { return holds(summaries_.shapes(), type); }

    // Whether the object or a parameter is of a class that may hold a borrow,
    // as one with no members may as a base, `std::ranges::view_interface<D>`.
    [[nodiscard]] auto takes_holder() const -> bool {
        const auto holder = [&](QualType type) {
            type = type.getNonReferenceType();
            const auto* record = record_of(type);
            return record && (record->isEmpty() || summaries_.shapes().refers(type, true));
        };
        const auto* method = dyn_cast<CXXMethodDecl>(&function_);
        return (method && method->isInstance() && holder(QualType{method->getParent()->getTypeForDecl(), 0})) ||
            std::ranges::any_of(function_.parameters(), [&](const ParmVarDecl* each) { return holder(each->getType()); });
    }

    body_summaries& summaries_;
    const FunctionDecl& function_;
    body_effect& result_;
    const bool holds_borrows_ = takes_holder();
    int lambdas_ = 0;
    // The members that hold the captures of a lambda, whose call operator this is.
    llvm::DenseMap<const ValueDecl*, FieldDecl*> captures_;
    FieldDecl* captured_this_ = nullptr;
    // The part of the object each constructor call of an initializer constructs.
    std::map<const CXXConstructExpr*, std::optional<reach>> constructed_;
    // The local holders whose holds are being found.
    std::set<const CXXConstructExpr*> holding_;
    // The expressions whose places are being found, with whether as a
    // pointer's pointee, and the local holders whose operands are: a local
    // initialized from itself, `int* p = p;`, designates none.
    chain<std::pair<const Expr*, bool>> designating_;
    chain<const Expr*> holders_followed_;
    chain<const Expr*> referring_;
    // The initializers of the locals whose values `held` follows.
    chain<const VarDecl*> variables_followed_;
    // The places of the objects this body has moved from.
    std::vector<place> moved_;
    // The values of the `return` statements, and the locals and by-value
    // parameters the body may point elsewhere, read by `finish`.
    std::vector<const Expr*> returned_values_;
    std::set<const ValueDecl*> reassigned_;
    // The statements and operands that may not run, and the number of stores
    // made before the innermost one being read and before a `return`.
    std::set<const Stmt*> branches_;
    std::size_t branch_ = 0;
    std::size_t returned_ = 0;
    // The values plain assignments give a local, and the locals given others.
    std::map<const ValueDecl*, std::vector<const Expr*>> assigned_;
    std::set<const ValueDecl*> unknown_;
    struct lost_value final {
        bool any = false;
        bool assumed = false;
    };
    lost_value* lost_ = nullptr;
};

}

auto may_keep(type_shape& shapes, const CXXConstructorDecl& constructor, unsigned index) -> bool {
    const auto type = constructor.getParamDecl(index)->getType();
    if (writable(type)) return true;
    const auto made = QualType{constructor.getParent()->getTypeForDecl(), 0};
    return type->isLValueReferenceType() && shapes.refers(made) && reaches(referents(shapes, made), type);
}

auto dispatches(const CXXMethodDecl& method, const Expr* object) -> bool {
    if (!method.isVirtual()) return false;
    while (const auto* operand = idioms::last_use_operand(object)) object = operand;
    const auto* called = method.getDevirtualizedMethod(object ? idioms::strip(object) : nullptr, false);
    return called == nullptr || called->getCanonicalDecl() != method.getCanonicalDecl();
}

auto body_summaries::without_body(const FunctionDecl* function) -> const body_effect& {
    if (function == nullptr) return unknown_;
    if (const auto found = fallbacks_.find(function); found != fallbacks_.end()) return found->second;
    auto result = body_effect{};
    // A const member function changes only its object's mutable owners, and
    // what it is given by non-const reference or pointer.
    if (const auto* method = dyn_cast<CXXMethodDecl>(function);
        method && method->isImplicitObjectMemberFunction() && method->isConst()) {
        result.known = true;
        result.bodiless = true;
        auto paths = std::vector<std::string>{};
        mutable_owners(shapes_, method->getParent()->getDefinition(), "", paths);
        for (auto& path : paths) result.changes.push_back({object_operand, 0, std::move(path), true, true, true});
        for (unsigned index = 0; index < function->getNumParams(); ++index) {
            if (writable(function->getParamDecl(index)->getType())) {
                result.changes.push_back({static_cast<std::int32_t>(index), 0, "", true, true, true});
            }
        }
    }
    // A copy refers to what the object it copies does.
    if (const auto* constructor = dyn_cast<CXXConstructorDecl>(function);
        constructor && constructor->isCopyOrMoveConstructor() &&
        shapes_.refers(QualType{constructor->getParent()->getTypeForDecl(), 0}, true)) {
        result.stores.push_back({place{object_operand, 0, "", true},
                                 place{.operand = 0, .depth = 1, .known = true, .borrows = true}});
        result.stores_known = true;
    }
    // Its result refers into what P1179's default says.
    default_returns(shapes_, *function, true, result);
    assumed_stores(shapes_, *function, result);
    apply_marks(shapes_, *function, result);
    refer_to_element(shapes_, *function, result);
    return fallbacks_[function] = std::move(result);
}

auto body_summaries::of(const FunctionDecl* function) -> const body_effect& {
    if (function != nullptr && function->getBuiltinID() != 0) {
        auto& result = made_[function];
        result.known = true;
        result.returns_parameters.resize(function->getNumParams());
        const auto returns = function->getReturnType();
        if (function->getNumParams() > 0 && (returns->isReferenceType() || returns->isPointerType())) {
            const auto first = function->getParamDecl(0)->getType();
            if (first->isReferenceType()) result.returns_parameters.front() = place{0, 0, "", true};
            else if (first->isPointerType() && returns->isPointerType()) result.returns_parameters.front() = place{0, 1, "", true};
        }
        return result;
    }
    const FunctionDecl* definition = nullptr;
    if (function == nullptr) return unknown_;
    if (!function->hasBody(definition) || definition == nullptr) return without_body(function);
    if (definition->isDependentContext()) return unknown_;
    if (const auto found = made_.find(definition); found != made_.end()) return found->second;
    if (active_.contains(definition) || active_.size() >= depth_limit) return without_body(definition);
    active_.insert(definition);
    auto result = body_effect{};
    result.known = true;
    result.returns_parameters.resize(definition->getNumParams());
    auto reader = body_reader{*this, *definition, result};
    reader.TraverseDecl(const_cast<FunctionDecl*>(definition));
    reader.copy_union();
    reader.copy_owner();
    reader.finish();
    // What a constructor stores in a global that the end of the object
    // clears, as a scope guard's does, lasts as long as the object.
    if (const auto* constructor = dyn_cast<CXXConstructorDecl>(definition);
        constructor && std::ranges::any_of(result.stores, [](const auto& each) { return each.into.operand == global_operand; })) {
        auto any = false;
        const auto cleared = cleared_by_end(*constructor->getParent(), &any);
        std::erase_if(result.stores, [&](const body_effect::store& value) {
            return value.into.operand == global_operand &&
                (any || std::ranges::find(cleared, global_name(value.into.path)) != cleared.end());
        });
    }
    apply_marks(shapes_, *definition, result);
    refer_to_element(shapes_, *definition, result);
    active_.erase(definition);
    return made_[definition] = std::move(result);
}

auto body_summaries::cleared_by_end(const CXXRecordDecl& record, bool* any) -> std::vector<std::string> {
    const auto* definition = record.getDefinition();
    if (definition == nullptr || definition->isDependentContext()) return {};
    auto result = std::vector<std::string>{};
    if (const auto* destructor = definition->getDestructor(); destructor && destructor->isUserProvided()) {
        const auto& effect = of(destructor);
        result = effect.clears;
        if (any && !definition->isInStdNamespace()) *any = *any || !effect.known || effect.may_clear_any;
    }
    const auto part = [&](QualType type) {
        if (const auto* held = record_of(type); held && !type->isReferenceType()) {
            std::ranges::move(cleared_by_end(*held, any), std::back_inserter(result));
        }
    };
    for (const auto& base : definition->bases()) part(base.getType());
    for (const auto* field : definition->fields()) part(field->getType());
    return result;
}

}
