#include "type_shape.hpp"

#include <clang/AST/Attr.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/TypeLoc.h>

#include <algorithm>
#include <string>
#include <string_view>

namespace cppfrontier {

using namespace clang;

namespace {

// The attribute `A` of `declaration` that the source writes, not one Clang infers.
template <typename A>
auto written_attribute(const Decl* declaration) -> const A* {
    for (const auto* attribute : declaration->specific_attrs<A>()) {
        if (!attribute->isImplicit()) return attribute;
    }
    return nullptr;
}

auto object_lifetimebound(const FunctionDecl* function) -> bool {
    const auto* written = function->getTypeSourceInfo();
    if (!written) return false;
    for (auto value = written->getTypeLoc(); value;) {
        if (auto attributed = value.getAs<AttributedTypeLoc>()) {
            if (const auto* bound = attributed.getAttrAs<LifetimeBoundAttr>(); bound && !bound->isImplicit()) return true;
            value = attributed.getModifiedLoc();
        }
        else break;
    }
    return false;
}

// The declaration that `name`, qualified as `rule_name` spells it, names
// among the translation unit's, or null.
auto named(ASTContext& context, std::string_view name) -> const NamedDecl* {
    const DeclContext* scope = context.getTranslationUnitDecl();
    const NamedDecl* found = nullptr;
    while (scope && !name.empty()) {
        const auto end = name.find("::");
        const auto part = name.substr(0, end);
        name = end == std::string_view::npos ? std::string_view{} : name.substr(end + 2);
        found = nullptr;
        for (const auto* candidate : scope->lookup(DeclarationName{&context.Idents.get(part)})) {
            if (isa<NamespaceDecl, ClassTemplateDecl, CXXRecordDecl, TypedefNameDecl>(candidate)) {
                found = candidate;
                break;
            }
        }
        if (const auto* space = dyn_cast_or_null<NamespaceDecl>(found)) scope = space;
        else if (const auto* pattern = dyn_cast_or_null<ClassTemplateDecl>(found)) {
            scope = pattern->getTemplatedDecl()->getDefinition();
        }
        else if (const auto* record = dyn_cast_or_null<CXXRecordDecl>(found)) scope = record->getDefinition();
        else scope = nullptr;
    }
    return name.empty() ? found : nullptr;
}

}

auto type_shape::held_type(QualType value) -> QualType {
    const auto* specialization = dyn_cast_or_null<ClassTemplateSpecializationDecl>(value->getAsCXXRecordDecl());
    if (!specialization) return value;
    const auto name = specialization->getSpecializedTemplate()->getQualifiedNameAsString();
    const auto& arguments = specialization->getTemplateArgs();
    if ((name != "cpp2::impl::deferred_init" && name != "cpp2::impl::out") || arguments.size() == 0 ||
        arguments[0].getKind() != TemplateArgument::Type) {
        return value;
    }
    return arguments[0].getAsType().getCanonicalType();
}

auto type_shape::attribute(const CXXRecordDecl* record) -> gsl_category {
    if (const auto* definition = record->getDefinition()) record = definition;
    switch (marks(record).kind) {
    case borrow_kind::owner: return gsl_category::owner;
    case borrow_kind::pointer: return gsl_category::pointer;
    case borrow_kind::value: return gsl_category::value;
    case borrow_kind::unset: return gsl_category::none;
    }
    return gsl_category::none;
}

auto type_shape::marks(const NamedDecl* declaration, const CXXRecordDecl* object) -> borrow_marks {
    const auto* function = dyn_cast<FunctionDecl>(declaration);
    // The class of the object a member is called on, when it inherits the member.
    const auto* method = dyn_cast_or_null<CXXMethodDecl>(function);
    if (object) object = object->getDefinition();
    if (!method || !object || object->getCanonicalDecl() == method->getParent()->getCanonicalDecl() ||
        !object->isDerivedFrom(method->getParent())) {
        object = nullptr;
    }
    if (const auto found = marks_.find({declaration, object}); found != marks_.end()) return found->second;
    auto result = borrow_marks{};
    // A specialization's attributes and rule are its pattern's.
    const auto* pattern = declaration;
    if (function) {
        const auto* written = function->getTemplateInstantiationPattern();
        pattern = written ? written : function;
    }
    const auto* record = dyn_cast<CXXRecordDecl>(declaration);
    if (record) {
        if (const auto* definition = record->getDefinition()) record = definition;
        result.kind = written_attribute<OwnerAttr>(record)  ? borrow_kind::owner
            : written_attribute<PointerAttr>(record)        ? borrow_kind::pointer : borrow_kind::unset;
        pattern = record;
    }
    for (const auto* annotation : pattern->specific_attrs<AnnotateAttr>()) {
        static_cast<void>(add_borrow_marking(annotation->getAnnotation(), result));
    }
    if (function) {
        result.this_bound = result.this_bound || object_lifetimebound(function);
        const auto* written = cast<FunctionDecl>(pattern);
        for (unsigned index = 0; index < function->getNumParams(); ++index) {
            if (written_attribute<LifetimeBoundAttr>(function->getParamDecl(index))) result.bound.push_back(index);
            if (index >= written->getNumParams()) continue;
            for (const auto* annotation : written->getParamDecl(index)->specific_attrs<AnnotateAttr>()) {
                auto marks = borrow_marks{};
                if (!add_borrow_marking(annotation->getAnnotation(), marks) && marks.takes_ownership) {
                    result.owning.push_back(index);
                }
            }
        }
    }
    if (rules_) {
        auto parameters = std::vector<std::string>{};
        if (const auto* written = dyn_cast<FunctionDecl>(pattern)) {
            auto policy = PrintingPolicy{context_.getLangOpts()};
            policy.SuppressTagKeyword = true;
            for (const auto* parameter : written->parameters()) parameters.push_back(parameter->getType().getAsString(policy));
        }
        const auto* rule = object
            ? rules_->find(rule_name(object->getQualifiedNameAsString()) + "::" + method->getNameAsString(), parameters)
            : nullptr;
        if (!rule) rule = rules_->find(rule_name(declaration->getQualifiedNameAsString()), parameters);
        if (!rule && record) rule = member_type_rule(record);
        if (rule) {
            const auto& marks = rule->marks;
            if (marks.kind != borrow_kind::unset) result.kind = marks.kind;
            if (marks.effect != borrow_effect::unset) result.effect = marks.effect;
            if (marks.result != borrow_result::unset) result.result = marks.result;
            result.aliasing_index = result.aliasing_index || marks.aliasing_index;
            result.stores_nothing = result.stores_nothing || marks.stores_nothing;
            result.this_bound = result.this_bound || marks.this_bound;
            result.captures = result.captures || marks.captures;
            result.bound.insert(result.bound.end(), marks.bound.begin(), marks.bound.end());
            result.captured.insert(result.captured.end(), marks.captured.begin(), marks.captured.end());
            result.owning.insert(result.owning.end(), marks.owning.begin(), marks.owning.end());
        }
    }
    // `clang::lifetime_capture_by(this)` on the function: on each reference
    // parameter to a pointer or a `gsl::Pointer` class, unless the source
    // marks a parameter.
    if (function && result.captures &&
        std::ranges::none_of(function->parameters(), [](const ParmVarDecl* parameter) {
            return written_attribute<LifetimeCaptureByAttr>(parameter) != nullptr;
        })) {
        for (unsigned index = 0; index < function->getNumParams(); ++index) {
            const auto type = function->getParamDecl(index)->getType();
            if (!type->isReferenceType()) continue;
            const auto referred = type.getNonReferenceType();
            const auto* class_type = referred->getAsCXXRecordDecl();
            if (referred->isPointerType() || (class_type && attribute(class_type) == gsl_category::pointer)) {
                result.captured.push_back(index);
            }
        }
    }
    marks_.emplace(std::pair{declaration, object}, result);
    return result;
}

auto type_shape::member_type_rule(const CXXRecordDecl* record) -> const borrow_rule* {
    if (!rules_) return nullptr;
    if (!member_types_) {
        member_types_.emplace();
        for (const auto& rule : rules_->all()) {
            if (rule.marks.kind == borrow_kind::unset || rule.parameters) continue;
            const auto* member = dyn_cast_or_null<TypedefNameDecl>(named(context_, rule.name));
            if (!member) continue;
            // The class a member type names; a specialization of a class
            // template names the template, and so its every specialization.
            const auto add = [&](QualType type) {
                const auto* target = type->getAsCXXRecordDecl();
                if (const auto* special = type->getAs<TemplateSpecializationType>(); !target && special) {
                    if (const auto* pattern = special->getTemplateName().getAsTemplateDecl()) {
                        target = dyn_cast_or_null<CXXRecordDecl>(pattern->getTemplatedDecl());
                    }
                }
                if (target) member_types_->emplace(target->getCanonicalDecl(), &rule);
            };
            add(member->getUnderlyingType());
            // A member type of a class template that depends on it names a
            // class in each specialization.
            const auto* owner = dyn_cast<CXXRecordDecl>(member->getDeclContext());
            const auto* pattern = owner ? owner->getDescribedClassTemplate() : nullptr;
            if (!pattern) continue;
            for (const auto* specialization : pattern->specializations()) {
                const auto* definition = specialization->getDefinition();
                if (!definition) continue;
                for (const auto* found : definition->lookup(member->getDeclName())) {
                    if (const auto* alias = dyn_cast<TypedefNameDecl>(found)) add(alias->getUnderlyingType());
                }
            }
        }
    }
    const auto find = [&](const CXXRecordDecl* value) -> const borrow_rule* {
        const auto found = member_types_->find(value->getCanonicalDecl());
        return found != member_types_->end() ? found->second : nullptr;
    };
    if (const auto* found = find(record)) return found;
    if (const auto* specialization = dyn_cast<ClassTemplateSpecializationDecl>(record)) {
        return find(specialization->getSpecializedTemplate()->getTemplatedDecl());
    }
    return nullptr;
}

auto type_shape::in_library(const CXXRecordDecl* record) -> bool {
    const auto* context = record->getDeclContext()->getEnclosingNamespaceContext();
    while (const auto* space = dyn_cast_or_null<NamespaceDecl>(context)) {
        if (isa<TranslationUnitDecl>(space->getParent()->getEnclosingNamespaceContext())) {
            const auto name = space->getName();
            return name == "std" || name == "__gnu_cxx";
        }
        context = space->getParent()->getEnclosingNamespaceContext();
    }
    return false;
}

auto type_shape::range_view(const CXXRecordDecl* record) -> bool {
    const auto name = record->getName();
    return name.ends_with("_view") && name != "owning_view" && name != "basic_string_view";
}

auto type_shape::library_view(const CXXRecordDecl* record) -> bool {
    const auto name = record->getName();
    return attribute(record) == gsl_category::pointer || iterator(record) || name == "basic_string_view" ||
        name == "span" || name == "reference_wrapper" || name == "initializer_list" || name == "subrange";
}

auto type_shape::iterator(const CXXRecordDecl* record) -> bool {
    if (!record || !record->hasDefinition()) return false;
    record = record->getDefinition();
    auto& names = context_.DeclarationNames;
    return !record->lookup(DeclarationName{&context_.Idents.get("iterator_category")}).empty() ||
        (has_method(record, names.getCXXOperatorName(OO_Star), 0) &&
         has_method(record, names.getCXXOperatorName(OO_PlusPlus), -1));
}

auto type_shape::has_method(const CXXRecordDecl* record, DeclarationName name, int arity) -> bool {
    if (!record || !record->hasDefinition()) return false;
    record = record->getDefinition();
    for (const auto* found : record->lookup(name)) {
        if (const auto* shadow = dyn_cast<UsingShadowDecl>(found)) found = shadow->getTargetDecl();
        const auto* function = dyn_cast<FunctionDecl>(found);
        if (const auto* pattern = dyn_cast<FunctionTemplateDecl>(found)) function = pattern->getTemplatedDecl();
        if (function && (arity < 0 || function->getNumParams() == static_cast<unsigned>(arity))) return true;
    }
    return std::ranges::any_of(record->bases(), [&](const CXXBaseSpecifier& base) {
        return base.getAccessSpecifier() == AS_public && !base.getType()->isDependentType() &&
            has_method(base.getType()->getAsCXXRecordDecl(), name, arity);
    });
}

auto type_shape::type_arguments(QualType value) -> std::vector<QualType> {
    auto result = std::vector<QualType>{};
    const auto* specialization = dyn_cast_or_null<ClassTemplateSpecializationDecl>(value->getAsCXXRecordDecl());
    if (!specialization) return result;
    const auto add = [&](const TemplateArgument& argument) {
        if (argument.getKind() == TemplateArgument::Type) result.push_back(argument.getAsType().getCanonicalType());
    };
    for (const auto& argument : specialization->getTemplateArgs().asArray()) {
        if (argument.getKind() == TemplateArgument::Pack) {
            for (const auto& element : argument.pack_elements()) add(element);
        }
        else add(argument);
    }
    return result;
}

auto type_shape::refers(QualType value, bool erased) -> bool {
    if (value.isNull() || value->isDependentType()) return false;
    value = value.getCanonicalType();
    // A type reached again through its own parts, as `Node` through its
    // `std::vector<Node>`, refers to nothing more than it does already.
    const auto step = chain<const Type*>::step{refers_, value.getTypePtr()};
    if (!step.entered()) return false;
    if (value->isReferenceType()) return true;
    value = held_type(value);
    if (value->isFunctionPointerType() || value->isMemberPointerType()) return false;
    if (value->isPointerType()) return true;
    if (const auto* array = context_.getAsArrayType(value)) return refers(array->getElementType(), erased);
    const auto* record = value->getAsCXXRecordDecl();
    if (!record || !record->hasDefinition()) return false;
    record = record->getDefinition();
    const auto attribute = this->attribute(record);
    if (attribute == gsl_category::pointer) return true;
    if (attribute == gsl_category::value) return false;
    const auto fields = [&] {
        const auto refers = [&](QualType part) { return this->refers(part, erased); };
        return std::ranges::any_of(record->bases(), [&](const CXXBaseSpecifier& base) { return refers(base.getType()); }) ||
            std::ranges::any_of(record->fields(), [&](const FieldDecl* field) { return refers(field->getType()); });
    };
    if (in_library(record)) {
        const auto name = record->getName();
        if (library_view(record)) return true;
        if (name == "unique_ptr" || name == "shared_ptr") return false;
        if (name == "function" || name == "move_only_function" || name == "copyable_function" || name == "any") {
            return erased;
        }
        if (range_view(record)) return fields();
        return std::ranges::any_of(type_arguments(value),
                                   [&](QualType argument) { return refers(argument, erased); });
    }
    if (attribute == gsl_category::owner) {
        return std::ranges::any_of(type_arguments(value),
                                   [&](QualType argument) { return refers(argument, erased); });
    }
    return fields();
}

}
