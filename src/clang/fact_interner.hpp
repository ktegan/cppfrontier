#pragma once

#include "binder.hpp"
#include "idioms.hpp"
#include "type_shape.hpp"
#include "unit_sources.hpp"

#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/Expr.h>

#include <functional>
#include <unordered_map>

namespace cppfrontier {

// A parameter's passing, from its type as the function's pattern declares it.
[[nodiscard]] auto passing_of(const clang::ParmVarDecl* parameter) -> passing;

// The bits and signedness of the integer whose values an enumeration holds
// ([dcl.enum]): its fixed underlying type's, or else those of the smallest
// bit-field that holds its enumerators, as Clang's constant evaluation decides
// (EnumDecl::getValueRange). Nothing for an incomplete enumeration.
[[nodiscard]] auto enumeration_range(const clang::EnumType& type, const clang::ASTContext& context)
    -> std::optional<std::pair<std::uint32_t, bool>>;

// The qualified name of `declaration` in Cpp2.
[[nodiscard]] auto cpp2_qualified(const clang::NamedDecl* declaration) -> std::string;

// Fills the tables of a `clang_facts` with the types, declarations and callees
// that its bindings refer to, one entry for each type and declaration.
class fact_interner final {
public:
    fact_interner(clang::ASTContext& context, const lowered_unit& unit, unit_offsets& offsets,
                  clang_facts& result)
        : context_{context}, sources_{context.getSourceManager()}, offsets_{offsets}, result_{result},
          shapes_{context, unit.rules.get()} {}

    auto type_ref_of(clang::QualType value) -> std::optional<type_ref>;
    // One declaration per entity: a parameter of its function's definition,
    // else the first declaration.
    auto decl_ref_of(const clang::Decl* declaration) -> std::optional<decl_ref>;
    // The callee `function` of a call, and with `object`, the object of a member call, whether it may run an override.
    auto callee_of(const clang::FunctionDecl* function, bool member, std::optional<idioms::ufcs_decoder::form> how,
                   const clang::Expr* object = nullptr) -> std::uint32_t;
    // Records `overrider` as an overrider of what `method` overrides, and of what that overrides.
    auto note_overrider(const clang::CXXMethodDecl* method, const clang::CXXMethodDecl* overrider) -> void;
    // Once every binding is made, gives each declaration and callee its Cpp2
    // node, by the `owner` of an offset, and each callee and overrider its context.
    auto place(const std::function<std::optional<cpp2_ref>(std::uint32_t)>& owner,
               const std::function<context_id(const clang::FunctionDecl*)>& context_of) -> void;

private:
    // Whether `value` names, through its aliases, a member type of a class
    // that one of the class's `begin()` overloads returns.
    auto names_iterator(clang::QualType value) -> bool;
    auto ownership_of(clang::QualType value) -> ownership;
    // What a list initializes in order (`type_info::elements`).
    [[nodiscard]] auto elements_of(clang::QualType value) -> std::vector<clang::QualType>;
    // `type_info::holds`.
    auto holds_of(clang::QualType value) -> bool;
    // The type of the `value_type` that `record` or a base of it declares.
    auto value_type_of(const clang::CXXRecordDecl* record) -> std::optional<type_ref>;
    // The type of the elements of the class `range`, its `value_type` or that of the iterator its `begin()` returns.
    auto item_type_of(const clang::CXXRecordDecl* range) -> std::optional<type_ref>;

    clang::ASTContext& context_;
    const clang::SourceManager& sources_;
    unit_offsets& offsets_;
    clang_facts& result_;
    type_shape shapes_;
    std::unordered_map<const void*, type_ref> types_;
    std::unordered_map<const clang::Decl*, decl_ref> decls_;
    // The offset of each declaration that a lowered file has.
    std::vector<std::pair<std::size_t, std::uint32_t>> declarations_;
    struct callee_function final {
        std::size_t index = 0;
        decl_ref function{};
        const clang::FunctionDecl* declaration = nullptr;
    };
    std::vector<callee_function> callee_functions_;
    // The callees that are virtual functions, by their canonical declarations.
    std::vector<std::pair<std::size_t, const clang::CXXMethodDecl*>> dispatched_;
    // The overriders of each virtual function that the translation defines,
    // with their declarations, by canonical declaration.
    std::unordered_map<const clang::CXXMethodDecl*, std::vector<std::pair<const clang::FunctionDecl*, decl_ref>>> overriders_;
};

}
