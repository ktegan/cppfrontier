#include "fact_interner.hpp"

#include "body_summary.hpp"
#include "type_printer.hpp"

#include <clang/AST/Attr.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/ExprCXX.h>
#include <clang/AST/StmtCXX.h>

#include <algorithm>
#include <tuple>

namespace cppfrontier {

using namespace clang;

namespace {

// The member that a structured binding names.
auto element_of(const BindingDecl* binding) -> std::string {
    if (const auto* member = dyn_cast_or_null<MemberExpr>(idioms::strip(binding->getBinding()))) {
        return member->getMemberDecl()->getNameAsString();
    }
    const auto* whole = dyn_cast_or_null<VarDecl>(binding->getDecomposedDecl());
    if (whole == nullptr) return {};
    const auto names = cast<DecompositionDecl>(whole)->bindings();
    const auto index = std::ranges::find(names, binding) - names.begin();
    const auto* record = whole->getType().getNonReferenceType()->getAsCXXRecordDecl();
    if (record && record->isInStdNamespace() && record->getIdentifier() && record->getName() == "pair") {
        return index == 0 ? "first" : "second";
    }
    return "get<" + std::to_string(index) + ">";
}

}

auto passing_of(const ParmVarDecl* parameter) -> passing {
    auto written = parameter->getOriginalType();
    // A pack's parameters are each passed as its pattern says.
    if (const auto* pack = written->getAs<PackExpansionType>()) written = pack->getPattern();
    if (const auto* alias = written->getAs<TemplateSpecializationType>(); alias && alias->isTypeAlias()) {
        if (const auto* pattern = alias->getTemplateName().getAsTemplateDecl(); pattern && pattern->getIdentifier()) {
            const auto name = pattern->getName();
            if (name == "in" || name == "in_ref") return passing::in;
        }
    }
    if (const auto* record = written.getCanonicalType()->getAsCXXRecordDecl(); record && record->getIdentifier() &&
        record->getName() == "out" && isa<ClassTemplateSpecializationDecl>(record)) {
        return passing::out;
    }
    if (const auto* reference = written->getAs<LValueReferenceType>()) {
        return reference->getPointeeType().isConstQualified() ? passing::in : passing::inout;
    }
    if (const auto* reference = written->getAs<RValueReferenceType>()) {
        const auto pointee = reference->getPointeeType();
        if (!pointee.hasLocalQualifiers() &&
            (isa<TemplateTypeParmType>(pointee.getTypePtr()) || isa<SubstTemplateTypeParmType>(pointee.getTypePtr()) ||
             pointee->getContainedAutoType())) {
            return passing::forward;
        }
        return passing::move;
    }
    return passing::copy;
}

auto enumeration_range(const EnumType& type, const ASTContext& context)
    -> std::optional<std::pair<std::uint32_t, bool>> {
    const auto* definition = type.getDecl()->getDefinition();
    if (definition == nullptr) return std::nullopt;
    if (definition->isFixed()) {
        const auto underlying = definition->getIntegerType();
        return std::pair{static_cast<std::uint32_t>(context.getIntWidth(underlying)),
                         underlying->isSignedIntegerType()};
    }
    const auto negative = definition->getNumNegativeBits();
    const auto positive = definition->getNumPositiveBits();
    return std::pair{negative > 0 ? std::max(negative, positive + 1) : positive, negative > 0};
}

auto cpp2_qualified(const NamedDecl* declaration) -> std::string {
    auto name = declaration->getQualifiedNameAsString();
    for (auto at = name.find("cpp2::impl::"); at != std::string::npos; at = name.find("cpp2::impl::")) {
        name.replace(at, 12, "cpp2::");
    }
    return name;
}

auto fact_interner::names_iterator(QualType value) -> bool {
    for (auto type = value.getNonReferenceType(); !type.isNull();) {
        if (const auto* alias = type->getAs<TypedefType>()) {
            const auto* named = alias->getDecl()->getCanonicalDecl();
            if (const auto* record = dyn_cast<CXXRecordDecl>(named->getDeclContext())) {
                for (const auto* found : record->lookup(DeclarationName{&context_.Idents.get("begin")})) {
                    const auto* method = dyn_cast<CXXMethodDecl>(found);
                    const auto* returned = method ? method->getReturnType()->getAs<TypedefType>() : nullptr;
                    if (returned && returned->getDecl()->getCanonicalDecl() == named) return true;
                }
            }
            type = alias->desugar();
        }
        else return false;
    }
    return false;
}

auto fact_interner::ownership_of(QualType value) -> ownership {
    if (value.isNull() || value->isDependentType()) return ownership::unknown;
    value = value.getCanonicalType().getNonReferenceType();
    if (value->isPointerType() || value->isMemberPointerType() || value->isNullPtrType()) return ownership::pointer;
    if (value->isScalarType()) return ownership::value;
    if (const auto* array = context_.getAsArrayType(value)) return ownership_of(array->getElementType());
    const auto* record = value->getAsCXXRecordDecl();
    if (!record || !record->hasDefinition() || record->isLambda()) return ownership::unknown;
    const auto attribute = shapes_.attribute(record);
    if (attribute == gsl_category::owner) return ownership::owner;
    if (attribute == gsl_category::pointer) return ownership::pointer;
    auto result = ownership::value;
    const auto join = [&](ownership part) {
        if (part == ownership::pointer || part == ownership::unknown) result = ownership::unknown;
        else if (part == ownership::owner && result == ownership::value) result = ownership::owner;
    };
    for (const auto& base : record->getDefinition()->bases()) join(ownership_of(base.getType()));
    for (const auto* field : record->getDefinition()->fields()) {
        join(field->getType()->isReferenceType() ? ownership::pointer : ownership_of(field->getType()));
    }
    return result;
}

auto fact_interner::type_ref_of(QualType value) -> std::optional<type_ref> {
    if (value.isNull()) return std::nullopt;
    const auto key = value.getAsOpaquePtr();
    if (const auto found = types_.find(key); found != types_.end()) return found->second;
    auto entry = clang_facts::type_entry{};
    entry.info.cpp2 = cpp2_type_name(value, context_);
    auto policy = PrintingPolicy{context_.getLangOpts()};
    policy.SuppressTagKeyword = true;
    entry.info.cpp1 = value.getAsString(policy);
    const auto canonical = value.getCanonicalType();
    entry.canonical = canonical.getAsString(policy);
    entry.info.dependent = value->isDependentType();
    entry.info.reference = canonical->isReferenceType();
    const auto object = type_shape::held_type(canonical.getNonReferenceType());
    entry.info.scalar = object->isScalarType();
    entry.info.integral = object->isIntegralOrEnumerationType() && !object->isEnumeralType();
    entry.info.is_signed = object->isSignedIntegerOrEnumerationType();
    entry.info.pointer = object->isAnyPointerType();
    entry.info.iterator = entry.info.pointer && names_iterator(value);
    entry.info.is_const = object.isConstQualified();
    entry.info.array = object->isArrayType();
    entry.info.floating = object->isRealFloatingType();
    entry.info.boolean = object->isBooleanType();
    entry.info.plain_char = object->isSpecificBuiltinType(BuiltinType::Char_S) ||
        object->isSpecificBuiltinType(BuiltinType::Char_U);
    if (const auto* builtin = dyn_cast<BuiltinType>(object.getTypePtr());
        builtin && (builtin->isInteger() || builtin->isFloatingPoint())) {
        entry.info.bits = entry.info.boolean ? 1 : static_cast<std::uint32_t>(context_.getTypeSize(object));
    }
    if (const auto* tag = object->getAsTagDecl()) entry.info.declaration = decl_ref_of(tag);
    if (const auto* enumeration = object->getAs<EnumType>()) {
        if (const auto range = enumeration_range(*enumeration, context_)) {
            std::tie(entry.info.enumeration_bits, entry.info.enumeration_signed) = *range;
        }
    }
    entry.owns = ownership_of(value);
    entry.unqualified = canonical.getUnqualifiedType().getAsString(policy);
    entry.clang_type = key;
    if (const auto* record = canonical.getNonReferenceType()->getAsCXXRecordDecl(); record && !record->isLambda()) {
        entry.class_key = canonical.getNonReferenceType().getUnqualifiedType().getAsString(policy);
    }
    entry.info.refers = shapes_.refers(canonical);
    entry.info.may_refer = shapes_.refers(canonical, true);
    entry.info.holds = holds_of(object);
    if (const auto* record = object->getAsCXXRecordDecl()) {
        entry.info.captures_this = record->isLambda() && !record->isDependentContext() &&
            std::ranges::any_of(record->captures(), &LambdaCapture::capturesThis);
        entry.info.attribute = shapes_.attribute(record);
        entry.info.erases = shapes_.marks(record).erases;
        entry.info.runs = shapes_.marks(record).runs;
        if (const auto* definition = record->getDefinition(); definition && !definition->isDependentContext()) {
            definition->forallBases([&](const CXXRecordDecl* base) {
                if (const auto declared = decl_ref_of(base)) entry.info.bases.push_back(*declared);
                return true;
            });
        }
        entry.info.owner = entry.info.attribute == gsl_category::owner;
        entry.info.inferred = shapes_.inferred(record);
        entry.info.handle = (entry.info.owner || entry.info.inferred == gsl_category::owner) && shapes_.handle(record);
    }
    result_.types_.push_back(std::move(entry));
    const auto reference = static_cast<type_ref>(result_.types_.size() - 1);
    types_.emplace(key, reference);
    // The type arguments and elements may name this type again.
    auto arguments = std::vector<type_ref>{};
    for (const auto argument : type_shape::type_arguments(object)) {
        if (const auto found = type_ref_of(argument)) arguments.push_back(*found);
    }
    auto elements = std::vector<type_ref>{};
    for (const auto element : elements_of(object)) {
        if (const auto found = type_ref_of(element)) elements.push_back(*found);
    }
    auto pointee = std::optional<type_ref>{};
    if (canonical->isReferenceType()) pointee = type_ref_of(canonical.getNonReferenceType());
    else if (object->isPointerType() && !object->isFunctionPointerType()) pointee = type_ref_of(object->getPointeeType());
    result_.types_[reference].info.arguments = std::move(arguments);
    result_.types_[reference].info.elements = std::move(elements);
    result_.types_[reference].info.pointee = pointee;
    return reference;
}

auto fact_interner::note_overrider(const CXXMethodDecl* method, const CXXMethodDecl* overrider) -> void {
    for (const auto* overridden : method->overridden_methods()) {
        auto& found = overriders_[overridden->getCanonicalDecl()];
        const auto* canonical = overrider->getCanonicalDecl();
        if (std::ranges::find(found, canonical, &std::pair<const FunctionDecl*, decl_ref>::first) != found.end()) continue;
        found.emplace_back(canonical, *decl_ref_of(overrider));
        note_overrider(overridden, overrider);
    }
}

auto fact_interner::elements_of(QualType value) -> std::vector<QualType> {
    auto result = std::vector<QualType>{};
    const auto* record = value->getAsCXXRecordDecl();
    if (!record || !record->hasDefinition() || value->isDependentType()) return result;
    record = record->getDefinition();
    if (type_shape::in_library(record)) {
        const auto name = record->getName();
        if (name == "pair" || name == "tuple") return type_shape::type_arguments(value);
        return result;
    }
    if (!record->isAggregate()) return result;
    for (const auto& base : record->bases()) result.push_back(base.getType().getCanonicalType());
    for (const auto* field : record->fields()) {
        if (!field->isUnnamedBitField()) result.push_back(field->getType().getCanonicalType());
    }
    return result;
}

auto fact_interner::holds_of(QualType value) -> bool {
    if (value.isNull() || value->isDependentType()) return false;
    value = type_shape::held_type(value.getCanonicalType());
    if (const auto* array = context_.getAsArrayType(value)) {
        const auto element = array->getElementType();
        return element->isScalarType() ? !element->isPointerType() : holds_of(element);
    }
    const auto* record = value->getAsCXXRecordDecl();
    if (!record || !record->hasDefinition() || record->isLambda()) return false;
    record = record->getDefinition();
    const auto attribute = shapes_.attribute(record);
    if (attribute == gsl_category::owner || attribute == gsl_category::value) return true;
    if (attribute == gsl_category::pointer) return false;
    if (shapes_.inferred(record) == gsl_category::owner) return true;
    if (type_shape::in_library(record) && !shapes_.iterator(record) && !type_shape::range(record)) return true;
    return std::ranges::any_of(record->bases(), [&](const CXXBaseSpecifier& base) { return holds_of(base.getType()); }) ||
        std::ranges::any_of(record->fields(), [&](const FieldDecl* field) {
            return !field->getType()->isReferenceType() && holds_of(field->getType());
        });
}

auto fact_interner::decl_ref_of(const Decl* declaration) -> std::optional<decl_ref> {
    if (!declaration) return std::nullopt;
    if (const auto* parameter = dyn_cast<ParmVarDecl>(declaration)) {
        if (const auto* function = dyn_cast_or_null<FunctionDecl>(parameter->getDeclContext())) {
            const auto* definition = function->getDefinition();
            const auto index = parameter->getFunctionScopeIndex();
            if (definition && index < definition->getNumParams()) declaration = definition->getParamDecl(index);
        }
    }
    else declaration = declaration->getCanonicalDecl();
    if (const auto found = decls_.find(declaration); found != decls_.end()) return found->second;
    auto entry = decl_info{};
    const auto* named = dyn_cast<NamedDecl>(declaration);
    entry.qualified_name = named ? cpp2_qualified(named) : declaration->getDeclKindName();
    auto location = declaration->getLocation();
    if (const auto* function = dyn_cast<FunctionDecl>(declaration); function && function->getDefinition()) {
        location = function->getDefinition()->getLocation();
    }
    // A static member defined after its class, as an `@enum`'s value.
    if (const auto* variable = dyn_cast<VarDecl>(declaration);
        variable && variable->isStaticDataMember() && variable->getDefinition()) {
        location = variable->getDefinition()->getLocation();
    }
    const auto presumed = sources_.getPresumedLoc(sources_.getExpansionLoc(location));
    if (presumed.isValid()) {
        entry.file = presumed.getFilename();
        entry.line = presumed.getLine();
    }
    if (const auto* parent = dyn_cast<TagDecl>(declaration->getDeclContext())) entry.parent = decl_ref_of(parent);
    entry.field = isa<FieldDecl>(declaration);
    if (const auto* variable = dyn_cast<VarDecl>(declaration)) entry.global = variable->hasGlobalStorage();
    if (const auto* bound = dyn_cast<BindingDecl>(declaration)) entry.element = element_of(bound);
    if (const auto at = offsets_.offset(location)) declarations_.emplace_back(result_.decls_.size(), *at);
    result_.decls_.push_back(std::move(entry));
    const auto reference = static_cast<decl_ref>(result_.decls_.size() - 1);
    decls_.emplace(declaration, reference);
    return reference;
}

auto fact_interner::value_type_of(const CXXRecordDecl* record) -> std::optional<type_ref> {
    if (record == nullptr || !record->hasDefinition()) return std::nullopt;
    record = record->getDefinition();
    for (const auto* found : record->lookup(&context_.Idents.get("value_type"))) {
        if (const auto* alias = dyn_cast<TypedefNameDecl>(found)) return type_ref_of(alias->getUnderlyingType());
    }
    for (const auto& base : record->bases()) {
        if (auto found = value_type_of(base.getType()->getAsCXXRecordDecl())) return found;
    }
    return std::nullopt;
}

auto fact_interner::item_type_of(const CXXRecordDecl* range) -> std::optional<type_ref> {
    if (auto found = value_type_of(range)) return found;
    if (range == nullptr || !range->hasDefinition()) return std::nullopt;
    for (const auto* found : range->getDefinition()->lookup(&context_.Idents.get("begin"))) {
        const auto* begin = dyn_cast<CXXMethodDecl>(found);
        if (begin == nullptr || begin->getNumParams() != 0 || begin->getReturnType()->isUndeducedType()) continue;
        const auto iterator = begin->getReturnType();
        if (iterator->isPointerType()) return type_ref_of(iterator->getPointeeType());
        if (auto item = value_type_of(iterator->getAsCXXRecordDecl())) return item;
    }
    return std::nullopt;
}

auto fact_interner::callee_of(const FunctionDecl* function, bool member, std::optional<idioms::ufcs_decoder::form> how,
               const Expr* object) -> std::uint32_t {
    auto value = callee_info{};
    value.function = *decl_ref_of(function);
    value.member = member;
    if (how) value.member = *how == idioms::ufcs_decoder::form::member;
    const auto* pattern = function->getTemplateInstantiationPattern();
    for (unsigned index = 0; index < function->getNumParams(); ++index) {
        const auto* parameter = function->getParamDecl(index);
        const auto* written = parameter;
        // A pack's parameters are each passed as the pack is.
        if (pattern && pattern->getNumParams() > 0) {
            written = pattern->getParamDecl(std::min(index, pattern->getNumParams() - 1));
            if (index >= pattern->getNumParams() || written->isParameterPack()) {
                written = pattern->getParamDecl(pattern->getNumParams() - 1);
            }
        }
        value.parameters.push_back({.how = passing_of(written), .type = *type_ref_of(parameter->getType())});
    }
    // A rule names the class of the object the call is on, which may inherit the member.
    const auto* object_class = [&]() -> const CXXRecordDecl* {
        if (!object) return nullptr;
        const auto type = object->IgnoreParenImpCasts()->getType();
        return type->isPointerType() ? type->getPointeeType()->getAsCXXRecordDecl() : type->getAsCXXRecordDecl();
    }();
    const auto marks = shapes_.marks(function, object_class);
    const auto mark = [&](const auto& indexes, bool parameter_info::* marked) {
        for (const auto index : indexes) {
            if (index < value.parameters.size()) value.parameters[index].*marked = true;
        }
    };
    mark(marks.bound, &parameter_info::lifetimebound);
    mark(marks.owning, &parameter_info::takes_ownership);
    mark(marks.reinitialized, &parameter_info::reinitializes);
    value.object_lifetimebound = marks.this_bound;
    value.reinitializes_object = marks.reinitializes_this;
    value.finishes_object = marks.finishes;
    const auto* method = dyn_cast<CXXMethodDecl>(function);
    const auto implicit_object = method && method->isImplicitObjectMemberFunction();
    for (unsigned index = 0; index < value.parameters.size(); ++index) {
        auto& captures = value.parameters[index].captured_by;
        const auto by_object = [&] {
            if (std::ranges::find(captures, parameter_info::captured_by_object) == captures.end()) {
                captures.push_back(parameter_info::captured_by_object);
            }
        };
        if (implicit_object && std::ranges::find(marks.captured, index) != marks.captured.end()) by_object();
        // Clang's own markings are not read: the default borrow rules write them.
        const auto* capture = function->getParamDecl(index)->getAttr<LifetimeCaptureByAttr>();
        if (!capture || capture->isImplicit()) continue;
        // In a member function, 0 is the object and n the parameter n - 1.
        for (const auto by : capture->params()) {
            if (implicit_object && by == LifetimeCaptureByAttr::This) by_object();
            else if (by >= (implicit_object ? 1 : 0)) captures.push_back(by - (implicit_object ? 1 : 0));
        }
    }
    // A forwarding parameter of a member a rule marks as a whole makes an
    // element of the object from its argument, unless the source marks a parameter.
    const auto written = std::ranges::any_of(function->parameters(), [](const ParmVarDecl* parameter) {
        const auto* capture = parameter->getAttr<LifetimeCaptureByAttr>();
        return capture != nullptr && !capture->isImplicit();
    });
    const auto* keeps = object_class == nullptr && isa<CXXConstructorDecl>(function) ? method->getParent() : object_class;
    const auto element = implicit_object && marks.captures && !written ? value_type_of(keeps) : std::nullopt;
    for (unsigned index = 0; element && index < value.parameters.size(); ++index) {
        auto& parameter = value.parameters[index];
        const auto type = function->getParamDecl(index)->getType();
        const auto* given = type.getNonReferenceType()->getAsCXXRecordDecl();
        const auto forwards = parameter.how == passing::forward;
        // An iterator that a member template takes, or a range that one forwards.
        const auto items = type->isPointerType() ? type_ref_of(type->getPointeeType())
            : forwards && !(given && type_shape::range(given)) ? std::nullopt
            : forwards                                                      ? item_type_of(given) : value_type_of(given);
        const auto iterates = !type->isReferenceType() && function->getPrimaryTemplate() != nullptr && items.has_value();
        if (!forwards && !iterates) continue;
        if (parameter.captured_by.empty()) parameter.captured_by.push_back(parameter_info::captured_by_object);
        parameter.captured_as = element;
        parameter.captured_elements = items && result_.types_[*items].info.may_refer &&
            (iterates || type_ref_of(type.getNonReferenceType().getUnqualifiedType()) != element);
    }
    value.invalidates = marks.effect == borrow_effect::lifetime_const ? invalidation::none
        : marks.effect == borrow_effect::keeps_addresses              ? invalidation::positions
        : marks.effect == borrow_effect::keeps_handles                ? invalidation::moves
        : marks.effect == borrow_effect::invalidates                  ? invalidation::all
                                                                      : invalidation::derived;
    value.result = marks.result == borrow_result::positions ? result_borrow::positions
        : marks.result == borrow_result::addresses          ? result_borrow::addresses
        : marks.result == borrow_result::nothing            ? result_borrow::nothing
                                                            : result_borrow::derived;
    value.aliasing_index = marks.aliasing_index;
    if (const auto* constructor = dyn_cast<CXXConstructorDecl>(function)) {
        value.constructor = true;
        for (unsigned index = 0; index < constructor->getNumParams(); ++index) {
            value.parameters[index].may_keep = may_keep(shapes_, *constructor, index);
        }
    }
    const FunctionDecl* definition = nullptr;
    value.coroutine = function->hasBody(definition) && isa_and_nonnull<CoroutineBodyStmt>(definition->getBody());
    value.pure = function->isPureVirtual();
    if (implicit_object && !value.constructor) {
        value.object = method->isConst() ? passing::in
            : method->getRefQualifier() == RQ_RValue ? passing::move : passing::inout;
        value.dispatched = dispatches(*method, object);
        if (value.dispatched) {
            const auto* parent = method->getParent();
            value.overriders_known = method->hasAttr<FinalAttr>() || parent->hasAttr<FinalAttr>() ||
                offsets_.base_of(sources_.getFileID(sources_.getExpansionLoc(parent->getLocation()))) == 0u;
            dispatched_.emplace_back(result_.callees_.size(), method->getCanonicalDecl());
        }
    }
    // Filled in when the callee's Cpp2 declaration is placed.
    callee_functions_.push_back({result_.callees_.size(), value.function, function->getCanonicalDecl()});
    result_.functions_.emplace(value.function, function);
    result_.callees_.push_back(std::move(value));
    return static_cast<std::uint32_t>(result_.callees_.size() - 1);
}

auto fact_interner::place(const std::function<std::optional<cpp2_ref>(std::uint32_t)>& owner,
                          const std::function<context_id(const FunctionDecl*)>& context_of) -> void {
    for (const auto& [index, at] : declarations_) result_.decls_[index].cpp2 = owner(at);
    for (const auto& [index, function, declaration] : callee_functions_) {
        result_.callees_[index].cpp2_declaration = result_.decls_[function].cpp2;
        result_.callees_[index].context = context_of(declaration);
    }
    for (const auto& [index, method] : dispatched_) {
        const auto found = overriders_.find(method);
        if (found == overriders_.end()) continue;
        for (const auto& [overrider, reference] : found->second) {
            result_.callees_[index].overriders.push_back({result_.decls_[reference].cpp2, context_of(overrider)});
        }
    }
}

}
