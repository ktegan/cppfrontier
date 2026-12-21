#pragma once

#include "../borrow_rules.hpp"
#include "../facts.hpp"

#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclCXX.h>

#include <unordered_map>
#include <vector>

// What Clang's view of a type says about what it refers to: the borrow
// markings of declarations, by attribute or borrow rule, and whether a type
// may refer to an object it does not own (`type_info::refers`).

namespace cppfrontier {

class type_shape final {
public:
    type_shape(clang::ASTContext& context, const borrow_rules* rules) : context_{context}, rules_{rules} {}

    // The borrow markings of `declaration`: its borrow rule's, then its
    // attributes', `gsl::Owner` and `gsl::Pointer` from Clang's own too.
    auto marks(const clang::NamedDecl* declaration) -> borrow_marks;
    // `type_info::attribute`.
    auto attribute(const clang::CXXRecordDecl* record) -> gsl_category;
    // `type_info::refers`, and with `erased`, `type_info::may_refer`.
    auto refers(clang::QualType value, bool erased = false, int depth = 0) -> bool;

    // The type that `cpp2::impl::deferred_init<T>` or `cpp2::impl::out<T>`
    // holds, which its Cpp2 spelling names and whose properties it reports.
    static auto held_type(clang::QualType value) -> clang::QualType;
    // Whether `record` is declared in the standard library's namespaces.
    [[nodiscard]] static auto in_library(const clang::CXXRecordDecl* record) -> bool;
    // A standard range view other than `owning_view`, which refers to what its fields do.
    [[nodiscard]] static auto range_view(const clang::CXXRecordDecl* record) -> bool;
    // A standard view, iterator or reference holder, which refers to what it views.
    [[nodiscard]] static auto library_view(const clang::CXXRecordDecl* record) -> bool;
    // The type arguments of a class template specialization, a pack's expanded.
    [[nodiscard]] static auto type_arguments(clang::QualType value) -> std::vector<clang::QualType>;

private:
    clang::ASTContext& context_;
    const borrow_rules* rules_;
    std::unordered_map<const clang::NamedDecl*, borrow_marks> marks_;
};

}
