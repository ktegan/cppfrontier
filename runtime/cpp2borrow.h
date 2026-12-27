// The attributes that cppfrontier's typed checks read (docs/language/
// invalidated-view.md, docs/language/use-after-move.md), for Cpp1 headers. Each macro is the
// attribute where `__has_cpp_attribute` reports it, else the same marking as
// a `clang::annotate` text, which cppfrontier reads alike, else nothing.
// cppfrontier's Clang accepts `gsl::lifetime_const` and the `cpp2::`
// attributes as written, but registers them as a plugin's, which
// `__has_cpp_attribute` does not report; so under it, as under any Clang,
// these macros are the annotations.

#ifndef CPP2BORROW_H
#define CPP2BORROW_H

#if defined(__has_cpp_attribute)
#define CPP2_BORROW_HAS(x) __has_cpp_attribute(x)
#else
#define CPP2_BORROW_HAS(x) 0
#endif

#if CPP2_BORROW_HAS(gsl::Owner)
#define CPP2_OWNER [[gsl::Owner]]
#define CPP2_POINTER [[gsl::Pointer]]
#else
#define CPP2_OWNER
#define CPP2_POINTER
#endif

#if CPP2_BORROW_HAS(clang::lifetimebound)
#define CPP2_LIFETIMEBOUND [[clang::lifetimebound]]
#else
#define CPP2_LIFETIMEBOUND
#endif

#if CPP2_BORROW_HAS(gsl::lifetime_const)
#define CPP2_LIFETIME_CONST [[gsl::lifetime_const]]
#define CPP2_KEEPS_ADDRESSES [[cpp2::lifetime_const("addresses")]]
#define CPP2_KEEPS_HANDLES [[cpp2::lifetime_const("handles")]]
#define CPP2_INVALIDATES [[cpp2::invalidates]]
#define CPP2_RESULT_POSITIONS [[cpp2::result("positions")]]
#define CPP2_RESULT_ADDRESSES [[cpp2::result("addresses")]]
#define CPP2_RESULT_NONE [[cpp2::result("none")]]
#define CPP2_VALUE [[cpp2::value]]
#define CPP2_ALIASING_INDEX [[cpp2::aliasing_index]]
#define CPP2_TAKES_OWNERSHIP [[cpp2::takes_ownership]]
#define CPP2_STORES_NONE [[cpp2::stores("none")]]
#define CPP2_STORES_GLOBAL [[cpp2::stores("global")]]
#define CPP2_ERASES [[cpp2::erases]]
#define CPP2_RUNS [[cpp2::runs]]
#define CPP2_FINISHES [[cpp2::finishes]]
#define CPP2_REINITIALIZES [[cpp2::reinitializes]]
#elif CPP2_BORROW_HAS(clang::annotate)
#define CPP2_LIFETIME_CONST [[clang::annotate("gsl::lifetime_const")]]
#define CPP2_KEEPS_ADDRESSES [[clang::annotate("cpp2::lifetime_const(\"addresses\")")]]
#define CPP2_KEEPS_HANDLES [[clang::annotate("cpp2::lifetime_const(\"handles\")")]]
#define CPP2_INVALIDATES [[clang::annotate("cpp2::invalidates")]]
#define CPP2_RESULT_POSITIONS [[clang::annotate("cpp2::result(\"positions\")")]]
#define CPP2_RESULT_ADDRESSES [[clang::annotate("cpp2::result(\"addresses\")")]]
#define CPP2_RESULT_NONE [[clang::annotate("cpp2::result(\"none\")")]]
#define CPP2_VALUE [[clang::annotate("cpp2::value")]]
#define CPP2_ALIASING_INDEX [[clang::annotate("cpp2::aliasing_index")]]
#define CPP2_TAKES_OWNERSHIP [[clang::annotate("cpp2::takes_ownership")]]
#define CPP2_STORES_NONE [[clang::annotate("cpp2::stores(\"none\")")]]
#define CPP2_STORES_GLOBAL [[clang::annotate("cpp2::stores(\"global\")")]]
#define CPP2_ERASES [[clang::annotate("cpp2::erases")]]
#define CPP2_RUNS [[clang::annotate("cpp2::runs")]]
#define CPP2_FINISHES [[clang::annotate("cpp2::finishes")]]
#define CPP2_REINITIALIZES [[clang::annotate("cpp2::reinitializes")]]
#else
#define CPP2_LIFETIME_CONST
#define CPP2_KEEPS_ADDRESSES
#define CPP2_KEEPS_HANDLES
#define CPP2_INVALIDATES
#define CPP2_RESULT_POSITIONS
#define CPP2_RESULT_ADDRESSES
#define CPP2_RESULT_NONE
#define CPP2_VALUE
#define CPP2_ALIASING_INDEX
#define CPP2_TAKES_OWNERSHIP
#define CPP2_STORES_NONE
#define CPP2_STORES_GLOBAL
#define CPP2_ERASES
#define CPP2_RUNS
#define CPP2_FINISHES
#define CPP2_REINITIALIZES
#endif

#endif
