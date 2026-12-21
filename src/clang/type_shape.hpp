#pragma once

#include "../borrow_rules.hpp"
#include "../chain.hpp"
#include "../facts.hpp"

#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclCXX.h>

#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

// What Clang's view of a type says about what it refers to: the borrow
// markings of declarations, by attribute or borrow rule, and whether a type
// may refer to an object it does not own (`type_info::refers`).

namespace cppfrontier {

class type_shape final {
public:
    type_shape(clang::ASTContext& context, const borrow_rules* rules) : context_{context}, rules_{rules} {}

    // The borrow markings of `declaration`: its attributes', then its borrow
    // rule's, or for a class without one, the rule of a member type that
    // names the class. For a member function called on an object of
    // `object`, a class that inherits it, the rule names `object` before the
    // class that declares the function. Attributes Clang infers itself are
    // not read: the default rules write the markings it infers for the
    // standard library.
    auto marks(const clang::NamedDecl* declaration, const clang::CXXRecordDecl* object = nullptr)
        -> borrow_marks;
    // `type_info::attribute`.
    auto attribute(const clang::CXXRecordDecl* record) -> gsl_category;
    // `type_info::refers`, and with `erased`, `type_info::may_refer`.
    auto refers(clang::QualType value, bool erased = false) -> bool;

    // The type that `cpp2::impl::deferred_init<T>` or `cpp2::impl::out<T>`
    // holds, which its Cpp2 spelling names and whose properties it reports.
    static auto held_type(clang::QualType value) -> clang::QualType;
    // Whether `record` is declared in the standard library's namespaces.
    [[nodiscard]] static auto in_library(const clang::CXXRecordDecl* record) -> bool;
    // A standard range view other than `owning_view`, which refers to what its fields do.
    [[nodiscard]] static auto range_view(const clang::CXXRecordDecl* record) -> bool;
    // A standard view, iterator or reference holder, which refers to what it
    // views: a class marked `gsl::Pointer`, an unmarked iterator, or
    // `initializer_list` or `subrange`.
    [[nodiscard]] auto library_view(const clang::CXXRecordDecl* record) -> bool;
    // An iterator: a class with a member `iterator_category`, or with a unary
    // `*` and a `++`, its own or a public base's.
    [[nodiscard]] auto iterator(const clang::CXXRecordDecl* record) -> bool;
    // Whether `record` or a public base has a member function `name` taking
    // `arity` arguments, or any number when `arity` is negative.
    [[nodiscard]] static auto has_method(const clang::CXXRecordDecl* record, clang::DeclarationName name, int arity)
        -> bool;
    // The type arguments of a class template specialization, a pack's expanded.
    [[nodiscard]] static auto type_arguments(clang::QualType value) -> std::vector<clang::QualType>;

private:
    // The rule of a member type, as `std::vector::iterator`, that names
    // `record`, its template or its specialization.
    auto member_type_rule(const clang::CXXRecordDecl* record) -> const borrow_rule*;

    clang::ASTContext& context_;
    const borrow_rules* rules_;
    std::map<std::pair<const clang::NamedDecl*, const clang::CXXRecordDecl*>, borrow_marks> marks_;
    // The classes that rules of member types name, found at first use.
    std::optional<std::unordered_map<const clang::CXXRecordDecl*, const borrow_rule*>> member_types_;
    // The types `refers` is deciding.
    chain<const clang::Type*> refers_;
};

}
