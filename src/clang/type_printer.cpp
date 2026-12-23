#include "type_printer.hpp"

#include <clang/AST/DeclTemplate.h>
#include <clang/AST/ExprCXX.h>
#include <clang/AST/PrettyPrinter.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/raw_ostream.h>

#include <map>
#include <string_view>

namespace cppfrontier {

namespace {

using namespace clang;

auto printing_policy(const ASTContext& context) -> PrintingPolicy {
    auto policy = PrintingPolicy{context.getLangOpts()};
    policy.SuppressTagKeyword = true;
    policy.SuppressUnwrittenScope = true;
    policy.Bool = true;
    return policy;
}

auto replace_all(std::string text, std::string_view from, std::string_view to) -> std::string {
    for (auto at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
    }
    return text;
}

// Whether a part of the qualified name `name` is reserved to the implementation.
auto reserved(std::string_view name) -> bool {
    for (std::size_t at = 0; at < name.size();) {
        const auto end = std::min(name.find("::", at), name.size());
        const auto part = name.substr(at, end - at);
        if (part.starts_with("__") ||
            (part.size() > 1 && part[0] == '_' && std::isupper(static_cast<unsigned char>(part[1])))) {
            return true;
        }
        at = end + 2;
    }
    return false;
}

auto qualified(const NamedDecl* declaration, const ASTContext& context) -> std::string {
    auto text = std::string{};
    auto stream = llvm::raw_string_ostream{text};
    declaration->printQualifiedName(stream, printing_policy(context));
    return replace_all(text, "cpp2::impl::", "cpp2::");
}

// The Cpp2 name of a fixed-width integer alias, such as `std::int64_t`.
auto fixed_width(std::string_view name) -> std::string {
    static const auto names = std::map<std::string_view, std::string_view>{
        {"int8_t", "i8"}, {"int16_t", "i16"}, {"int32_t", "i32"}, {"int64_t", "i64"},
        {"uint8_t", "u8"}, {"uint16_t", "u16"}, {"uint32_t", "u32"}, {"uint64_t", "u64"},
        {"i8", "i8"}, {"i16", "i16"}, {"i32", "i32"}, {"i64", "i64"},
        {"u8", "u8"}, {"u16", "u16"}, {"u32", "u32"}, {"u64", "u64"}};
    auto bare = name;
    for (const auto prefix : {std::string_view{"std::"}, std::string_view{"cpp2::"}}) {
        if (bare.starts_with(prefix)) bare.remove_prefix(prefix.size());
    }
    const auto found = names.find(bare);
    if (found == names.end()) return {};
    // `i8` and the others are Cpp2's own names only in namespace cpp2.
    if (bare.size() <= 3 && !name.starts_with("cpp2::")) return {};
    return std::string{found->second};
}

class printer final {
public:
    explicit printer(const ASTContext& context) : context_{context}, policy_{printing_policy(context)} {}

    auto type(QualType value) -> std::string {
        if (value.isNull()) return {};
        const auto qualifiers = value.getLocalQualifiers();
        if (qualifiers.hasConst() || qualifiers.hasVolatile()) {
            auto prefix = std::string{qualifiers.hasConst() ? "const " : ""};
            if (qualifiers.hasVolatile()) prefix += "volatile ";
            return prefix + type(QualType{value.getTypePtr(), 0});
        }
        const auto* node = value.getTypePtr();
        if (const auto* alias = dyn_cast<TemplateSpecializationType>(node)) return specialization(alias);
        if (const auto* elaborated = dyn_cast<ElaboratedType>(node)) return type(elaborated->getNamedType());
        if (const auto* typedef_type = dyn_cast<TypedefType>(node)) {
            const auto name = qualified(typedef_type->getDecl(), context_);
            if (auto cpp2 = fixed_width(name); !cpp2.empty()) return cpp2;
            const auto* owner = typedef_type->getDecl()->getDeclContext();
            // A standard template's member alias, such as `std::remove_reference<T>::type`.
            const auto standard_member = isa<ClassTemplateSpecializationDecl>(owner) && name.starts_with("std::");
            if (reserved(name) || standard_member || owner->isDependentContext()) {
                return type(typedef_type->desugar());
            }
            return name;
        }
        if (const auto* using_type = dyn_cast<UsingType>(node)) return type(using_type->desugar());
        if (const auto* substituted = dyn_cast<SubstTemplateTypeParmType>(node)) {
            return type(substituted->getReplacementType());
        }
        if (const auto* parameter = dyn_cast<TemplateTypeParmType>(node)) {
            const auto* declaration = parameter->getDecl();
            if (!parameter->getIdentifier() || (declaration && declaration->isImplicit())) return "_";
            return parameter->getIdentifier()->getName().str();
        }
        if (const auto* deduced = dyn_cast<DeducedType>(node)) {
            return deduced->isDeduced() ? type(deduced->getDeducedType()) : "_";
        }
        if (const auto* decltype_type = dyn_cast<DecltypeType>(node); decltype_type && !decltype_type->isDependentType()) {
            return type(decltype_type->getUnderlyingType());
        }
        if (const auto* paren = dyn_cast<ParenType>(node)) return type(paren->getInnerType());
        if (const auto* attributed = dyn_cast<AttributedType>(node)) return type(attributed->getModifiedType());
        if (const auto* reference = dyn_cast<ReferenceType>(node)) return type(reference->getPointeeTypeAsWritten());
        if (const auto* pointer = dyn_cast<PointerType>(node)) return "*" + type(pointer->getPointeeType());
        if (const auto* record = dyn_cast<RecordType>(node)) return record_name(record->getDecl());
        if (const auto* injected = dyn_cast<InjectedClassNameType>(node)) {
            return specialization(injected->getInjectedTST());
        }
        if (const auto* enumeration = dyn_cast<EnumType>(node)) return qualified(enumeration->getDecl(), context_);
        if (const auto* builtin = dyn_cast<BuiltinType>(node)) return builtin_name(builtin);
        if (const auto* array = dyn_cast<ConstantArrayType>(node)) {
            return type(array->getElementType()) + "[" + std::to_string(array->getZExtSize()) + "]";
        }
        if (const auto* function = dyn_cast<FunctionProtoType>(node)) {
            auto text = std::string{"("};
            for (unsigned index = 0; index < function->getNumParams(); ++index) {
                text += (index == 0 ? "" : ", ") + type(function->getParamType(index));
            }
            return text + ") -> " + type(function->getReturnType());
        }
        if (const auto* expansion = dyn_cast<PackExpansionType>(node)) return type(expansion->getPattern()) + "...";
        return replace_all(value.getAsString(policy_), "cpp2::impl::", "cpp2::");
    }

    auto arguments(llvm::ArrayRef<TemplateArgument> values) -> std::string {
        auto text = std::string{};
        for (const auto& value : values) {
            const auto spelled = argument(value);
            if (spelled.empty() && value.getKind() == TemplateArgument::Pack) continue;
            text += (text.empty() ? "" : ", ") + spelled;
        }
        return text;
    }

private:
    auto argument(const TemplateArgument& value) -> std::string {
        switch (value.getKind()) {
        case TemplateArgument::Type: return type(value.getAsType());
        case TemplateArgument::Integral: {
            if (value.getIntegralType()->isBooleanType()) return value.getAsIntegral().getBoolValue() ? "true" : "false";
            return llvm::toString(value.getAsIntegral(), 10);
        }
        case TemplateArgument::Pack: return arguments(value.pack_elements());
        case TemplateArgument::Template:
            if (const auto* declaration = value.getAsTemplate().getAsTemplateDecl()) {
                return qualified(declaration, context_);
            }
            break;
        default: break;
        }
        auto text = std::string{};
        auto stream = llvm::raw_string_ostream{text};
        value.print(policy_, stream, true);
        return replace_all(text, "cpp2::impl::", "cpp2::");
    }

    auto specialization(const TemplateSpecializationType* value) -> std::string {
        const auto* declaration = value->getTemplateName().getAsTemplateDecl();
        if (value->isTypeAlias()) {
            const auto name = declaration ? qualified(declaration, context_) : std::string{};
            // A parameter-passing wrapper: the type it passes.
            if ((name == "cpp2::in" || name == "cpp2::in_ref") && !value->template_arguments().empty() &&
                value->template_arguments()[0].getKind() == TemplateArgument::Type) {
                return type(value->template_arguments()[0].getAsType());
            }
            if (name == "std::type_identity_t") return type(value->getAliasedType());
            if (reserved(name) || name.empty()) return type(value->getAliasedType());
        }
        if (!value->isTypeAlias() && !value->isDependentType()) {
            // The class as instantiated, without its default arguments.
            if (const auto* record = value->getAsCXXRecordDecl()) {
                auto named = record_name(record);
                // The arguments as written, which keep names such as `i32`.
                const auto written = declaration ? qualified(declaration, context_) + "<" : std::string{};
                if (!written.empty() && named.starts_with(written)) {
                    return written + arguments(value->template_arguments()) + ">";
                }
                return named;
            }
        }
        if (!declaration) return type(value->desugar());
        return qualified(declaration, context_) + "<" + arguments(value->template_arguments()) + ">";
    }

    auto record_name(const RecordDecl* record) -> std::string {
        if (const auto* cxx = dyn_cast<CXXRecordDecl>(record); cxx && cxx->isLambda()) return ":(...)";
        const auto* specialization = dyn_cast<ClassTemplateSpecializationDecl>(record);
        if (!specialization) return qualified(record, context_);
        const auto* pattern = specialization->getSpecializedTemplate();
        const auto name = qualified(pattern, context_);
        const auto& all = specialization->getTemplateArgs().asArray();
        // Parameter-passing and initialization wrappers: the type they pass.
        if ((name == "cpp2::deferred_init" || name == "cpp2::out") && !all.empty() &&
            all[0].getKind() == TemplateArgument::Type) {
            return type(all[0].getAsType());
        }
        if ((name == "std::basic_string" || name == "std::basic_string_view") && !all.empty() &&
            all[0].getKind() == TemplateArgument::Type && all[0].getAsType()->isSpecificBuiltinType(BuiltinType::Char_S)) {
            return name == "std::basic_string" ? "std::string" : "std::string_view";
        }
        auto count = all.size();
        const auto* parameters = pattern->getTemplateParameters();
        while (count > 0 && count <= parameters->size() &&
               isSubstitutedDefaultArgument(const_cast<ASTContext&>(context_), all[count - 1],
                                            parameters->getParam(count - 1), all.take_front(count - 1),
                                            parameters->getDepth())) {
            --count;
        }
        return name + "<" + arguments(all.take_front(count)) + ">";
    }

    auto builtin_name(const BuiltinType* value) -> std::string {
        switch (value->getKind()) {
        case BuiltinType::SChar: return "i8";
        case BuiltinType::UChar: return "u8";
        case BuiltinType::Short: return "i16";
        case BuiltinType::UShort: return "u16";
        case BuiltinType::UInt: return "u32";
        case BuiltinType::Long:
        case BuiltinType::LongLong: return "i64";
        case BuiltinType::ULong:
        case BuiltinType::ULongLong: return "u64";
        default: return value->getName(policy_).str();
        }
    }

    const ASTContext& context_;
    PrintingPolicy policy_;
};

}

auto cpp2_type_name(clang::QualType type, const clang::ASTContext& context) -> std::string {
    return printer{context}.type(type);
}

auto cpp2_template_arguments(llvm::ArrayRef<clang::TemplateArgument> arguments, const clang::ASTContext& context)
    -> std::string {
    return printer{context}.arguments(arguments);
}

}
