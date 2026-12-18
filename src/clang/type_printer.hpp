#pragma once

#include <clang/AST/ASTContext.h>
#include <clang/AST/Type.h>

#include <string>

// Clang's types spelled as a Cpp2 program spells them.

namespace cppfrontier {

// `type` in Cpp2: fixed-width integers by their Cpp2 names (`i64`, `u8`),
// pointers as `*T`, parameter-passing wrappers (`cpp2::impl::in<T>`) and
// references as the type they pass, `std::string` for `std::basic_string<char>`,
// function expressions as `:(...)`, `cpp2::impl::` as `cpp2::`, and the
// library's own aliases (reserved names) and a standard template's member
// aliases (`std::remove_reference<T>::type`) as the types they stand for.
[[nodiscard]] auto cpp2_type_name(clang::QualType type, const clang::ASTContext& context) -> std::string;

// Template arguments in Cpp2, separated by ", ".
[[nodiscard]] auto cpp2_template_arguments(llvm::ArrayRef<clang::TemplateArgument> arguments,
                                           const clang::ASTContext& context) -> std::string;

}
