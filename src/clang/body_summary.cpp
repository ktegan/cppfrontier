#include "body_summary.hpp"

#include <clang/AST/ASTContext.h>
#include <clang/AST/Attr.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/DeclFriend.h>
#include <clang/AST/DeclTemplate.h>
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

// An operand's place; below depth 0, a local that holds a pointer or
// reference to it, which is not the operand's. `sealed`: in an owner, whose
// members are one place and whose pointers point into what it owns.
struct reach final {
    std::int32_t operand = object_operand;
    int depth = 0;
    std::string path;
    bool known = true;
    bool sealed = false;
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

auto place_of(const reach& value) -> place {
    return {value.operand, static_cast<std::uint8_t>(value.depth), value.known ? value.path : std::string{}, value.known};
}

auto record_of(QualType type) -> const CXXRecordDecl* {
    if (type.isNull()) return nullptr;
    const auto* record = type.getCanonicalType().getNonReferenceType()->getAsCXXRecordDecl();
    return record ? record->getDefinition() : nullptr;
}

// A class marked `gsl::Owner`, as Clang marks the standard containers and strings.
auto owner_type(QualType type) -> bool {
    const auto* record = record_of(type);
    if (!record) return false;
    const auto* pattern = record->getTemplateInstantiationPattern();
    return record->hasAttr<OwnerAttr>() || (pattern && pattern->hasAttr<OwnerAttr>());
}

// An owner, or a class with one among its members and bases.
auto holds(QualType type, int depth = 0) -> bool {
    if (type.isNull() || depth > 8 || type->isReferenceType() || type->isPointerType()) return false;
    if (const auto* array = type.getCanonicalType()->getAsArrayTypeUnsafe()) return holds(array->getElementType(), depth + 1);
    if (owner_type(type)) return true;
    const auto* record = record_of(type);
    if (!record) return false;
    return std::ranges::any_of(record->bases(), [&](const CXXBaseSpecifier& base) { return holds(base.getType(), depth + 1); }) ||
        std::ranges::any_of(record->fields(), [&](const FieldDecl* field) { return holds(field->getType(), depth + 1); });
}

// The paths of the members of `record` that a const member function may
// change: its mutable members that hold an owner, its members' and bases'.
auto mutable_owners(const CXXRecordDecl* record, const std::string& prefix, std::vector<std::string>& into, int depth = 0)
    -> void {
    if (record == nullptr || depth > 8) return;
    for (const auto& base : record->bases()) mutable_owners(record_of(base.getType()), prefix, into, depth + 1);
    for (const auto* field : record->fields()) {
        const auto path = join(prefix, field->getName());
        if (field->isMutable() && holds(field->getType())) into.push_back(path);
        else if (!field->isMutable() && !field->getType()->isReferenceType()) {
            mutable_owners(record_of(field->getType()), path, into, depth + 1);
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
    if (outer->depth >= 0 || outer->depth + inner.depth > 0) {
        if (outer->depth == 0 && !outer->sealed) outer->path = join(outer->path, inner.path);
        outer->known = outer->known && (inner.known || (outer->sealed && outer->depth >= 0 && inner.depth == 1));
    }
    if (inner.depth > 0) outer->sealed = owner;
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

// The member path of `this`'s object that `node` designates.
auto this_member(const Expr* node) -> std::optional<std::string> {
    node = designated(node);
    if (const auto* unary = dyn_cast<UnaryOperator>(node); unary && unary->getOpcode() == UO_Deref) {
        return isa<CXXThisExpr>(designated(unary->getSubExpr())) ? std::optional<std::string>{""} : std::nullopt;
    }
    const auto* member = dyn_cast<MemberExpr>(node);
    const auto* field = member ? dyn_cast<FieldDecl>(member->getMemberDecl()) : nullptr;
    if (!field || field->getType()->isReferenceType()) return std::nullopt;
    const auto base = member->isArrow()
        ? (isa<CXXThisExpr>(designated(member->getBase())) ? std::optional<std::string>{""} : std::nullopt)
        : this_member(member->getBase());
    return base ? std::optional{join(*base, field->getName())} : std::nullopt;
}

// What the bodies of a class store into its pointer or reference member
// `field`: the members of their own object whose addresses they store, or
// unknown, for any other value or a use that may change it otherwise.
class field_stores final : public RecursiveASTVisitor<field_stores> {
public:
    explicit field_stores(const FieldDecl& field) : field_{field} {}

    [[nodiscard]] auto shouldVisitImplicitCode() const -> bool { return true; }

    auto stored(const Expr* value) -> void {
        if (value == nullptr) return;
        if (field_.getType()->isReferenceType()) {
            add(this_member(value));
            return;
        }
        if (null_pointer(value)) return;
        const auto* address = dyn_cast<UnaryOperator>(designated(value));
        add(address && address->getOpcode() == UO_AddrOf ? this_member(address->getSubExpr()) : std::nullopt);
    }

    auto VisitBinaryOperator(BinaryOperator* node) -> bool {
        const auto* target = dyn_cast<MemberExpr>(designated(node->getLHS()));
        if (node->getOpcode() != BO_Assign || !target || target->getMemberDecl() != &field_) return true;
        allowed_.insert(target);
        if (!target->isArrow() || !isa<CXXThisExpr>(designated(target->getBase()))) unknown_ = true;
        else stored(node->getRHS());
        return true;
    }

    auto VisitImplicitCastExpr(ImplicitCastExpr* node) -> bool {
        if (node->getCastKind() == CK_LValueToRValue) {
            if (const auto* read = dyn_cast<MemberExpr>(designated(node->getSubExpr()))) allowed_.insert(read);
        }
        return true;
    }

    // A use other than reading or assigning it may change it.
    auto VisitMemberExpr(MemberExpr* node) -> bool {
        if (node->getMemberDecl() == &field_ && !field_.getType()->isReferenceType() && !allowed_.contains(node)) {
            unknown_ = true;
        }
        return true;
    }

    auto TraverseConstructorInitializer(CXXCtorInitializer* init) -> bool {
        if (init->getMember() == &field_) stored(initial(*init));
        return RecursiveASTVisitor::TraverseConstructorInitializer(init);
    }

    [[nodiscard]] auto target() const -> std::optional<std::string> {
        if (unknown_ || paths_.empty()) return std::nullopt;
        auto result = paths_.front();
        for (const auto& path : paths_) result = common(result, path);
        return result;
    }

private:
    auto add(const std::optional<std::string>& path) -> void {
        if (path) paths_.push_back(*path);
        else unknown_ = true;
    }

    const FieldDecl& field_;
    std::set<const MemberExpr*> allowed_;
    std::vector<std::string> paths_;
    bool unknown_ = false;
};

// The member path that a private pointer or reference member `field`
// points to, when every function that may store into it is visible and
// stores only the address of a member of its own object.
auto stored_target(const FieldDecl& field) -> std::optional<std::string> {
    const auto* record = dyn_cast<CXXRecordDecl>(field.getParent());
    if (field.getAccess() != AS_private || !record || record->isDependentContext() || !record->hasDefinition()) {
        return std::nullopt;
    }
    auto scan = field_stores{field};
    // An implicit or defaulted function that is not defined is not called.
    const auto read = [&](const FunctionDecl* function) {
        const FunctionDecl* definition = nullptr;
        if (function->isDeleted()) return true;
        if (!function->hasBody(definition) || definition == nullptr) return function->isImplicit() || function->isDefaulted();
        scan.TraverseDecl(const_cast<FunctionDecl*>(definition));
        return true;
    };
    for (const auto* declaration : record->getDefinition()->decls()) {
        if (const auto* function = dyn_cast<FunctionDecl>(declaration)) {
            if (!read(function)) return std::nullopt;
        }
        else if (isa<FunctionTemplateDecl>(declaration)) return std::nullopt;
        else if (const auto* nested = dyn_cast<CXXRecordDecl>(declaration);
                 nested && !nested->isInjectedClassName() && !nested->isLambda()) {
            return std::nullopt;
        }
        else if (const auto* friendship = dyn_cast<FriendDecl>(declaration)) {
            const auto* function = dyn_cast_or_null<FunctionDecl>(friendship->getFriendDecl());
            if (!function || !read(function)) return std::nullopt;
        }
    }
    scan.stored(field.getInClassInitializer());
    return scan.target();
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

    // A member's or base's initializer: a borrow it stores, and the part a constructor call constructs.
    auto TraverseConstructorInitializer(CXXCtorInitializer* init) -> bool {
        if (const auto* value = initial(*init)) {
            auto part = std::optional{this_reach()};
            if (const auto* member = init->getMember()) {
                part = field_of(part, *member);
                const auto type = member->getType();
                if (type->isReferenceType()) keep(part, operand_of(value), *value);
                else if (type->isPointerType()) keep(part, pointee_operand(value), *value);
            }
            else if (const auto* base = init->getBaseClass()) {
                part->sealed = part->sealed || owner_type(QualType{base, 0});
            }
            if (const auto* construct = dyn_cast<CXXConstructExpr>(designated(value))) constructed_[construct] = part;
        }
        return RecursiveASTVisitor::TraverseConstructorInitializer(init);
    }

    auto VisitBinaryOperator(BinaryOperator* node) -> bool {
        if (!node->isAssignmentOp()) return true;
        const auto target = operand_of(node->getLHS());
        change(target, holds(node->getLHS()->getType()));
        if (node->getOpcode() == BO_Assign && node->getLHS()->getType()->isPointerType()) {
            keep(target, pointee_operand(node->getRHS()), *node->getRHS());
        }
        return true;
    }

    auto VisitUnaryOperator(UnaryOperator* node) -> bool {
        if (node->isIncrementDecrementOp()) change(operand_of(node->getSubExpr()), holds(node->getSubExpr()->getType()));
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
        else if (operands.object && method && method->isImplicitObjectMemberFunction()) {
            const auto dispatched = method->isVirtual() && !operands.qualified && !method->hasAttr<FinalAttr>() &&
                !method->getParent()->hasAttr<FinalAttr>();
            const auto& effect = dispatched ? summaries_.without_body(method) : summaries_.of(method);
            if (!effect.known) change(operands.object);
            for (const auto& changed : effect.changes) {
                if (changed.operand == object_operand) change(within(operands.object, changed), changed.owns);
            }
            given(operands.object, effect);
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
        if (lambdas_ > 0 || !node->getRetValue()) return true;
        const auto type = function_.getReturnType();
        const auto found = type->isReferenceType() ? operand_of(node->getRetValue())
            : type->isPointerType()                 ? pointee_operand(node->getRetValue())
                                                    : std::nullopt;
        if (!found || found->depth < 0) return true;
        merge(found->operand == object_operand ? result_.returns_object
                                               : result_.returns_parameters[static_cast<std::size_t>(found->operand)],
              place_of(*found));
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

    // The object of a member function: an owner's members are one place.
    [[nodiscard]] auto this_reach() const -> reach {
        const auto* method = dyn_cast<CXXMethodDecl>(&function_);
        return {object_operand, 0, "", true, method && owner_type(method->getThisType()->getPointeeType())};
    }

    // `field` of the object at `object`.
    static auto field_of(std::optional<reach> object, const FieldDecl& field) -> std::optional<reach> {
        if (!object) return object;
        if (object->depth == 0 && !object->sealed) object->path = join(object->path, field.getName());
        object->sealed = object->sealed || (!field.getType()->isReferenceType() && owner_type(field.getType()));
        return object;
    }

    // What the pointer or reference member `field` of the object at `holder`
    // refers to: a member of that object, when its class says which, else
    // one pointer further.
    auto follow(std::optional<reach> holder, const FieldDecl& field) -> std::optional<reach> {
        const auto pointee = field.getType()->getPointeeType();
        if (holder && holder->depth >= 0 && !holder->sealed) {
            if (const auto& target = summaries_.target(&field)) {
                if (holder->depth == 0) holder->path = join(holder->path, *target);
                holder->sealed = owner_type(pointee);
                return holder;
            }
        }
        return deeper(field_of(holder, field), 1, owner_type(pointee));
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

    // The place in this body of a callee's operand's place.
    auto mapped(const place& value, const FunctionDecl& callee, const call_operands& operands, bool owner = false)
        -> std::optional<reach> {
        if (value.operand == object_operand) return within(operands.object, value, owner);
        const auto index = static_cast<std::size_t>(value.operand);
        if (index >= operands.arguments.size() || index >= callee.getNumParams()) return std::nullopt;
        const auto type = callee.getParamDecl(static_cast<unsigned>(index))->getType();
        if (type->isReferenceType()) return within(operand_of(operands.arguments[index]), value, owner);
        if (!type->isPointerType()) return std::nullopt;
        // A pointer parameter's object is at depth 1; at 0, only a change by
        // ending its object's lifetime is recorded.
        const auto pointee = pointee_operand(operands.arguments[index]);
        if (value.depth == 0) return deeper(pointee, -1);
        auto inner = value;
        --inner.depth;
        return within(pointee, inner, owner);
    }

    // The structure of the object at `found` may change; `owns`: whether
    // that object may own anything, as the owner a place in one is does.
    auto change(const std::optional<reach>& found, bool owns = true) -> void {
        if (!found || found->depth < 0) return;
        auto value = place_of(*found);
        value.owns = owns || found->sealed;
        if (std::ranges::find(result_.changes, value) == result_.changes.end()) result_.changes.push_back(std::move(value));
    }

    // The lifetime of the object at `found` ends, which changes what holds
    // it; an operand's own ending counts as a change to it.
    auto end(const std::optional<reach>& found) -> void { change(deeper(found, -1)); }

    auto store(const std::optional<reach>& into, const std::optional<reach>& from) -> void {
        if (!into || !from || into->depth < 0 || from->depth < 0 || into->operand == from->operand) return;
        auto value = body_effect::store{place_of(*into), place_of(*from)};
        const auto same = [&](const body_effect::store& other) { return other.into == value.into && other.from == value.from; };
        if (std::ranges::none_of(result_.stores, same)) result_.stores.push_back(std::move(value));
    }

    // A pointer that `value` designates or points to, from `from`, stored into `into`.
    auto keep(const std::optional<reach>& into, const std::optional<reach>& from, const Expr& value) -> void {
        if (from) store(into, from);
        else if (!null_pointer(&value)) unknown_store(into);
    }

    // What the object's own pointer and reference members hold, outside an
    // owner, may be other than its stores say.
    auto unknown_store(const std::optional<reach>& into) -> void {
        if (into && into->operand == object_operand && into->depth == 0 && !into->sealed) result_.stores_known = false;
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
            change(operand_of(operands.arguments[index]));
            unknown_store(operand_of(operands.arguments[index]));
        }
    }

    // Each argument passed to a parameter that may change it, and the borrows the callee stores.
    auto pass(const FunctionDecl* callee, const call_operands& operands) -> void {
        const auto& effect = summaries_.of(callee);
        for (std::size_t index = 0; index < operands.arguments.size() && index < callee->getNumParams(); ++index) {
            const auto type = callee->getParamDecl(static_cast<unsigned>(index))->getType();
            if (!effect.known) {
                // Unknown: what a reference binds changes, or what a pointer points to ends.
                if (!writable(type)) continue;
                const auto operand = static_cast<std::int32_t>(index);
                change(mapped({operand, 0, "", true}, *callee, operands));
                unknown_store(mapped({operand, static_cast<std::uint8_t>(type->isPointerType() ? 1 : 0), "", true},
                                     *callee, operands));
                continue;
            }
            for (const auto& changed : effect.changes) {
                if (changed.operand == static_cast<std::int32_t>(index)) {
                    change(mapped(changed, *callee, operands), changed.owns);
                }
            }
        }
        // A borrow of what is not an operand here, as a by-value argument, is not one the effect can say.
        for (const auto& [into, from] : effect.stores) {
            const auto target = mapped(into, *callee, operands);
            if (const auto source = mapped(from, *callee, operands)) store(target, source);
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
        const auto owner = owner_type(type->isPointerType() ? type->getPointeeType() : type);
        if (summary.returns_object) {
            if (const auto found = within(operands.object, *summary.returns_object, owner)) return found;
        }
        for (const auto& value : summary.returns_parameters) {
            if (!value) continue;
            if (const auto found = mapped(*value, *callee, operands, owner)) return found;
        }
        return std::nullopt;
    }

    // The place of the object that `node` designates.
    auto operand_of(const Expr* node, int steps = 0) -> std::optional<reach> {
        node = designated(node);
        if (steps > 8) return std::nullopt;
        if (const auto* member = dyn_cast<MemberExpr>(node)) {
            const auto* field = dyn_cast<FieldDecl>(member->getMemberDecl());
            if (!field) return std::nullopt;
            const auto object = member->isArrow() ? pointee_operand(member->getBase(), steps + 1)
                                                  : operand_of(member->getBase(), steps + 1);
            // A reference member is a pointer that is never null.
            return field->getType()->isReferenceType() ? follow(object, *field) : field_of(object, *field);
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
                return reach{static_cast<std::int32_t>(parameter->getFunctionScopeIndex()), 0, "", true,
                             owner_type(parameter->getType())};
            }
            const auto* init = alias_of(node);
            if (!init) return std::nullopt;
            if (name->getDecl()->getType()->isReferenceType()) return operand_of(init, steps + 1);
            // A local constructed with an operand by non-const reference or
            // pointer may keep it, so it holds the operand's object, one
            // shallower; the local's own members are not the operand's.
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
                found->sealed = true;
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
            // An array's elements are in its member.
            if (cast->getCastKind() == CK_ArrayToPointerDecay) {
                auto found = operand_of(cast->getSubExpr(), steps + 1);
                if (found) {
                    found->depth = std::clamp(found->depth + 1, std::min(found->depth, 0), deepest);
                    found->sealed = owner_type(node->getType()->getPointeeType());
                }
                return found;
            }
            if (cast->getCastKind() == CK_LValueToRValue) node = designated(cast->getSubExpr());
        }
        if (isa<CXXThisExpr>(node)) return this_reach();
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
                return reach{static_cast<std::int32_t>(parameter->getFunctionScopeIndex()), 1, "", true,
                             owner_type(parameter->getType()->getPointeeType())};
            }
            if (const auto* init = alias_of(node); init && node->getType()->isPointerType()) {
                return pointee_operand(init, steps + 1);
            }
        }
        if (const auto* member = dyn_cast<MemberExpr>(node)) {
            if (const auto* field = dyn_cast<FieldDecl>(member->getMemberDecl()); field && field->getType()->isPointerType()) {
                return follow(member->isArrow() ? pointee_operand(member->getBase(), steps + 1)
                                                : operand_of(member->getBase(), steps + 1),
                              *field);
            }
        }
        return node->isGLValue() && node->getType()->isPointerType()
            ? deeper(operand_of(node, steps + 1), 1, owner_type(node->getType()->getPointeeType()))
            : std::nullopt;
    }

    body_summaries& summaries_;
    const FunctionDecl& function_;
    body_effect& result_;
    int lambdas_ = 0;
    // The part of the object each constructor call of an initializer constructs.
    std::map<const CXXConstructExpr*, std::optional<reach>> constructed_;
};

}

auto body_summaries::target(const FieldDecl* field) -> const std::optional<std::string>& {
    if (const auto found = targets_.find(field); found != targets_.end()) return found->second;
    return targets_[field] = stored_target(*field);
}

auto body_summaries::without_body(const FunctionDecl* function) -> const body_effect& {
    const auto* method = dyn_cast_or_null<CXXMethodDecl>(function);
    if (!method || !method->isImplicitObjectMemberFunction() || !method->isConst()) return unknown_;
    if (const auto found = fallbacks_.find(function); found != fallbacks_.end()) return found->second;
    // A const member function changes only its object's mutable owners, and
    // what it is given by non-const reference or pointer.
    auto result = body_effect{};
    result.known = true;
    auto paths = std::vector<std::string>{};
    mutable_owners(method->getParent()->getDefinition(), "", paths);
    for (auto& path : paths) result.changes.push_back({object_operand, 0, std::move(path), true});
    for (unsigned index = 0; index < function->getNumParams(); ++index) {
        if (writable(function->getParamDecl(index)->getType())) {
            result.changes.push_back({static_cast<std::int32_t>(index), 0, "", true});
        }
    }
    result.returns_parameters.resize(function->getNumParams());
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
    body_reader{*this, *definition, result}.TraverseDecl(const_cast<FunctionDecl*>(definition));
    active_.erase(definition);
    return made_[definition] = std::move(result);
}

}
