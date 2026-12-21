#include "type_shape.hpp"

#include <clang/AST/Attr.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/TypeLoc.h>

#include <algorithm>
#include <string>

namespace cppfrontier {

using namespace clang;

namespace {

auto object_lifetimebound(const FunctionDecl* function) -> bool {
    const auto* written = function->getTypeSourceInfo();
    if (!written) return false;
    for (auto value = written->getTypeLoc(); value;) {
        if (auto attributed = value.getAs<AttributedTypeLoc>()) {
            if (attributed.getAttrAs<LifetimeBoundAttr>()) return true;
            value = attributed.getModifiedLoc();
        }
        else break;
    }
    return false;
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

auto type_shape::marks(const NamedDecl* declaration) -> borrow_marks {
    if (const auto found = marks_.find(declaration); found != marks_.end()) return found->second;
    auto result = borrow_marks{};
    const auto* function = dyn_cast<FunctionDecl>(declaration);
    // A specialization's attributes and rule are its pattern's.
    const auto* pattern = declaration;
    if (function) {
        const auto* written = function->getTemplateInstantiationPattern();
        pattern = written ? written : function;
    }
    if (const auto* record = dyn_cast<CXXRecordDecl>(declaration)) {
        if (const auto* definition = record->getDefinition()) record = definition;
        result.kind = record->hasAttr<OwnerAttr>() ? borrow_kind::owner
            : record->hasAttr<PointerAttr>()       ? borrow_kind::pointer : borrow_kind::unset;
        pattern = record;
    }
    for (const auto* annotation : pattern->specific_attrs<AnnotateAttr>()) {
        static_cast<void>(add_borrow_marking(annotation->getAnnotation(), result));
    }
    if (function) {
        result.this_bound = result.this_bound || object_lifetimebound(function);
        const auto* written = cast<FunctionDecl>(pattern);
        for (unsigned index = 0; index < function->getNumParams(); ++index) {
            if (function->getParamDecl(index)->hasAttr<LifetimeBoundAttr>()) result.bound.push_back(index);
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
        if (const auto* rule = rules_->find(rule_name(declaration->getQualifiedNameAsString()), parameters)) {
            const auto& marks = rule->marks;
            if (marks.kind != borrow_kind::unset) result.kind = marks.kind;
            if (marks.effect != borrow_effect::unset) result.effect = marks.effect;
            if (marks.result != borrow_result::unset) result.result = marks.result;
            result.aliasing_index = result.aliasing_index || marks.aliasing_index;
            result.this_bound = result.this_bound || marks.this_bound;
            result.bound.insert(result.bound.end(), marks.bound.begin(), marks.bound.end());
            result.owning.insert(result.owning.end(), marks.owning.begin(), marks.owning.end());
        }
    }
    marks_.emplace(declaration, result);
    return result;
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
    return record->hasAttr<PointerAttr>() || name.contains("iterator") || name == "basic_string_view" ||
        name == "span" || name == "reference_wrapper" || name == "initializer_list" || name == "subrange";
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

auto type_shape::refers(QualType value, bool erased, int depth) -> bool {
    if (value.isNull() || value->isDependentType() || depth > 8) return false;
    value = value.getCanonicalType();
    if (value->isReferenceType()) return true;
    value = held_type(value);
    if (value->isFunctionPointerType() || value->isMemberPointerType()) return false;
    if (value->isPointerType()) return true;
    if (const auto* array = context_.getAsArrayType(value)) return refers(array->getElementType(), erased, depth + 1);
    const auto* record = value->getAsCXXRecordDecl();
    if (!record || !record->hasDefinition()) return false;
    record = record->getDefinition();
    const auto attribute = this->attribute(record);
    if (attribute == gsl_category::pointer) return true;
    if (attribute == gsl_category::value) return false;
    const auto fields = [&] {
        const auto refers = [&](QualType part) { return this->refers(part, erased, depth + 1); };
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
                                   [&](QualType argument) { return refers(argument, erased, depth + 1); });
    }
    if (attribute == gsl_category::owner) {
        return std::ranges::any_of(type_arguments(value),
                                   [&](QualType argument) { return refers(argument, erased, depth + 1); });
    }
    return fields();
}

}
