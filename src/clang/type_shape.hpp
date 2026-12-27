#pragma once

#include "../borrow_rules.hpp"
#include "../chain.hpp"
#include "../facts.hpp"

#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclCXX.h>

#include <map>
#include <optional>
#include <set>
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
    // A range: a class with member functions `begin()` and `end()`, its own or a public base's.
    [[nodiscard]] static auto range(const clang::CXXRecordDecl* record) -> bool;
    // Whether `record` is a range or has a unary `*`, is no iterator, and
    // `manages` what it holds: it owns its elements.
    auto owns_elements(const clang::CXXRecordDecl* record) -> bool;
    // `type_info::inferred`.
    auto inferred(const clang::CXXRecordDecl* record) -> gsl_category;
    // `type_info::handle`: a class with a unary `*`, or else a one-argument
    // `[]`, and no `begin`, that holds what they refer to elsewhere than in
    // itself, as a smart pointer does and `std::optional` does not.
    auto handle(const clang::CXXRecordDecl* record) -> bool;
    // An iterator: a class with a member `iterator_category`, or with a unary
    // `*` and a `++`, its own or a public base's.
    [[nodiscard]] auto iterator(const clang::CXXRecordDecl* record) -> bool;
    // Whether `record` or a public base has a member function `name` taking
    // `arity` arguments, or any number when `arity` is negative.
    [[nodiscard]] static auto has_method(const clang::CXXRecordDecl* record, clang::DeclarationName name, int arity)
        -> bool;
    // What a user-provided destructor's body reads of its object, itself or
    // through the member functions it calls on it: a member it only assigns
    // is not read. `all` when it hands on its object, or a body is not known.
    struct destructor_reads final {
        bool all = false;
        std::set<const clang::FieldDecl*> members;
    };
    auto reads(const clang::CXXRecordDecl* record) -> const destructor_reads&;
    // Whether destroying a `record` may release what it holds elsewhere: its
    // destructor, or a member's or base's, reads a member.
    auto manages(const clang::CXXRecordDecl* record) -> bool;
    // Whether destroying a `record` may release what a pointer it holds points
    // to: its destructor, or that of a member or base of a class not of the
    // standard library, reads a member that refers.
    auto releases(const clang::CXXRecordDecl* record) -> bool;
    // The type arguments of a class template specialization, a pack's expanded.
    [[nodiscard]] static auto type_arguments(clang::QualType value) -> std::vector<clang::QualType>;

private:
    // The category of a member or base of type `value`: its class's
    // attribute or inferred category; a pointer to an object or a reference
    // is a pointer.
    auto part_category(clang::QualType value) -> gsl_category;
    // The type that `record`'s unary `*`, or else its one-argument `[]`,
    // refers to, as a smart pointer's to one object or an array's element.
    static auto dereferenced(const clang::CXXRecordDecl* record, clang::DeclarationName name, int arity)
        -> clang::QualType;
    // Whether an object of `type`, or a member or base of it, is or holds
    // `held` in place: not through a pointer or a reference.
    static auto in_place(clang::QualType type, clang::QualType held) -> bool;
    // Whether a base or member of `record` refers, with `managed` not a
    // pointer, nor one of a part that `releases`, and with `library` following a standard base into its own
    // parts, as the class's.
    auto parts_refer(const clang::CXXRecordDecl* record, bool managed, bool library, bool erased) -> bool;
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
    std::unordered_map<const clang::CXXRecordDecl*, gsl_category> inferred_;
    std::unordered_map<const clang::CXXRecordDecl*, destructor_reads> reads_;
};

}
