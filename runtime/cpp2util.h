
//  Copyright 2022-2026 Herb Sutter
//  SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//  
//  Part of the Cppfront Project, under the Apache License v2.0 with LLVM Exceptions.
//  See https://github.com/hsutter/cppfront/blob/main/LICENSE for license information.


//===========================================================================
//  Cpp2 utilities:
//      Language support implementations
//      #include'd by generated Cpp1 code

//  There are two kinds of entities in this file.
//
//  1)  Entities in namespace cpp2:: itself, and documented at /cppfront/docs
//
//      These are intended for programs to use directly, to the extent
//      described in the documentation. Using any parts not described in the
//      documentation is not supported.
//
//  2)  Entities in namespace cpp2::impl::, and macros
//
//      These should not be used by the program. They form the language
//      support library intended to be called only from generated code.
// 
//      For example, if a Cpp2 function leaves a local variable
//      uninitialized, cppfront will generate uses of impl::deferred_init<>
//      under the covers and guarantee it is constructed exactly once, so
//      the implementation here doesn't need to check for double construction
//      because it can't happen; using the name impl::deferred_init directly
//      from program code is not supported.
// 
//  3)  Entities in other subnamespaces, such as cpp2::string_util
// 
//      These are typically metafunction "runtime-library" functions,
//      implementation details called by metafunction-generated code.
//      For example, @regex generates code that uses string_util:: functions.
// 
//===========================================================================

#ifndef CPP2_CPP2UTIL_H
#define CPP2_CPP2UTIL_H

//  If this implementation doesn't support source_location yet, disable it
#include <version>

#undef CPP2_USE_SOURCE_LOCATION
#if defined(__cpp_lib_source_location)
    #define CPP2_USE_SOURCE_LOCATION Yes
#endif

//  If the user requested making the entire C++ standard library available
//  via module import (incl. via -pure-cpp2) or header include, do that
#if defined(CPP2_IMPORT_STD) || defined(CPP2_INCLUDE_STD)

    //  If C++23 'import std;' was requested but isn't available, fall back
    //  to the 'include std' path
    #if defined(CPP2_IMPORT_STD) && defined(__cpp_lib_modules)
        import std.compat;
        #include <cerrno>
    //  If 'include std' was requested, include all standard headers.
    //  This list tracks the current draft standard, so as of this
    //  writing includes draft C++26 headers like <debugging>.
    //  Use a feature test #ifdef for each header that isn't supported
    //  by all of { VS 2022, g++-10, clang++-12 }
    #else
        #ifdef _MSC_VER
            #include "intrin.h"
        #endif
        #include <algorithm>
        #include <any>
        #include <array>
        #include <atomic>
        #ifdef __cpp_lib_barrier
            #include <barrier>
        #endif
        #include <bit>
        #include <bitset>
        #include <cassert>
        #include <cctype>
        #include <cerrno>
        #include <cfenv>
        #include <cfloat>
        #include <charconv>
        #include <chrono>
        #include <cinttypes>
        #include <climits>
        #include <clocale>
        #include <cmath>
        #include <codecvt>
        #include <compare>
        #include <complex>
        #include <concepts>
        #include <condition_variable>
        #ifdef __cpp_lib_coroutine
            #include <coroutine>
        #endif
        #include <csetjmp>
        #include <csignal>
        #include <cstdarg>
        #include <cstddef>
        #include <cstdint>
        #include <cstdio>
        #include <cstdlib>
        #include <cstring>
        #include <ctime>
        #if __has_include(<cuchar>)
            #include <cuchar>
        #endif
        #include <cwchar>
        #include <cwctype>
        #ifdef __cpp_lib_debugging
            #include <debugging>
        #endif
        #include <deque>
        #ifndef CPP2_NO_EXCEPTIONS
            #include <exception>
        #endif
        // libstdc++ currently has a dependency on linking TBB if <execution> is
        // included, and TBB seems to be not automatically installed and linkable
        // on some GCC installations, so let's not pull in that little-used header
        // in our -pure-cpp2 "import std;" simulation mode... if you need this,
        // use mixed mode (not -pure-cpp2) and #include all the headers you need
        // including this one
        //
        // #include <execution>
        #ifdef __cpp_lib_expected
            #include <expected>
        #endif
        #include <filesystem>
        #if defined(__cpp_lib_format) || (defined(_MSC_VER) && _MSC_VER >= 1929)
            #include <format>
        #endif
        #ifdef __cpp_lib_flat_map
            #include <flat_map>
        #endif
        #ifdef __cpp_lib_flat_set
            #include <flat_set>
        #endif
        #include <forward_list>
        #include <fstream>
        #include <functional>
        #include <future>
        #ifdef __cpp_lib_generator
            #include <generator>
        #endif
        #ifdef __cpp_lib_hazard_pointer
            #include <hazard_pointer>
        #endif
        #include <initializer_list>
        #ifdef __cpp_lib_inplace_vector
            #include <inplace_vector>
        #endif
        #include <iomanip>
        #include <ios>
        #include <iosfwd>
        #include <iostream>
        #include <iso646.h>
        #include <istream>
        #include <iterator>
        #ifdef __cpp_lib_latch
            #include <latch>
        #endif
        #include <limits>
        #ifdef __cpp_lib_linalg
            #include <linalg>
        #endif
        #include <list>
        #include <locale>
        #include <map>
        #ifdef __cpp_lib_mdspan
            #include <mdspan>
        #endif
        #include <memory>
        #ifdef __cpp_lib_memory_resource
            #include <memory_resource>
        #endif
        #include <mutex>
        #include <new>
        #include <numbers>
        #include <numeric>
        #include <optional>
        #include <ostream>
        #ifdef __cpp_lib_print
            #include <print>
        #endif
        #include <queue>
        #include <random>
        #include <ranges>
        #include <ratio>
        #ifdef __cpp_lib_rcu
            #include <rcu>
        #endif
        #include <regex>
        #include <scoped_allocator>
        #ifdef __cpp_lib_semaphore
            #include <semaphore>
        #endif
        #include <set>
        #include <shared_mutex>
        #ifdef __cpp_lib_source_location
            #include <source_location>
        #endif
        #include <span>
        #ifdef __cpp_lib_spanstream
            #include <spanstream>
        #endif
        #include <sstream>
        #include <stack>
        #ifdef __cpp_lib_stacktrace
            #include <stacktrace>
        #endif
        #ifdef __cpp_lib_stdatomic_h
            #include <stdatomic.h>
        #endif
        #include <stdexcept>
        #if __has_include(<stdfloat>)
            #if !defined(_MSC_VER) || _HAS_CXX23
                #include <stdfloat>
            #endif
        #endif
        #ifdef __cpp_lib_jthread
            #include <stop_token>
        #endif
        #include <streambuf>
        #include <string>
        #include <string_view>
        #ifdef __cpp_lib_syncbuf
            #include <syncstream>
        #endif
        #include <system_error>
        #ifdef __cpp_lib_text_encoding
            #include <text_encoding>
        #endif
        #include <thread>
        #include <tuple>
        #include <type_traits>
        #include <typeindex>
        #ifndef CPP2_NO_RTTI
            #include <typeinfo>
        #endif
        #include <unordered_map>
        #include <unordered_set>
        #include <utility>
        #include <valarray>
        #include <variant>
        #include <vector>
    #endif

//  Otherwise, just #include the facilities used in this header
#else
    #ifdef _MSC_VER
        #include "intrin.h"
    #endif
    #include <algorithm>
    #include <any>
    #include <atomic>
    #include <cerrno>
    #include <compare>
    #include <concepts>
    #include <cstddef>
    #include <cstdint>
    #include <cstdio>
    #include <deque>
    #include <forward_list>
    #ifndef CPP2_NO_EXCEPTIONS
        #include <exception>
    #endif
    #ifdef __cpp_lib_expected
        #include <expected>
    #endif
    #if defined(__cpp_lib_format) || (defined(_MSC_VER) && _MSC_VER >= 1929)
        #include <format>
    #endif
    #include <functional>
    #include <iostream>
    #include <sstream>
    #include <iterator>
    #include <limits>
    #include <list>
    #include <map>
    #include <memory>
    #include <numeric>
    #include <new>
    #include <random>
    #include <optional>
    #if defined(CPP2_USE_SOURCE_LOCATION)
        #include <source_location>
    #endif
    #include <ranges>
    #include <set>
    #include <span>
    #include <sstream>
    #include <string>
    #include <string_view>
    #include <system_error>
    #include <tuple>
    #include <type_traits>
    #ifndef CPP2_NO_RTTI
        #include <typeinfo>
    #endif
    #include <unordered_map>
    #include <unordered_set>
    #include <utility>
    #include <valarray>
    #include <variant>
    #include <vector>
#endif

// Required for pure Cpp2 tests to pass on MSVC
// #include <cstdlib> causes C2995 of math tempaltes
#ifndef EXIT_FAILURE
    #define EXIT_FAILURE 1
#endif

//  cpp2util.h uses signed integer types for indices and container sizes
//  so disable clang signed-to-unsigned conversion warnings in this header.
#ifdef __clang__
    #pragma clang diagnostic push
    #pragma clang diagnostic ignored "-Wsign-conversion"
#endif

//-----------------------------------------------------------------------
//
//  Macros
//
//-----------------------------------------------------------------------
//
#define CPP2_TYPEOF(x)              std::remove_cvref_t<decltype(x)>
#if __cplusplus >= 202302L && \
    ( \
     (defined(__clang_major__) && __clang_major__ >= 15) \
     || (defined(__GNUC__) && __GNUC__ >= 12) \
     )
#define CPP2_COPY(x)                auto(x)
#else
#define CPP2_COPY(x)                CPP2_TYPEOF(x)(x)
#endif
#define CPP2_FORWARD(x)             std::forward<decltype(x)>(x)
#define CPP2_PACK_EMPTY(x)          (sizeof...(x) == 0)
#define CPP2_CONTINUE_BREAK(NAME)   goto CONTINUE_##NAME; CONTINUE_##NAME: continue; goto BREAK_##NAME; BREAK_##NAME: break;
                                    // these redundant goto's to avoid 'unused label' warnings

//  Compiler version identification.
// 
//  This can use useful with 'if constexpr' to disable code known not to
//  work on some otherwise-supported compilers (without macros), for example:
// 
//    //  Disable tests on lower-level compilers that have blocking bugs
//    []<auto V = gcc_clang_msvc_min_versions(1400, 1600, 1920)> () { if constexpr (V) {
//        // ... tests that would fail due to older compilers' bugs ...
//    }}();
//
//  Note: Test Clang first because it pretends to be other compilers.
//
#if defined(__clang_major__)
    constexpr auto gcc_ver   = 0;
    constexpr auto clang_ver = __clang_major__ * 100 + __clang_minor__;
    constexpr auto msvc_ver  = 0;
#elif defined(_MSC_VER)
    constexpr auto gcc_ver   = 0;
    constexpr auto clang_ver = 0;
    constexpr auto msvc_ver  = _MSC_VER;
#elif defined(__GNUC__)
    constexpr auto gcc_ver   = __GNUC__ * 100 + __GNUC_MINOR__;
    constexpr auto clang_ver = 0;
    constexpr auto msvc_ver  = 0;
#endif

constexpr auto gcc_clang_msvc_min_versions(
    auto gcc,
    auto clang,
    auto msvc
)
{
    return gcc_ver >= gcc || clang_ver >= clang || msvc_ver >= msvc;
}


#if defined(_MSC_VER) && !defined(__clang_major__)
   // MSVC can't handle 'inline constexpr' variables yet in all cases
    #define CPP2_CONSTEXPR const
#else
    #define CPP2_CONSTEXPR constexpr
#endif


// Workaround <https://github.com/llvm/llvm-project/issues/70556>.
#define CPP2_FORCE_INLINE_LAMBDA_CLANG /* empty */

#if defined(_MSC_VER) && !defined(__clang_major__)
    #define CPP2_FORCE_INLINE              __forceinline
    #define CPP2_FORCE_INLINE_LAMBDA       [[msvc::forceinline]]
    #define CPP2_LAMBDA_NO_DISCARD
#else
    #define CPP2_FORCE_INLINE              __attribute__((always_inline))
    #if defined(__clang__)
        #define CPP2_FORCE_INLINE_LAMBDA       /* empty */
        #undef CPP2_FORCE_INLINE_LAMBDA_CLANG
        #define CPP2_FORCE_INLINE_LAMBDA_CLANG __attribute__((always_inline))
    #else
        #define CPP2_FORCE_INLINE_LAMBDA       __attribute__((always_inline))
    #endif

    #if defined(__clang_major__)
        //  Also check __cplusplus, only to satisfy Clang -pedantic-errors
        #if __cplusplus >= 202302L && (__clang_major__ > 13 || (__clang_major__ == 13 && __clang_minor__ >= 2))
            #define CPP2_LAMBDA_NO_DISCARD   [[nodiscard]]
        #else
            #define CPP2_LAMBDA_NO_DISCARD
        #endif
    #elif defined(__GNUC__)
        #if __GNUC__ >= 9
            #define CPP2_LAMBDA_NO_DISCARD   [[nodiscard]]
        #else
            #define CPP2_LAMBDA_NO_DISCARD
        #endif
        #if ((__GNUC__ * 100) + __GNUC_MINOR__) < 1003
            //  GCC 10.2 doesn't support this feature (10.3 is fine)
            #undef  CPP2_FORCE_INLINE_LAMBDA
            #define CPP2_FORCE_INLINE_LAMBDA
        #endif
    #else
        #define CPP2_LAMBDA_NO_DISCARD
    #endif
#endif



namespace cpp2 {

//-----------------------------------------------------------------------
//
//  Convenience names for fundamental types
//
//  Note: De jure, some of these are optional per the C and C++ standards
//        De facto, all of these are supported in all implementations I know of
//
//-----------------------------------------------------------------------
//

//  Encouraged by default: Fixed-precision names
using i8        = std::int8_t        ;
using i16       = std::int16_t       ;
using i32       = std::int32_t       ;
using i64       = std::int64_t       ;
using u8        = std::uint8_t       ;
using u16       = std::uint16_t      ;
using u32       = std::uint32_t      ;
using u64       = std::uint64_t      ;

//  Discouraged: Variable precision names
//                 short
using ushort     = unsigned short;
//                 int
using uint       = unsigned int;
//                 long
using ulong      = unsigned long;
using longlong   = long long;
using ulonglong  = unsigned long long;
using longdouble = long double;

//  Strongly discouraged, for compatibility/interop only
using _schar     = signed char;      // normally use i8 instead
using _uchar     = unsigned char;    // normally use u8 instead


//-----------------------------------------------------------------------
//
//  An implementation of GSL's narrow_cast with a clearly 'unchecked' name
//
//-----------------------------------------------------------------------
//
namespace impl {

template< typename To, typename From >
constexpr auto is_narrowing_v =
    // [dcl.init.list] 7.1
    (std::is_floating_point_v<From> && std::is_integral_v<To>) ||
    // [dcl.init.list] 7.2
    (std::is_floating_point_v<From> && std::is_floating_point_v<To> && sizeof(From) > sizeof(To)) || // NOLINT(misc-redundant-expression)
    // [dcl.init.list] 7.3
    (std::is_integral_v<From> && std::is_floating_point_v<To>) ||
    (std::is_enum_v<From> && std::is_floating_point_v<To>) ||
    // [dcl.init.list] 7.4
    (std::is_integral_v<From> && std::is_integral_v<To> && sizeof(From) > sizeof(To)) || // NOLINT(misc-redundant-expression)
    (std::is_enum_v<From> && std::is_integral_v<To> && sizeof(From) > sizeof(To)) ||
    // [dcl.init.list] 7.5
    (std::is_pointer_v<From> && std::is_same_v<To, bool>)
    ;

}


template <typename C, typename X>
constexpr auto unchecked_narrow( X x ) noexcept 
    -> decltype(auto)
    requires (
        impl::is_narrowing_v<C, X>
        || (
            std::is_arithmetic_v<C>
            && std::is_arithmetic_v<X>
            )
        )
{
    return static_cast<C>(x);
}


template <typename C, typename X>
constexpr auto unchecked_cast( X&& x ) noexcept 
    -> decltype(auto)
{
    if constexpr (requires { static_cast<C>(CPP2_FORWARD(x)); }) {
        return static_cast<C>(CPP2_FORWARD(x));
    }
    else {
        return reinterpret_cast<C>(CPP2_FORWARD(x));
    }
}


//-----------------------------------------------------------------------
//
//  guard<T>: holds a T until the end of its scope, as a lease whose
//  destructor's time matters. It is neither copied nor moved, and *g is
//  always an lvalue, so a last use of g does not move the T out of it. It
//  is made from a T, as g: cpp2::guard = (make()), or from the arguments
//  of a constructor of T, which need not be movable
//
//-----------------------------------------------------------------------
//
template <typename T>
class guard {
    T value;

public:
    constexpr guard( T v ) : value( std::move(v) ) { }

    template <typename... Args>
        requires (
            std::constructible_from<T, Args...>
            && !(sizeof...(Args) == 1 && (std::convertible_to<Args, T> && ...))
        )
    constexpr explicit guard( Args&&... args ) : value( CPP2_FORWARD(args)... ) { }

    guard( guard const& ) = delete;
    auto operator=( guard const& ) -> guard& = delete;

    [[nodiscard]] constexpr auto operator*()       noexcept -> T&       { return value; }
    [[nodiscard]] constexpr auto operator*() const noexcept -> T const& { return value; }
};


//-----------------------------------------------------------------------
//
//  to_owned(x): a copy of x that owns what x refers to: the std::string of
//  a std::string_view or character array, the std::vector of a std::span,
//  what x.to_owned() returns where x has one, and otherwise a copy of x
//
//-----------------------------------------------------------------------
//
namespace impl {

template <typename C, typename Traits>
constexpr auto owned( std::basic_string_view<C, Traits> const& x ) {
    return std::basic_string<C, Traits>(x);
}

template <typename T, std::size_t N>
constexpr auto owned( std::span<T, N> const& x ) {
    return std::vector<std::remove_cv_t<T>>(x.begin(), x.end());
}

template <typename T, std::size_t N>
constexpr auto owned( T const (&x)[N] ) {
    if constexpr (
        std::is_same_v<T, char> || std::is_same_v<T, wchar_t> || std::is_same_v<T, char8_t>
        || std::is_same_v<T, char16_t> || std::is_same_v<T, char32_t>
        )
    {
        return std::basic_string<T>(x);
    }
    else {
        return std::to_array(x);
    }
}

}

template <typename X>
[[nodiscard]] constexpr auto to_owned( X&& x ) {
    if constexpr (requires { CPP2_FORWARD(x).to_owned(); }) {
        return CPP2_FORWARD(x).to_owned();
    }
    else if constexpr (requires { impl::owned(x); }) {
        return impl::owned(x);
    }
    else {
        return std::remove_cvref_t<X>(CPP2_FORWARD(x));
    }
}


//-----------------------------------------------------------------------
//
//  contract_group
//
//-----------------------------------------------------------------------
//

#ifdef CPP2_USE_SOURCE_LOCATION
    #define CPP2_SOURCE_LOCATION_PARAM              , [[maybe_unused]] std::source_location where
    #define CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT , [[maybe_unused]] std::source_location where = std::source_location::current()
    #define CPP2_SOURCE_LOCATION_PARAM_SOLO         [[maybe_unused]] std::source_location where
    #define CPP2_SOURCE_LOCATION_ARG                , where
    #define CPP2_SOURCE_LOCATION_VALUE              (cpp2::to_string(where.file_name()) + "(" + cpp2::to_string(where.line()) + ") " + where.function_name())
    //  A lambda that captures the location where it is created, and passes it to
    //  `impl::report_violation_at`
    #define CPP2_SOURCE_LOCATION_CAPTURE            , __cpp2_where = std::source_location::current()
    #define CPP2_SOURCE_LOCATION_CAPTURED           , __cpp2_where
#else
    #define CPP2_SOURCE_LOCATION_PARAM
    #define CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT
    #define CPP2_SOURCE_LOCATION_PARAM_SOLO
    #define CPP2_SOURCE_LOCATION_ARG
    #define CPP2_SOURCE_LOCATION_VALUE              std::string("")
    #define CPP2_SOURCE_LOCATION_CAPTURE
    #define CPP2_SOURCE_LOCATION_CAPTURED
#endif

//  For C++23: make this std::string_view and drop the macro
//      Before C++23 std::string_view was not guaranteed to be trivially copyable,
//      and so in<T> will pass it by const& and really it should be by value
#define CPP2_MESSAGE_PARAM  char const*
#define CPP2_CONTRACT_MSG   cpp2::message_to_cstr_adapter

inline auto message_to_cstr_adapter( CPP2_MESSAGE_PARAM msg ) -> CPP2_MESSAGE_PARAM { return msg ? msg : ""; }
inline auto message_to_cstr_adapter( std::string const& msg ) -> CPP2_MESSAGE_PARAM { return msg.c_str(); }

//  A contract that fails in a constant evaluation calls this function, which is
//  not constexpr, so the evaluation is not a constant expression
inline auto contract_violation_in_constant_evaluation() -> void { }

class contract_group {
public:
    using handler = void (*)(CPP2_MESSAGE_PARAM msg CPP2_SOURCE_LOCATION_PARAM);

    constexpr contract_group  (handler h = {}) : reporter{h} { }
    constexpr auto set_handler(handler h = {}) { reporter = h; }
    constexpr auto get_handler() const -> handler { return reporter; }
    constexpr auto is_active  () const -> bool    { return reporter != handler{}; }

    //  Reporting does not change the group, so a constant group or a member
    //  group read through a const object reports too
    constexpr auto enforce(bool b, CPP2_MESSAGE_PARAM msg = "" CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) const
                                          -> void { if (!b) report_violation(msg CPP2_SOURCE_LOCATION_ARG); }
    //  A constant evaluation cannot read the handler of a group that is no constant
    constexpr auto report_violation(CPP2_MESSAGE_PARAM msg = "" CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) const
                                          -> void {
        if (std::is_constant_evaluated()) { contract_violation_in_constant_evaluation(); }
        else if (reporter) { reporter(msg CPP2_SOURCE_LOCATION_ARG); }
    }
private:
    handler reporter;
};

[[noreturn]] inline auto report_and_terminate(std::string_view group, CPP2_MESSAGE_PARAM msg = "" CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) noexcept -> void {
    std::cerr
#ifdef CPP2_USE_SOURCE_LOCATION
        << where.file_name() << "("
        << where.line() << ") "
        << where.function_name() << ": "
#endif
        << group << " violation";
    if (msg && msg[0] != '\0') {
        std::cerr << ": " << msg;
    }
    std::cerr << "\n";
    std::exit(EXIT_FAILURE);
}

auto inline cpp2_default = contract_group(
    [](CPP2_MESSAGE_PARAM msg CPP2_SOURCE_LOCATION_PARAM)noexcept {
        report_and_terminate("Contract",      msg CPP2_SOURCE_LOCATION_ARG);
    }
);
auto inline bounds_safety = contract_group(
    [](CPP2_MESSAGE_PARAM msg CPP2_SOURCE_LOCATION_PARAM)noexcept {
        report_and_terminate("Bounds safety", msg CPP2_SOURCE_LOCATION_ARG);
    }
);
auto inline null_safety = contract_group(
    [](CPP2_MESSAGE_PARAM msg CPP2_SOURCE_LOCATION_PARAM)noexcept {
        report_and_terminate("Null safety",   msg CPP2_SOURCE_LOCATION_ARG);
    }
);
auto inline type_safety = contract_group(
    [](CPP2_MESSAGE_PARAM msg CPP2_SOURCE_LOCATION_PARAM)noexcept {
        report_and_terminate("Type safety",   msg CPP2_SOURCE_LOCATION_ARG);
    }
);
auto inline testing = contract_group(
    [](CPP2_MESSAGE_PARAM msg CPP2_SOURCE_LOCATION_PARAM)noexcept {
        report_and_terminate("Testing",       msg CPP2_SOURCE_LOCATION_ARG);
    }
);

namespace impl {

//  Reports a violation to `group` at `where`, when its `report_violation` takes
//  a location, as `contract_group`'s does
constexpr auto report_violation_at(auto&& group, CPP2_MESSAGE_PARAM msg CPP2_SOURCE_LOCATION_PARAM) -> void {
    if constexpr (requires { group.report_violation(msg CPP2_SOURCE_LOCATION_ARG); }) {
        group.report_violation(msg CPP2_SOURCE_LOCATION_ARG);
    }
    else {
        group.report_violation(msg);
    }
}

}


//-----------------------------------------------------------------------
//
//  String utilities
//

namespace string_util {

//  Break a string_view into a vector of views of simple qidentifier
//  substrings separated by other characters
inline auto split_string_list(std::string_view str)
    -> std::vector<std::string_view>
{
    std::vector<std::string_view> ret;

    //  As an unsigned char, since std::isalnum of a negative char is undefined
    auto is_id_char = [](char c) { 
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    };

    auto pos = decltype(std::ssize(str)){ 0 };
    while( pos < std::ssize(str) ) {
        //  Skip non-alnum
        while (pos < std::ssize(str) && !is_id_char(str[pos])) {
            ++pos;
        }
        auto start = pos;

        //  Find the end of the current component
        while (pos < std::ssize(str) && is_id_char(str[pos])) {
            ++pos;
        }

        //  Add nonempty substring to the vector
        if (start < pos) {
            ret.emplace_back(str.substr(start, pos - start));
        }
    }

    return ret;
}


//  From https://stackoverflow.com/questions/216823/how-to-trim-a-stdstring

//  Trim from start (in place)
inline void ltrim(std::string &s) {
    s.erase(
        s.begin(), 
        std::find_if(s.begin(), s.end(), [](unsigned char ch) { return !std::isspace(ch); })
    );
}

//  Trim from end (in place)
inline void rtrim(std::string &s) {
    s.erase(
        std::find_if(s.rbegin(), s.rend(), [](unsigned char ch) { return !std::isspace(ch); }).base(), 
        s.end()
    );
}

//  Trim from both ends (in place)
inline void trim(std::string &s) {
    rtrim(s);
    ltrim(s);
}

//  Trim from both ends (copying)
inline std::string trim_copy(std::string_view s) {
    std::string t(s);
    trim(t);
    return t;
}

//  From https://oleksandrkvl.github.io/2021/04/02/cpp-20-overview.html#nttp

template<typename CharT, std::size_t N>
struct fixed_string {
    constexpr fixed_string(const CharT (&s)[N+1]) {
        std::copy_n(s, N + 1, c_str);
    }
    constexpr const CharT* data() const {
        return c_str;
    }
    constexpr std::size_t size() const {
        return N;
    }

    constexpr auto str() const {
        return std::basic_string<CharT>(c_str);
    }

    CharT c_str[N+1];
};

template<typename CharT, std::size_t N>
fixed_string(const CharT (&)[N])->fixed_string<CharT, N-1>;

//  Other string utility functions.

constexpr bool is_escaped(std::string_view s) {
    return 
        s.starts_with("\"") 
        && s.ends_with("\"")
        ;
}

inline bool string_to_int(std::string const& s, int& v, int base = 10) {
#ifndef CPP2_NO_EXCEPTIONS
    try {
        v = stoi(s, nullptr, base);
        return true;
    }
    catch (std::invalid_argument const&)
    {
        return false;
    }
    catch (std::out_of_range const&)
    {
        return false;
    }
#else
    errno = 0;
    char* end = nullptr;

    auto const num = std::strtol(s.c_str(), &end, base);

    cpp2_default.enforce(end != nullptr);
    if (
        end == s.c_str() 
        || *end != '\0'
        )
    {
        return false; // invalid argument
    }
    if (
        errno == ERANGE 
        || num < std::numeric_limits<int>::min() 
        || num > std::numeric_limits<int>::max()
        )
    {
        return false; // out of range
    }

    v = unchecked_narrow<int>(num);
    return true;
#endif
}

template<int Base = 10>
inline std::string int_to_string(int i) {
    if constexpr (8 == Base) {
        std::ostringstream oss;
        oss << std::oct << i;
        return oss.str();
    }
    else if constexpr (10 == Base) {
        return std::to_string(i);
    }
    else if constexpr (16 == Base) {
        std::ostringstream oss;
        oss << std::hex << i;
        return oss.str();
    }
    else {
        [] <bool flag = false>() {
            static_assert(flag, "cpp2:int-to-string-base: Unsupported int_to_string Base");
        }();
    }
}

inline char safe_toupper(char ch) {
    return static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
}

inline char safe_tolower(char ch) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
}

inline std::string replace_all(
    std::string        str, 
    const std::string& from, 
    const std::string& to
)
{
    size_t start_pos = 0;
    while((start_pos = str.find(from, start_pos)) != std::string::npos) {
        str.replace(start_pos, from.length(), to);
        start_pos += to.length();   // safe also when 'to' is a substring of 'from'
    }
    return str;
}

template<typename List>
inline std::string join(List const& list) {
    std::string r = "";
    std::string sep = "";

    for (auto const& cur : list) {
        r += sep + cur;
        sep = ", ";
    }

    return r;
}

} // namespace string_util


//-----------------------------------------------------------------------
//
//  Conveniences for expressing Cpp1 references (rarely useful)
// 
//  Note: Only needed in rare cases to take full control of matching an
//        odd Cpp1 signature exactly. Most cases don't need this... for
//        example, a Cpp1 virtual function signature declaration like
// 
//              virtual void myfunc(int& val) const
// 
//        can already be directly overriden by a Cpp2 declaration of
// 
//              myfunc: (override this, inout val: int)
//                  // identical to this in Cpp1 syntax:
//                  //  void myfunc(int& val) const override
// 
//        without any need to say cpp1_ref on the int parameter.
// 
//-----------------------------------------------------------------------
//
template <typename T>
using cpp1_ref = std::add_lvalue_reference_t<T>;

template <typename T>
using cpp1_rvalue_ref = std::add_rvalue_reference_t<T>;


//-----------------------------------------------------------------------
//
//  Helper for concepts
//
//-----------------------------------------------------------------------
//

template<typename Ret, typename Arg>
auto argument_of_helper(Ret(*) (Arg)) -> Arg;

template<typename Ret, typename F, typename Arg>
auto argument_of_helper(Ret(F::*) (Arg)) -> Arg;

template<typename Ret, typename F, typename Arg>
auto argument_of_helper(Ret(F::*) (Arg)&) -> Arg;

template<typename Ret, typename F, typename Arg>
auto argument_of_helper(Ret(F::*) (Arg)&&) -> Arg;

template<typename Ret, typename F, typename Arg>
auto argument_of_helper(Ret(F::*) (Arg) const) -> Arg;

template<typename Ret, typename F, typename Arg>
auto argument_of_helper(Ret(F::*) (Arg) const&) -> Arg;

template<typename Ret, typename F, typename Arg>
auto argument_of_helper(Ret(F::*) (Arg) const&&) -> Arg;

template <typename F>
auto argument_of_helper(F const&) -> CPP2_TYPEOF(argument_of_helper(&F::operator()));

template <typename T>
using argument_of_t = CPP2_TYPEOF(argument_of_helper(std::declval<T>()));

template <typename F>
auto argument_of_helper_op_is(F const&) -> CPP2_TYPEOF(argument_of_helper(&F::op_is));

template <typename T>
using argument_of_op_is_t = CPP2_TYPEOF(argument_of_helper_op_is(std::declval<T>()));

template <typename T>
using pointee_t = std::iter_value_t<T>;

template <template <typename...> class C, typename... Ts>
constexpr auto specialization_of_template_helper(C< Ts...> const& ) -> std::true_type {
    return {};
}

template <template <typename, auto...> class C, typename T, auto... Ns>
    requires (sizeof...(Ns) > 0)
constexpr auto specialization_of_template_helper(C< T, Ns... > const& ) -> std::true_type {
    return {};
}

//-----------------------------------------------------------------------
//
//  Concepts
//
//-----------------------------------------------------------------------
//

template <typename X, template<typename...> class C>
concept specialization_of_template = requires (X x) {
    { specialization_of_template_helper<C>(std::forward<X>(x)) } -> std::same_as<std::true_type>;
};

template <typename X, template<typename,auto...> class C>
concept specialization_of_template_type_and_nttp = requires (X x) {
    { specialization_of_template_helper<C>(std::forward<X>(x)) } -> std::same_as<std::true_type>;
};

template <template <auto...> class C, auto... Ns>
constexpr auto specialization_of_template_nttp_helper(C< Ns... > const& ) -> std::true_type {
    return {};
}

//  A template of values only, as `<N: int> type`
template <typename X, template<auto...> class C>
concept specialization_of_template_nttp = requires (X x) {
    { specialization_of_template_nttp_helper<C>(std::forward<X>(x)) } -> std::same_as<std::true_type>;
};

template<typename X>
concept boolean_testable = std::convertible_to<X, bool> && requires(X&& x) {
  { !std::forward<X>(x) } -> std::convertible_to<bool>;
};

template <typename X>
concept dereferencable = requires (X x) { *x; };

template <typename X>
concept default_constructible = std::is_default_constructible_v<std::remove_cvref_t<X>>;

template <typename X>
concept bounded_array = std::is_bounded_array_v<std::remove_cvref_t<X>>;

//  The type of a `move` parameter, whose forwarding reference binds only
//  rvalues: a concept, so overloads that differ by another constraint subsume
template <typename X>
concept not_lvalue_reference = !std::is_lvalue_reference_v<X>;

template <typename X>
concept pointer_like = dereferencable<X> && default_constructible<X> && std::equality_comparable<X>
                       && !bounded_array<X>;

template< typename From, typename To >
concept brace_initializable_to = requires (From x) { To{x}; };

template< typename X, typename C >
concept same_type_as = std::same_as<std::remove_cvref_t<X>, std::remove_cvref_t<C>>;

template <typename X>
concept defined = requires { std::declval<X>(); };

template <typename X>
concept has_defined_argument = requires {
	std::declval<argument_of_t<X>>();
};

template <typename X, typename F>
concept covertible_to_argument_of = same_type_as<X,argument_of_t<F>>
                                 || (pointer_like<argument_of_t<F>> && brace_initializable_to<X, pointee_t<argument_of_t<F>>>)
                                 || (!pointer_like<argument_of_t<F>> && brace_initializable_to<X, argument_of_t<F>>)
                                 ;

template <typename F, typename X>
concept valid_predicate = (std::predicate<F, X> && !has_defined_argument<F>)
                          || (std::predicate<F, X> && has_defined_argument<F> && covertible_to_argument_of<X, F>);

template <typename X, typename O, auto mem_fun_ptr>
concept predicate_member_fun = requires (X x, O o) {
    { (o.*mem_fun_ptr)(x) } -> std::convertible_to<bool>;
};

//  An `op_is` member, or a member template, that takes an `X`
template <typename F, typename X>
concept valid_custom_is_operator = (predicate_member_fun<X, F, &F::op_is>
                      && ( 
                        !defined<argument_of_op_is_t<F>>
                        || brace_initializable_to<X, argument_of_op_is_t<F>> 
                      ))
                      || (!requires { &F::op_is; }
                          && requires (F const& f, X x) { { f.op_is(x) } -> std::convertible_to<bool>; });

template <typename T, typename U>
concept has_common_type = requires (T t, U u) {
    typename std::common_type_t<T, U>;
};

//-----------------------------------------------------------------------
//
//  General helpers
//
//-----------------------------------------------------------------------
//

template <typename T>
constexpr auto move(T&& t) -> decltype(auto) {
    return std::move(t);
}

//  Whether a value of type `T` owns all the data it refers to, so that it
//  refers to no object outside itself. A definite last use of a name that a
//  local used later was made from, `cpp2::impl::last_use<decltype(h)>(s)`,
//  moves only when the local's type owns its data. Specialize it as
//  `std::true_type` or `std::false_type` for a Cpp1 class the defaults get
//  wrong, as one with a pointer or view member, which they take to own its
//  data, or with `using data = cpp2::impl::data_of<M...>;` for one that owns
//  what the types `M` own.
template <typename T>
struct owns_data {};

//  Whether a subscript `x[i]` of a `T` is left without a bounds check. It is
//  checked when `T` has a size and is indexable by an integer, so specialize
//  it as `std::true_type` for a Cpp1 or Cpp2 class whose `size()` is not its
//  index range, as one whose `operator[]` takes any index.
template <typename T>
struct no_subscript_check : std::false_type {};

namespace impl {

//  The types of the data members and bases of a Cpp2 type, which the
//  translator lists in it as `using __cpp2_data = cpp2::impl::data_of<...>;`:
//  it owns its data when each of them does.
template <typename... T>
struct data_of {};

//  A holder through others, `last_use<any_owner<decltype(g), decltype(h)>>(s)`
//  for `h` made from `s` and `g` from `h`: it holds `s` unless one of them
//  owns its data.
template <typename... T>
struct any_owner {};

//  A name put whole into what a holder is made from or into a part of it,
//  `v.push_back(p)`: taken over when it is a `std::unique_ptr` or
//  `std::shared_ptr`, so that the holder refers to what its object refers
//  to but not to it, `last_use<any_owner<decltype(v), taken_over<decltype(p)>>>(p)`.
template <typename T>
struct taken_over {};

//  A holder that owns its data only when its type is known to (experiment
//  `owning-last-use`): a class neither listed nor specialized does not.
template <typename T>
struct known_owner {};

template <typename... T>
struct type_list {};

template <typename T>
struct pointee {};

//  A class of which nothing is known.
struct unknown {};

template <typename T>
struct type_arguments { using type = void; };
template <template <typename...> class C, typename... A>
struct type_arguments<C<A...>> { using type = data_of<A...>; };

template <bool Unknown, typename T, typename Seen>
consteval auto owns() -> bool;

template <bool Unknown, typename Seen, typename... T>
consteval auto all_own(data_of<T...>*) -> bool {
    return (owns<Unknown, T, Seen>() && ...);
}

template <typename T, typename... S>
consteval auto seen(type_list<S...>*) -> bool {
    return (std::is_same_v<T, S> || ...);
}

template <typename T, typename... S>
auto with_seen(type_list<S...>*) -> type_list<T, S...>*;

//  Whether `T` owns its data: as `owns_data<T>` says; never a reference, or
//  a pointer other than a function pointer; always another scalar; an array
//  as its element; `void`, as a `std::shared_ptr<void>` points to, as
//  `Unknown` says; a listed Cpp2 type, of which one being decided, as
//  through its own `std::vector<node>`, owns what its other members do; never
//  an iterator or a class with a unary `*` and a `++`, a view or a function
//  object, as a closure, which may capture addresses; else as `Unknown` says,
//  for a class template only when its type arguments own theirs.
template <bool Unknown, typename T, typename Seen>
consteval auto owns() -> bool {
    using U = std::remove_cv_t<T>;
    if constexpr (std::is_reference_v<T>) { return false; }
    else if constexpr (requires { { owns_data<U>::value } -> std::convertible_to<bool>; }) {
        return owns_data<U>::value;
    }
    else if constexpr (requires { typename owns_data<U>::data; }) {
        return all_own<Unknown, Seen>(static_cast<typename owns_data<U>::data*>(nullptr));
    }
    else if constexpr (std::is_pointer_v<U>) { return std::is_function_v<std::remove_pointer_t<U>>; }
    else if constexpr (std::is_array_v<U>) { return owns<Unknown, std::remove_all_extents_t<U>, Seen>(); }
    else if constexpr (std::is_void_v<U>) { return Unknown; }
    else if constexpr (!std::is_class_v<U> && !std::is_union_v<U>) { return true; }
    else if constexpr (requires { typename U::__cpp2_data; }) {
        if constexpr (seen<U>(static_cast<Seen>(nullptr))) { return true; }
        else {
            using next = decltype(with_seen<U>(static_cast<Seen>(nullptr)));
            return all_own<Unknown, next>(static_cast<typename U::__cpp2_data*>(nullptr));
        }
    }
    else if constexpr (std::input_or_output_iterator<U> || requires (U& t) { *t; ++t; } || std::ranges::view<U>
                       || requires { &U::operator(); }) {
        return false;
    }
    else if constexpr (!std::is_void_v<typename type_arguments<U>::type>) {
        return Unknown && all_own<Unknown, Seen>(static_cast<typename type_arguments<U>::type*>(nullptr));
    }
    else { return Unknown; }
}

template <typename T>
inline constexpr bool owner = owns<true, T, type_list<>*>();
template <typename... T>
inline constexpr bool owner<any_owner<T...>> = (owner<T> || ...);
template <typename T>
inline constexpr bool owner<known_owner<T>> = owns<false, T, type_list<>*>();
template <typename... T>
inline constexpr bool owner<known_owner<any_owner<T...>>> = (owner<known_owner<T>> || ...);
template <typename T>
inline constexpr bool owning_pointer = false;
template <typename T, typename D>
inline constexpr bool owning_pointer<std::unique_ptr<T, D>> = true;
template <typename T>
inline constexpr bool owning_pointer<std::shared_ptr<T>> = true;
template <typename T>
inline constexpr bool owner<taken_over<T>> = owning_pointer<std::remove_cv_t<T>>;
template <typename T>
inline constexpr bool owner<known_owner<taken_over<T>>> = owner<taken_over<T>>;

//  A definite last use of `t` that the holders `H`, locals used later that
//  were made from it, may refer to: an rvalue when each owns its data
//  (`owner`), else `t` itself. `last_use_forward<D, H...>` forwards as `D`;
//  `last_use_argument` is a `move` parameter's argument and
//  `last_use_move_only` a move-only argument a callee may copy, which must move.
template <typename... H, typename T>
constexpr auto last_use(T& t) -> decltype(auto) {
    if constexpr ((owner<H> && ...)) { return std::move(t); }
    else { return (t); }
}

template <typename D, typename... H, typename T>
constexpr auto last_use_forward(T& t) -> decltype(auto) {
    if constexpr ((owner<H> && ...)) { return std::forward<D>(t); }
    else { return (t); }
}

template <typename... H, typename T>
constexpr auto last_use_argument(T& t) -> decltype(auto) {
    static_assert((owner<H> && ...), "cpp2:move-argument-held: a local used later refers to this "
        "`move` argument, which would move from under it");
    return std::move(t);
}

// An `inout` argument that is the last use of a destructured name `x` of
// type `D`, `decltype(x)`, which the call may leave a value in only when it
// is a reference.
template <typename D, typename T>
constexpr auto inout_element(T& t) -> T& {
    static_assert(std::is_reference_v<D>, "cpp2:inout-last-use: this destructured name is passed 'inout' "
        "at its last use, so the value the call leaves in it is never used - to discard it, add '_ = x;' "
        "after the call");
    return t;
}

template <typename... H, typename T>
constexpr auto last_use_move_only(T& t) -> decltype(auto) {
    static_assert((owner<H> && ...), "cpp2:move-only-held: a local used later may refer to this "
        "argument, whose type cannot be copied - use that local before, or write 'move'");
    return std::move(t);
}

}

//  The standard classes that own what their type arguments own, also with
//  experiment `owning-last-use`, and those that refer to data they do not own.
template <typename T, typename A> struct owns_data<std::vector<T, A>> { using data = impl::data_of<T, A>; };
template <typename T, typename A> struct owns_data<std::deque<T, A>> { using data = impl::data_of<T, A>; };
template <typename T, typename A> struct owns_data<std::list<T, A>> { using data = impl::data_of<T, A>; };
template <typename T, typename A> struct owns_data<std::forward_list<T, A>> { using data = impl::data_of<T, A>; };
template <typename K, typename C, typename A> struct owns_data<std::set<K, C, A>> { using data = impl::data_of<K, C, A>; };
template <typename K, typename C, typename A> struct owns_data<std::multiset<K, C, A>> { using data = impl::data_of<K, C, A>; };
template <typename K, typename V, typename C, typename A> struct owns_data<std::map<K, V, C, A>> { using data = impl::data_of<K, V, C, A>; };
template <typename K, typename V, typename C, typename A> struct owns_data<std::multimap<K, V, C, A>> { using data = impl::data_of<K, V, C, A>; };
template <typename K, typename H, typename E, typename A> struct owns_data<std::unordered_set<K, H, E, A>> { using data = impl::data_of<K, H, E, A>; };
template <typename K, typename H, typename E, typename A> struct owns_data<std::unordered_multiset<K, H, E, A>> { using data = impl::data_of<K, H, E, A>; };
template <typename K, typename V, typename H, typename E, typename A> struct owns_data<std::unordered_map<K, V, H, E, A>> { using data = impl::data_of<K, V, H, E, A>; };
template <typename K, typename V, typename H, typename E, typename A> struct owns_data<std::unordered_multimap<K, V, H, E, A>> { using data = impl::data_of<K, V, H, E, A>; };
template <typename C, typename T, typename A> struct owns_data<std::basic_string<C, T, A>> : std::true_type {};
template <typename T, std::size_t N> struct owns_data<std::array<T, N>> { using data = impl::data_of<T>; };
template <typename T> struct owns_data<std::optional<T>> { using data = impl::data_of<T>; };
template <typename... T> struct owns_data<std::variant<T...>> { using data = impl::data_of<T...>; };
template <typename... T> struct owns_data<std::tuple<T...>> { using data = impl::data_of<T...>; };
template <typename T, typename U> struct owns_data<std::pair<T, U>> { using data = impl::data_of<T, U>; };
template <typename T, typename D> struct owns_data<std::unique_ptr<T, D>> { using data = impl::data_of<impl::pointee<T>, D>; };
template <typename T> struct owns_data<std::shared_ptr<T>> { using data = impl::data_of<impl::pointee<T>>; };
//  What a smart pointer owns: a class with a virtual function may be the base
//  of one that refers to more, so it owns as an unknown class does, unless
//  `owns_data` describes it.
template <typename T> struct owns_data<impl::pointee<T>> {
    using data = std::conditional_t<std::is_polymorphic_v<T> && !std::is_final_v<T>
                                        && !requires { owns_data<T>::value; } && !requires { typename owns_data<T>::data; },
                                    impl::data_of<impl::unknown>, impl::data_of<T>>;
};
template <typename T> struct owns_data<std::allocator<T>> : std::true_type {};
template <typename T> struct owns_data<std::default_delete<T>> : std::true_type {};
template <typename T> struct owns_data<std::less<T>> : std::true_type {};
template <typename T> struct owns_data<std::greater<T>> : std::true_type {};
template <typename T> struct owns_data<std::hash<T>> : std::true_type {};
template <typename T> struct owns_data<std::equal_to<T>> : std::true_type {};
template <> struct owns_data<std::monostate> : std::true_type {};
#ifdef __cpp_lib_expected
template <typename T, typename E> struct owns_data<std::expected<T, E>> { using data = impl::data_of<T, E>; };
#endif
template <typename R> struct owns_data<std::ranges::owning_view<R>> { using data = impl::data_of<R>; };
template <typename T> struct owns_data<std::ranges::single_view<T>> { using data = impl::data_of<T>; };
template <typename T> struct owns_data<std::ranges::empty_view<T>> : std::true_type {};
template <typename W, typename B> struct owns_data<std::ranges::iota_view<W, B>> { using data = impl::data_of<W, B>; };
#ifdef __cpp_lib_ranges_repeat
template <typename W, typename B> struct owns_data<std::ranges::repeat_view<W, B>> { using data = impl::data_of<W, B>; };
#endif
template <> struct owns_data<std::vector<bool>::reference> : std::false_type {};
template <typename T> struct owns_data<std::slice_array<T>> : std::false_type {};
template <typename T> struct owns_data<std::gslice_array<T>> : std::false_type {};
template <typename T> struct owns_data<std::mask_array<T>> : std::false_type {};
template <typename T> struct owns_data<std::indirect_array<T>> : std::false_type {};
template <typename C, typename T> struct owns_data<std::basic_string_view<C, T>> : std::false_type {};
template <typename T, std::size_t N> struct owns_data<std::span<T, N>> : std::false_type {};
template <typename T> struct owns_data<std::reference_wrapper<T>> : std::false_type {};
template <typename T> struct owns_data<std::weak_ptr<T>> : std::false_type {};
template <typename F> struct owns_data<std::function<F>> : std::false_type {};
template <> struct owns_data<std::any> : std::false_type {};
#ifdef __cpp_lib_move_only_function
template <typename F> struct owns_data<std::move_only_function<F>> : std::false_type {};
#endif
#ifdef __cpp_lib_copyable_function
template <typename F> struct owns_data<std::copyable_function<F>> : std::false_type {};
#endif
#ifdef __cpp_lib_function_ref
template <typename F> struct owns_data<std::function_ref<F>> : std::false_type {};
#endif

#ifdef CPP2_POISON_LAST_USE_MOVES
//  Test only (tools/poison-last-use.sh, which puts these in place of the
//  last-use moves of generated code): a last-use move that leaves nothing
//  behind. It copies the value (moves a move-only one) to an object that is
//  never destroyed, resets the source to a fresh default value whose storage
//  is released, a string's characters overwritten first, and returns the
//  copy as an rvalue, so that a view, iterator, pointer or reference still
//  into the source dangles or sees different content, while what the moved
//  value itself refers to lives on.
namespace impl {

template <typename T>
constexpr auto poison_copies() -> bool {
    if constexpr (!std::is_copy_constructible_v<T>) { return false; }
    else if constexpr (requires { typename T::allocator_type; typename T::value_type; }) {
        return poison_copies<std::remove_const_t<typename T::value_type>>();
    }
    else if constexpr (requires { typename T::first_type; typename T::second_type; }) {
        return poison_copies<std::remove_const_t<typename T::first_type>>()
            && poison_copies<std::remove_const_t<typename T::second_type>>();
    }
    else { return true; }
}

template <typename T>
concept poisonable = std::is_class_v<T> && !std::is_const_v<T> && !std::is_polymorphic_v<T>
    && std::is_move_constructible_v<T>
    && std::is_default_constructible_v<T>
    && (std::is_nothrow_default_constructible_v<T> || std::is_move_assignable_v<T>);

//  The moves that a poisoning copy or reset makes, as of a type's members, are plain
inline auto poison_depth() -> int& { static thread_local int depth = 0; return depth; }

template <typename T>
auto poison_move_now(T& t) -> T& {
    struct nested {
        nested()  { ++poison_depth(); }
        ~nested() { --poison_depth(); }
    } guard;
    auto* value = [&] {
        if constexpr (poison_copies<T>()) { return new T(t); }
        else { return new T(std::move(t)); }
    }();
    if constexpr (requires { t.clear(); t.shrink_to_fit(); }) {
        if constexpr (requires { typename T::traits_type; }) {
            for (auto& c : t) { c = typename T::value_type('#'); }
        }
        t.clear();
        t.shrink_to_fit();
    }
    else if constexpr (std::is_nothrow_default_constructible_v<T>) {
        std::destroy_at(std::addressof(t));
        std::construct_at(std::addressof(t));
    }
    else { t = T(); }
    return *value;
}

template <typename T>
constexpr auto poison_move(T&& t) -> decltype(auto) {
    using U = std::remove_reference_t<T>;
    if constexpr (poisonable<U>) {
        if (std::is_constant_evaluated() || poison_depth() > 0) { return std::move(t); }
        return std::move(poison_move_now(t));
    }
    else { return std::move(t); }
}

template <typename D, typename T>
constexpr auto poison_forward(T& t) -> decltype(auto) {
    if constexpr (std::is_lvalue_reference_v<D>) { return std::forward<D>(t); }
    else { return poison_move(t); }
}

template <typename... H, typename T>
constexpr auto poison_last_use(T& t) -> decltype(auto) {
    if constexpr ((owner<H> && ...)) { return poison_move(t); }
    else { return (t); }
}

template <typename D, typename... H, typename T>
constexpr auto poison_last_use_forward(T& t) -> decltype(auto) {
    if constexpr ((owner<H> && ...)) { return poison_forward<D>(t); }
    else { return (t); }
}

template <typename... H, typename T>
constexpr auto poison_last_use_argument(T& t) -> decltype(auto) {
    static_assert((owner<H> && ...));
    return poison_move(t);
}

template <typename... H, typename T>
constexpr auto poison_last_use_move_only(T& t) -> decltype(auto) {
    static_assert((owner<H> && ...));
    return poison_move(t);
}

}

#define CPP2_POISON_FORWARD(x)      ::cpp2::impl::poison_forward<decltype(x)>(x)
#endif

constexpr auto max(auto... values) {
    return std::max( { values... } );
}

template <class T, class... Ts>
constexpr auto is_any = std::disjunction_v<std::is_same<T, Ts>...>;

template <std::size_t Len, std::size_t Align>
struct aligned_storage {
    alignas(Align) unsigned char data[Len];
};

template <typename T>
    requires requires { *std::declval<T&>(); }
using deref_t = decltype(*std::declval<T&>());

//  Guaranteed to be a total order, unlike built-in operator== for T*
template <typename T>
inline auto pointer_eq(T const* a, T const* b) {
    return std::compare_three_way{}(a, b) == std::strong_ordering::equal;
}

//  PRs welcome to improve this, for suggestions and background see
//  https://www.boost.org/doc/libs/1_86_0/libs/container_hash/doc/html/hash.html#notes_hash_combine
inline auto hash_combine(size_t& seed, size_t v) -> void
{
    seed ^= v + 0x9e3779b9 + (seed << 6) + (seed >> 2);
}

//  The std::hash of a @hashable type calls its hash(). The call is compiled
//  where it is used, so the specialization may precede the type's definition
template <typename T>
struct member_hash {
    auto operator()(T const& x) const -> size_t { return x.hash(); }
};


//-----------------------------------------------------------------------
//
//  A type_find_if for iterating over types in parameter packs
//
//  Note: This implementation works around limitations in gcc <12.1,
//  Clang <13, and MSVC <19.29. Otherwise we could avoid type_it and use
//  a lambda with an explicit parameter type list like this:
//
//    template <typename... Ts, typename F>
//    constexpr auto type_find_if(F&& fun)
//    {
//        std::size_t found = std::variant_npos;
//        [&]<std::size_t... Is>(std::index_sequence<Is...>){
//            if constexpr ((requires { {CPP2_FORWARD(fun).template operator()<Is, Ts>()} -> std::convertible_to<bool>;} && ...)) {
//                (((CPP2_FORWARD(fun).template operator()<Is, Ts>()) && (found = Is, true)) || ...);
//            }
//        }(std::index_sequence_for<Ts...>());
//        return found;
//    }
//
//  Note: The internal if constexpr could have else with static_assert.
//  Unfortunately there doesn't seem to be a way to make it work on MSVC.
//
//-----------------------------------------------------------------------
//
template <std::size_t Index, typename T>
struct type_it {
    using type = T;
    inline static const std::size_t index = Index;
};

template <typename... Ts, typename F>
constexpr auto type_find_if(F&& fun)
{
    std::size_t found = std::variant_npos;
    [&]<std::size_t... Is>(std::index_sequence<Is...>){
        if constexpr ((requires { {CPP2_FORWARD(fun)(type_it<Is, Ts>{})} -> boolean_testable;} && ...)) {
            ((CPP2_FORWARD(fun)(type_it<Is, Ts>{}) && (found = Is, true)) || ...);
        } 
    }(std::index_sequence_for<Ts...>());
    return found;
}

template <typename F, template<typename...> class C, typename... Ts>
constexpr auto type_find_if(C<Ts...> const&, F&& fun)
{
    return type_find_if<Ts...>(CPP2_FORWARD(fun));
}

template <typename T, typename... Ts>
constexpr auto variant_contains_type(std::variant<Ts...>)
{
    if constexpr (is_any<T, Ts...>) {
        return std::true_type{};
    } else {
        return std::false_type{};
    }
}

template <typename C, typename X>
using constness_like_t =
  std::conditional_t<
    std::is_const_v<
      std::remove_pointer_t<
        std::remove_reference_t<X>
      >
    >,
    std::add_const_t<C>,
    std::remove_const_t<C>
  >;

template<class T, class U>
[[nodiscard]] constexpr auto forward_like(U&& x) noexcept -> decltype(auto)
{
    constexpr bool is_adding_const = std::is_const_v<std::remove_reference_t<T>>;
    if constexpr (std::is_lvalue_reference_v<T&&>)
    {
        if constexpr (is_adding_const)
            return std::as_const(x);
        else
            return static_cast<U&>(x);
    }
    else
    {
        if constexpr (is_adding_const)
            return std::move(std::as_const(x));
        else
            return std::move(x);
    }
}


namespace impl {

template <class T> struct dependent_false : std::false_type {};

//  The value of an idiom after its failed static assertion, such as `x as T`
//  of a `T` that no `as` converts to, so that the code that uses it reports
//  nothing more
template<typename T>
auto failed_reference() noexcept -> T&&;  // never defined: reached only after a failed assertion

template<typename T>
constexpr auto failed_value() noexcept
    -> std::conditional_t<std::is_default_constructible_v<T>, T, T&&>
{
    if constexpr (std::is_default_constructible_v<T>) {
        return T{};
    }
    else {
        return failed_reference<T>();
    }
}

//  The value of a UFCS call that failed its static assertion: it converts to
//  any type and takes any operator, as the object of a UFCS call or the
//  operand of `as` too, so the code that uses it reports nothing more
struct ufcs_failure {
    template<typename T>
    constexpr operator T() const noexcept { return failed_value<T>(); }
    template<typename T>
    constexpr auto operator=(T&&) const noexcept -> ufcs_failure const& { return *this; }
    template<typename... Args>
    constexpr auto operator()(Args&&...) const noexcept -> ufcs_failure { return {}; }
    template<typename Arg>
    constexpr auto operator[](Arg&&) const noexcept -> ufcs_failure { return {}; }
#define CPP2_UFCS_FAILURE_UNARY(op) \
    constexpr auto operator op() const noexcept -> ufcs_failure { return {}; }
#define CPP2_UFCS_FAILURE_BINARY(op, R) \
    template<typename T> \
    friend constexpr auto operator op(ufcs_failure, T&&) noexcept -> R { return {}; } \
    template<typename T> requires (!std::is_same_v<std::remove_cvref_t<T>, ufcs_failure>) \
    friend constexpr auto operator op(T&&, ufcs_failure) noexcept -> R { return {}; }
    CPP2_UFCS_FAILURE_UNARY(+)   CPP2_UFCS_FAILURE_UNARY(-)   CPP2_UFCS_FAILURE_UNARY(!)
    CPP2_UFCS_FAILURE_UNARY(~)   CPP2_UFCS_FAILURE_UNARY(*)   CPP2_UFCS_FAILURE_UNARY(++)
    CPP2_UFCS_FAILURE_UNARY(--)
    CPP2_UFCS_FAILURE_BINARY(+, ufcs_failure)   CPP2_UFCS_FAILURE_BINARY(-, ufcs_failure)
    CPP2_UFCS_FAILURE_BINARY(*, ufcs_failure)   CPP2_UFCS_FAILURE_BINARY(/, ufcs_failure)
    CPP2_UFCS_FAILURE_BINARY(%, ufcs_failure)   CPP2_UFCS_FAILURE_BINARY(&, ufcs_failure)
    CPP2_UFCS_FAILURE_BINARY(|, ufcs_failure)   CPP2_UFCS_FAILURE_BINARY(^, ufcs_failure)
    CPP2_UFCS_FAILURE_BINARY(<<, ufcs_failure)  CPP2_UFCS_FAILURE_BINARY(>>, ufcs_failure)
    CPP2_UFCS_FAILURE_BINARY(+=, ufcs_failure)  CPP2_UFCS_FAILURE_BINARY(-=, ufcs_failure)
    CPP2_UFCS_FAILURE_BINARY(*=, ufcs_failure)  CPP2_UFCS_FAILURE_BINARY(/=, ufcs_failure)
    CPP2_UFCS_FAILURE_BINARY(%=, ufcs_failure)  CPP2_UFCS_FAILURE_BINARY(&=, ufcs_failure)
    CPP2_UFCS_FAILURE_BINARY(|=, ufcs_failure)  CPP2_UFCS_FAILURE_BINARY(^=, ufcs_failure)
    CPP2_UFCS_FAILURE_BINARY(<<=, ufcs_failure) CPP2_UFCS_FAILURE_BINARY(>>=, ufcs_failure)
    CPP2_UFCS_FAILURE_BINARY(==, bool)          CPP2_UFCS_FAILURE_BINARY(!=, bool)
    CPP2_UFCS_FAILURE_BINARY(<, bool)           CPP2_UFCS_FAILURE_BINARY(<=, bool)
    CPP2_UFCS_FAILURE_BINARY(>, bool)           CPP2_UFCS_FAILURE_BINARY(>=, bool)
#undef CPP2_UFCS_FAILURE_UNARY
#undef CPP2_UFCS_FAILURE_BINARY
};


//-----------------------------------------------------------------------
// 
//  Invalid/null dereference checking - cases that would result in UB.
//
//     - Null pointer
//     - std::unique_ptr that owns nothing
//     - std::shared_ptr with no managed object
//     - std::optional with no value
//     - std::expected containing an unexpected value
//     - any other class P with a unary * that compares with P{}, as P3081's
//       indirection_not_null, and tests false; the bool test leaves out value
//       wrappers such as std::indirect, whose == compares the values; an
//       iterator is left out too, since using a singular one is undefined
//
//  Note: For naming simplicity we consider all the above cases to be "null" states so that
//        we can write: `*assert_not_null(object)`.
//
template<typename T>
concept UniquePtr = std::is_same_v<T, std::unique_ptr<typename T::element_type, typename T::deleter_type>>;

template<typename T>
concept SharedPtr = std::is_same_v<T, std::shared_ptr<typename T::element_type>>;

template<typename T>
concept Optional = std::is_same_v<T, std::optional<typename T::value_type>>;

#ifdef __cpp_lib_expected

template<typename T>
concept Expected = std::is_same_v<T, std::expected<typename T::value_type, typename T::error_type>>;

#endif

template<typename T>
concept Nullable = std::is_class_v<T> && !std::input_or_output_iterator<T> && requires (const T& p) {
    *p;
    static_cast<bool>(p);
    { p == T{} } -> std::convertible_to<bool>;
};

constexpr auto assert_not_null(auto&& arg CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> decltype(auto)
{
    //  NOTE: STL iterators are not checked: the standard doesn't guarantee that ==
    //        reports whether one has the default-constructed value, and comparing a
    //        singular one is undefined.
    if constexpr (std::is_pointer_v<CPP2_TYPEOF(arg)>) {
        if (arg == CPP2_TYPEOF(arg){}) {
            null_safety.report_violation("dynamic null dereference attempt detected" CPP2_SOURCE_LOCATION_ARG);
        };
    }
    else if constexpr (UniquePtr<CPP2_TYPEOF(arg)>) {
        if (!arg) {
            null_safety.report_violation("std::unique_ptr is empty" CPP2_SOURCE_LOCATION_ARG);
        }
    }
    else if constexpr (SharedPtr<CPP2_TYPEOF(arg)>) {
        if (!arg) {
            null_safety.report_violation("std::shared_ptr is empty" CPP2_SOURCE_LOCATION_ARG);
        }
    }
    else if constexpr (Optional<CPP2_TYPEOF(arg)>) {
        if (!arg.has_value()) {
            null_safety.report_violation("std::optional does not contain a value" CPP2_SOURCE_LOCATION_ARG);
        }
    }
#ifdef __cpp_lib_expected
    else if constexpr (Expected<CPP2_TYPEOF(arg)>) {
        if (!arg.has_value()) {
            null_safety.report_violation("std::expected has an unexpected value" CPP2_SOURCE_LOCATION_ARG);
        }
    }
#endif
    else if constexpr (Nullable<CPP2_TYPEOF(arg)>) {
        if (!static_cast<bool>(std::as_const(arg))) {
            null_safety.report_violation("dynamic null dereference attempt detected" CPP2_SOURCE_LOCATION_ARG);
        }
    }

    return CPP2_FORWARD(arg);
}


//-----------------------------------------------------------------------
// 
//  Integer divide-by-zero checking - cases that would result in UB.
//  
//  Notes:
//      NumType is the Numerator type
//      arg is the denominator value
//      Both must be integers, or convert to one as
//      integer_division says, to enable the check
//

//  A class or enum that converts to an integer, as std::atomic<int> and
//  std::reference_wrapper<int> do by the conversion that `+x` applies, or a
//  std::chrono::duration of an integer, which divides as its count does
template<typename T>
concept integer_division_operand =
    requires (T const& t) { requires std::is_integral_v<decltype(+t)>; }
    || requires { T::zero(); requires std::is_integral_v<typename T::rep>; };

//  The operator a divisor is checked for, from its spelling, or any of them
//  for upstream's CPP2_ASSERT_NOT_ZERO, which does not name it
enum class division { divide, modulo, divide_assign, modulo_assign, any };

consteval auto division_of(std::string_view op) -> division {
    return op == "/" ? division::divide : op == "%" ? division::modulo
         : op == "/=" ? division::divide_assign : division::modulo_assign;
}

//  Whether the operands declare the operator Op for themselves
template<typename N, typename D>
concept declares_divide = requires (N const& n, D const& d) { operator/(n, d); }
                          || requires (N const& n, D const& d) { n.operator/(d); };
template<typename N, typename D>
concept declares_modulo = requires (N const& n, D const& d) { operator%(n, d); }
                          || requires (N const& n, D const& d) { n.operator%(d); };
template<typename N, typename D>
concept declares_divide_assign = requires (N& n, D const& d) { operator/=(n, d); }
                                 || requires (N& n, D const& d) { n.operator/=(d); };
template<typename N, typename D>
concept declares_modulo_assign = requires (N& n, D const& d) { operator%=(n, d); }
                                 || requires (N& n, D const& d) { n.operator%=(d); };
template<typename N, typename D, division Op>
concept declares_division =
    ((Op == division::divide || Op == division::any) && declares_divide<N, D>)
    || ((Op == division::modulo || Op == division::any) && declares_modulo<N, D>)
    || ((Op == division::divide_assign || Op == division::any) && declares_divide_assign<N, D>)
    || ((Op == division::modulo_assign || Op == division::any) && declares_modulo_assign<N, D>);

//  Whether `N Op D` divides as integers: both are integers, or both are
//  integer_division_operand, one is a std::chrono::duration or they do not
//  declare Op, which would be the one called
template<typename N, typename D, division Op>
concept integer_division =
    (std::is_integral_v<N> && std::is_integral_v<D>)
    || (integer_division_operand<N> && integer_division_operand<D>
        && (requires { N::zero(); } || requires { D::zero(); } || !declares_division<N, D, Op>));

#define CPP2_ASSERT_NOT_ZERO_IMPL \
    requires (std::is_integral_v<CPP2_TYPEOF(arg)> && \
              integer_division<NumType, CPP2_TYPEOF(arg), Op>) \
{ \
    if (0 == arg) { \
        type_safety.report_violation("integer division by zero attempt detected"  CPP2_SOURCE_LOCATION_ARG); \
    } \
    return arg; \
}

template<typename NumType, division Op, auto arg>
constexpr auto assert_not_zero([[maybe_unused]] char _ CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> auto
    CPP2_ASSERT_NOT_ZERO_IMPL

template<typename NumType, division Op, auto arg>
constexpr auto assert_not_zero([[maybe_unused]] char _ CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> auto
{
    return arg;
}

template<typename NumType, division Op>
constexpr auto assert_not_zero(auto   arg CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> auto
    CPP2_ASSERT_NOT_ZERO_IMPL

template<typename NumType, division Op>
constexpr auto assert_not_zero(auto&& arg CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> decltype(auto)
    requires (!std::is_integral_v<CPP2_TYPEOF(arg)> && integer_division<NumType, CPP2_TYPEOF(arg), Op>)
{
    if constexpr (requires { CPP2_TYPEOF(arg)::zero(); }) {
        if (arg == CPP2_TYPEOF(arg)::zero()) {
            type_safety.report_violation("integer division by zero attempt detected"  CPP2_SOURCE_LOCATION_ARG);
        }
        return CPP2_FORWARD(arg);
    }
    else {
        //  Converted once, so the value checked is the one divided by
        auto value = +arg;
        if (0 == value) {
            type_safety.report_violation("integer division by zero attempt detected"  CPP2_SOURCE_LOCATION_ARG);
        }
        return value;
    }
}

template<typename NumType, division Op>
constexpr auto assert_not_zero(auto&& arg CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> decltype(auto)
    requires (!integer_division<NumType, CPP2_TYPEOF(arg), Op>)
{
    return CPP2_FORWARD(arg);
}

#define CPP2_ASSERT_NOT_ZERO(NumType, arg)          (cpp2::impl::assert_not_zero<NumType, cpp2::impl::division::any>((arg)))
#define CPP2_ASSERT_NOT_ZERO_LITERAL(NumType, arg)  (cpp2::impl::assert_not_zero<NumType, cpp2::impl::division::any, (arg)>('_'))
//  `op` is the operator, `/`, `%`, `/=` or `%=`
#define CPP2_ASSERT_NOT_ZERO_OP(NumType, op, arg)          (cpp2::impl::assert_not_zero<NumType, cpp2::impl::division_of(#op)>((arg)))
#define CPP2_ASSERT_NOT_ZERO_LITERAL_OP(NumType, op, arg)  (cpp2::impl::assert_not_zero<NumType, cpp2::impl::division_of(#op), (arg)>('_'))

//  The operand after `...` of a fold over `/`, `%`, `/=` or `%=`, so each
//  divisor of a left fold `(init / ... / xs)` and the last divisor of a right
//  fold `(xs / ... / last)`, which the division checks with the type of its
//  dividend. A left fold `(... / xs)` begins with `no_dividend`, which its
//  first element replaces unchecked.
template<typename D>
struct fold_divisor_t {
    D value;
#ifdef CPP2_USE_SOURCE_LOCATION
    std::source_location where;
#endif
};

constexpr auto fold_divisor(auto&& d CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) {
    return fold_divisor_t<decltype(d)>{CPP2_FORWARD(d) CPP2_SOURCE_LOCATION_ARG};
}

struct no_dividend {};

#ifdef CPP2_USE_SOURCE_LOCATION
    #define CPP2_FOLD_DIVISOR_WHERE , d.where
#else
    #define CPP2_FOLD_DIVISOR_WHERE
#endif
#define CPP2_FOLD_DIVISION(op, Op) \
template<typename N, typename D> \
constexpr auto operator op(N&& n, fold_divisor_t<D>&& d) -> decltype(auto) \
{ \
    return CPP2_FORWARD(n) op assert_not_zero<CPP2_TYPEOF(n), division::Op>(std::forward<D>(d.value) CPP2_FOLD_DIVISOR_WHERE); \
} \
template<typename D> \
constexpr auto operator op(no_dividend, fold_divisor_t<D>&& d) \
    -> std::conditional_t<std::is_lvalue_reference_v<D>, D, std::remove_cvref_t<D>> \
{ \
    return std::forward<D>(d.value); \
}
CPP2_FOLD_DIVISION(/, divide)
CPP2_FOLD_DIVISION(%, modulo)
CPP2_FOLD_DIVISION(/=, divide_assign)
CPP2_FOLD_DIVISION(%=, modulo_assign)
#undef CPP2_FOLD_DIVISION
#undef CPP2_FOLD_DIVISOR_WHERE


//-----------------------------------------------------------------------
// 
//  Subscript bounds checking - cases that would result in UB.
//  A container is checked when it has a size and is indexable by an integer,
//  as P3081 says, iterators or not. A container with a key_type, such as
//  std::flat_map, is indexed by key, so it is not checked, nor is one that
//  no_subscript_check marks.
//
template<typename X>
concept bounds_checked = requires (X const& x) { std::size(x); std::ssize(x); x[2]; } &&
                         !requires { typename X::key_type; } && !no_subscript_check<X>::value;

#define CPP2_ASSERT_IN_BOUNDS_IMPL \
    requires (std::is_integral_v<CPP2_TYPEOF(arg)> && requires { x[arg]; } && \
              bounds_checked<CPP2_TYPEOF(x)>) \
{ \
    auto max = [&]() -> auto { \
        if constexpr (std::is_signed_v<CPP2_TYPEOF(arg)>) { return std::ssize(x); } \
        else { return std::size(x); } \
    }; \
    /*  Not compared with 0 when unsigned, as a bool, which compilers warn of */ \
    auto nonnegative = [&]() -> bool { \
        if constexpr (std::is_signed_v<CPP2_TYPEOF(arg)>) { return 0 <= arg; } \
        else { return true; } \
    }; \
    if (!(nonnegative() && arg < max())) { \
        if (std::is_constant_evaluated()) { contract_violation_in_constant_evaluation(); } \
        auto msg = "out of bounds access attempt detected - attempted access at index " + std::to_string(arg) + ", "; \
        if (max() > 0 ) { \
            msg += "[min,max] range is [0," + std::to_string(max()-1) + "]"; \
        } \
        else { \
            msg += "but container is empty"; \
        } \
        bounds_safety.report_violation(msg.c_str()  CPP2_SOURCE_LOCATION_ARG); \
    } \
    return CPP2_FORWARD(x) [ arg ]; \
}

template<auto arg>
constexpr auto assert_in_bounds(auto&& x CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> decltype(auto)
    CPP2_ASSERT_IN_BOUNDS_IMPL

template<auto arg>
constexpr auto assert_in_bounds(auto&& x CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> decltype(auto)
{
    return CPP2_FORWARD(x) [ arg ];
}

constexpr auto assert_in_bounds(auto&& x, auto&& arg CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> decltype(auto)
    CPP2_ASSERT_IN_BOUNDS_IMPL

//  Converts to T only, by a user-defined conversion, so `x[converts_only_to<T>{}]`
//  is valid when an operator[] of `x` takes a T without converting it further
template<typename T>
struct converts_only_to { operator T const&() const; };

//  An index of a class or enum type that converts to an integer is converted
//  once, so the value checked is the one indexed by, unless an operator[]
//  takes the class itself
constexpr auto assert_in_bounds(auto&& x, auto&& arg CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> decltype(auto)
    requires (!std::is_integral_v<CPP2_TYPEOF(arg)> &&
              requires { requires std::is_integral_v<decltype(+arg)>; } &&
              !(std::is_class_v<CPP2_TYPEOF(arg)> &&
                requires { x[converts_only_to<CPP2_TYPEOF(arg)>{}]; }) &&
              requires { x[+arg]; } && bounds_checked<CPP2_TYPEOF(x)>)
{
    return assert_in_bounds(CPP2_FORWARD(x), +arg CPP2_SOURCE_LOCATION_ARG);
}

    constexpr auto assert_in_bounds(auto&& x, auto&& arg CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> decltype(auto)
{
    return CPP2_FORWARD(x) [ CPP2_FORWARD(arg) ];
}

//  The container is evaluated before the index, as in x[arg]
template<typename X>
struct in_bounds_subscript {
    X&& x;
#ifdef CPP2_USE_SOURCE_LOCATION
    std::source_location where;
#endif
    constexpr auto operator[](auto&& arg) const -> decltype(auto) {
        return assert_in_bounds(CPP2_FORWARD(x), CPP2_FORWARD(arg) CPP2_SOURCE_LOCATION_ARG);
    }
};

constexpr auto in_bounds(auto&& x CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) {
    return in_bounds_subscript<decltype(x)>{CPP2_FORWARD(x) CPP2_SOURCE_LOCATION_ARG};
}

#define CPP2_ASSERT_IN_BOUNDS(x,arg)         (cpp2::impl::in_bounds((x))[(arg)])
#define CPP2_ASSERT_IN_BOUNDS_LITERAL(x,arg) (cpp2::impl::assert_in_bounds<(arg)>(x))

#ifdef CPP2_NO_RTTI
// Compile-Time type name deduction for -fno-rtti builds
//
constexpr auto process_type_name(std::string_view name) -> std::string_view {
#if defined(__clang__) || defined(__GNUC__)
    constexpr auto type_prefix = std::string_view("T = ");
    constexpr auto types_close_parenthesis = ']';
#elif defined(_MSC_VER)
    constexpr auto type_prefix = std::string_view("type_name<");
    constexpr auto types_close_parenthesis = '>';
#endif
    auto pos = name.find(type_prefix);
    if (pos != name.npos) {
        name = name.substr(pos);
        name.remove_prefix(type_prefix.size());
    }

    pos = name.find_last_of(types_close_parenthesis);
    if (pos != name.npos) {
        name = name.substr(0, pos);
    }

#if defined(__GNUC__)
    constexpr auto type_separator = ';';
    pos = name.find(type_separator);
    if (pos != name.npos) {
        name = name.substr(0, pos);
    }
#endif

    return name;
}

template<typename T>
constexpr auto type_name() -> std::string_view {
#if defined(__clang__) || defined(__GNUC__)    
    constexpr auto ret = process_type_name(__PRETTY_FUNCTION__);
#elif defined(_MSC_VER)
    constexpr auto ret = process_type_name(__FUNCSIG__);
#else
    constexpr auto ret = "<cannot determine type>";
#endif
    return ret;
}

#endif 

//-----------------------------------------------------------------------
//
//  Support wrappers that unblock using this file in environments that
//  disable EH or RTTI
//
//  Note: This is not endorsing disabling those features, it's just
//        recognizing that disabling them is popular (e.g., games, WASM)
//        and so we should remove a potential adoption blocker... only a
//        few features in this file depend on EH or RTTI anyway, and
//        wouldn't be exercised in such an environment anyway so there
//        is no real net loss here
//
//-----------------------------------------------------------------------
//

[[noreturn]] auto Throw(auto&& x, [[maybe_unused]] char const* msg CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> void {
#ifdef CPP2_NO_EXCEPTIONS
    auto err = std::string{"exceptions are disabled with -fno-exceptions - attempted to throw exception with type \""};
 
    #ifdef CPP2_NO_RTTI
    err += type_name<std::remove_cvref_t<decltype(x)>>();
    #else 
    err += typeid(decltype(x)).name();
    #endif
    err += "\"";
    if (msg) {
        err += std::string{" and the message \""} + msg + "\"";
    }
    type_safety.report_violation( err.c_str() CPP2_SOURCE_LOCATION_ARG );
    std::exit(EXIT_FAILURE);
#else
    throw CPP2_FORWARD(x);
#endif
}

inline auto Uncaught_exceptions() -> int {
#ifdef CPP2_NO_EXCEPTIONS
    return 0;
#else
    return std::uncaught_exceptions();
#endif
}

template<typename T>
constexpr auto Dynamic_cast( [[maybe_unused]] auto&& x ) -> decltype(auto) {
#ifdef CPP2_NO_RTTI
    type_safety.report_violation( "'as' dynamic casting is disabled with -fno-rtti" );
    return nullptr;
#else
    return dynamic_cast<T>(CPP2_FORWARD(x));
#endif
}

template<typename T>
constexpr auto Typeid() -> decltype(auto) {
#ifdef CPP2_NO_RTTI
    type_safety.report_violation( "'any' dynamic casting is disabled with -fno-rtti" );
#else
    return typeid(T);
#endif
}

constexpr auto Typeid( [[maybe_unused]] auto&& x ) -> decltype(auto) {
#ifdef CPP2_NO_RTTI
    type_safety.report_violation( "'typeid' is disabled with -fno-rtti" );
#else
    return typeid(CPP2_FORWARD(x));
#endif
}

} // impl


//-----------------------------------------------------------------------
//
//  Arena objects for std::allocators
//
//  Note: cppfront translates "new" to "cpp2_new", so in Cpp2 code
//        these are invoked by simply "unique.new<T>" etc.
//
//-----------------------------------------------------------------------
//
struct {
    template<typename T>
    [[nodiscard]] auto cpp2_new(auto&& ...args) const -> std::unique_ptr<T> {
        //  One value that is already a `T`, or of a class derived from `T`,
        //  is copied or moved, as `braced` does: `T{x}` would take it as the
        //  one element of an initializer_list constructor
        if constexpr (sizeof...(args) == 1 &&
                      (std::is_base_of_v<std::remove_cv_t<T>, CPP2_TYPEOF(args)> && ...)) {
            return std::unique_ptr<T>( new T(CPP2_FORWARD(args)...) );
        }
        //  An array of unknown bound holds the values, as `T{args...}`
        else if constexpr (std::is_unbounded_array_v<T>) {
            return std::unique_ptr<T>( new std::remove_extent_t<T>[sizeof...(args)]{CPP2_FORWARD(args)...} );
        }
        //  Prefer { } to ( ) so that initializing a vector<int> with
        //  (10), (10, 20), and (10, 20, 30) is consistent
        else if constexpr (requires { T{CPP2_FORWARD(args)...}; }) {
            //  This is because apparently make_unique can't deal with list
            //  initialization of aggregates, even after P0960
            return std::unique_ptr<T>( new T{CPP2_FORWARD(args)...} );
        }
        else {
            return std::make_unique<T>(CPP2_FORWARD(args)...);
        }
    }
} inline unique;

[[maybe_unused]] struct {
    template<typename T>
    [[nodiscard]] auto cpp2_new(auto&& ...args) const -> std::shared_ptr<T> {
        //  Prefer { } to ( ) as noted for unique.new
        //
        //  Note this does mean we don't get the make_shared optimization a lot
        //  of the time -- we can restore that as soon as make_shared improves to
        //  allow list initialization. But the make_shared optimization isn't a
        //  huge deal anyway: it saves one allocation, but most of the cost of
        //  shared_ptrs is copying them and the allocation cost saving is probably
        //  outweighed by just a couple of shared_ptr copies; also, the make_shared
        //  optimization has the potential downside of keeping the raw storage
        //  alive longer when there are weak_ptrs. So, yes, we can and should
        //  restore the make_shared optimization as soon as make_shared supports
        //  list init, but I don't think it's all that important AFAIK
        if constexpr (requires { T{CPP2_FORWARD(args)...}; }) {
            //  Why this calls 'unique.new': The workaround to use { } initialization
            //  requires calling naked 'new' to allocate the object separately anyway,
            //  so reuse the unique.new path that already does that (less code
            //  duplication, plus encapsulate the naked 'new' in one place)
            return unique.cpp2_new<T>(CPP2_FORWARD(args)...);
        }
        else {
            return std::make_shared<T>(CPP2_FORWARD(args)...);
        }
    }
} inline shared;

template<typename T>
[[nodiscard]] auto cpp2_new(auto&& ...args) -> std::unique_ptr<T> {
    return unique.cpp2_new<T>(CPP2_FORWARD(args)...);
}



namespace impl {

//-----------------------------------------------------------------------
//
//  in<T>       For "in" parameter
//
//-----------------------------------------------------------------------
//
template<typename T>
constexpr bool prefer_pass_by_value =
    sizeof(T) <= 2*sizeof(void*)
    && std::is_trivially_copy_constructible_v<T>;

template<typename T>
    requires std::is_class_v<T> || std::is_union_v<T> || std::is_array_v<T> || std::is_function_v<T>
constexpr bool prefer_pass_by_value<T> = false;

//  A reference type, as `cpp1_rvalue_ref<T>`, is passed as itself
template<typename T>
    requires (!std::is_void_v<T>)
using in =
    std::conditional_t <
        std::is_reference_v<T>,
        T,
        std::conditional_t <
            prefer_pass_by_value<T>,
            T const,
            T const&
        >
    >;


//-----------------------------------------------------------------------
//
//  Initialization: These are closely related...
//
//  deferred_init<T>    For deferred-initialized local object
//
//  out<T>              For out parameter
//
//-----------------------------------------------------------------------
//
template<typename T>
class deferred_init {
    static_assert(!std::is_reference_v<T>, "cpp2:reference-without-initializer: an object without an initializer cannot have a "
        "reference type - a reference is bound where it is declared");
    //  A union member, which a constant evaluation can construct
    union { std::remove_cv_t<T> obj; };
    bool init = false;

    constexpr auto t() -> T& { return obj; }

    template<typename U>
    friend class out;

    constexpr auto destroy() -> void { if (init) { std::destroy_at(std::addressof(obj)); }  init = false; }

public:
    constexpr  deferred_init() noexcept       { }
    constexpr ~deferred_init() noexcept       { destroy(); }
    constexpr auto value()     noexcept -> T& { cpp2_default.enforce(init);  return t(); }

    constexpr auto construct(auto&& ...args) -> void { construct_from([&]{ return T{CPP2_FORWARD(args)...}; }); }

    //  Constructs from the prvalue `make()` returns, which needs no copy or move,
    //  except in a constant evaluation, which cannot use placement new
    constexpr auto construct_from(auto&& make) -> void {
        cpp2_default.enforce(!init);
        if constexpr (std::is_move_constructible_v<std::remove_cv_t<T>>) {
            if (std::is_constant_evaluated()) {
                std::construct_at(std::addressof(obj), make());
                init = true;
                return;
            }
        }
        ::new (static_cast<void*>(std::addressof(obj))) std::remove_cv_t<T>(make());
        init = true;
    }
};


template<typename T>
class out {
    //  Not going to bother with std::variant here
    union {
        T* t;
        deferred_init<T>* dt;
    };
    out<T>* ot = {};
    bool has_t;

    //  Each out in a chain contains its own uncaught_count ...
    int  uncaught_count   = std::is_constant_evaluated() ? 0 : Uncaught_exceptions();
    //  ... but all in a chain share the topmost called_construct_
    bool called_construct_ = false;

public:
    constexpr out(T*                 t_) noexcept :  t{ t_}, has_t{true}       { cpp2_default.enforce( t); }
    constexpr out(deferred_init<T>* dt_) noexcept : dt{dt_}, has_t{false}      { cpp2_default.enforce(dt); }
    constexpr out(out<T>*           ot_) noexcept : ot{ot_}, has_t{ot_->has_t} { cpp2_default.enforce(ot);
        if (has_t) {  t = ot->t;  }
        else       { dt = ot->dt; }
    }

    //  A moved-to out, such as the argument a UFCS call forwards, joins the
    //  chain of the temporary it is moved from, which outlives it, so the
    //  temporary undoes a construction if its full expression throws later
    constexpr out(out&& o) noexcept : out(&o) { }
    constexpr out(out const&) noexcept = default;

    constexpr auto called_construct() -> bool& {
        if (ot) { return ot->called_construct(); }
        else    { return called_construct_; }
    }

    //  In the case of an exception, if the parameter was uninitialized
    //  then leave it in the same state on exit (strong guarantee)
    constexpr ~out() {
        if (called_construct() && !std::is_constant_evaluated() && uncaught_count != Uncaught_exceptions()) {
            cpp2_default.enforce(!has_t);
            dt->destroy();
            called_construct() = false;
        }
    }

    constexpr auto construct(auto&& ...args) -> void {
        if (has_t || called_construct()) {
            if constexpr (requires { *t = T(CPP2_FORWARD(args)...); }) {
                cpp2_default.enforce( t );
                *t = T(CPP2_FORWARD(args)...);
            }
            else {
                cpp2_default.report_violation("attempted to copy assign, but copy assignment is not available");
            }
        }
        else {
            cpp2_default.enforce( dt );
            if (dt->init) {
                if constexpr (requires { *t = T(CPP2_FORWARD(args)...); }) {
                    dt->value() = T(CPP2_FORWARD(args)...);
                }
                else {
                    cpp2_default.report_violation("attempted to copy assign, but copy assignment is not available");
                }
            }
            else {
                dt->construct(CPP2_FORWARD(args)...);
                called_construct() = true;
            }
        }
    }

    constexpr auto construct_from(auto&& make) -> void {
        if (!has_t && !called_construct() && !dt->init) {
            dt->construct_from(make);
            called_construct() = true;
        }
        else if constexpr (requires { *t = make(); }) {
            value() = make();
        }
        else {
            cpp2_default.report_violation("attempted to copy assign, but copy assignment is not available");
        }
    }

    constexpr auto value() noexcept -> T& {
        if (has_t) {
            cpp2_default.enforce( t );
            return *t;
        }
        else {
            cpp2_default.enforce( dt );
            return dt->value();
        }
    }
};

}

//  A deferred local or an `out` parameter holds a `T`.
template <typename T> struct owns_data<impl::deferred_init<T>> { using data = impl::data_of<T>; };
template <typename T> struct owns_data<impl::out<T>> { using data = impl::data_of<T>; };

namespace impl {


//  `T{x}` for one value `x`, except that an `x` that is already a `T`, or of
//  a class derived from `T`, is copied or moved: `T{x}` would take it as the
//  one element of an initializer_list constructor, as
//  `std::vector<std::any>{v}` does. An lvalue reference `T` binds an
//  lvalue, since a temporary would not outlive the call, and an rvalue
//  reference binds `x`, as GCC's `T{x}` does not
//
template<typename T, typename X>
constexpr auto braced(X&& x) -> T
{
    if constexpr (std::is_reference_v<T>) {
        static_assert(std::is_lvalue_reference_v<X> || std::is_rvalue_reference_v<T>,
            "cpp2:dangling-reference: a reference initialized from a temporary would dangle");
        return CPP2_FORWARD(x);
    }
    else if constexpr (std::is_same_v<std::remove_cvref_t<X>, std::remove_cv_t<T>> ||
                       std::is_base_of_v<std::remove_cv_t<T>, std::remove_cvref_t<X>>) {
        return T(CPP2_FORWARD(x));
    }
    else {
        return T{CPP2_FORWARD(x)};
    }
}

//  `braced_constant<T>{x}` returns a constant `x` as a `T` that may be a
//  reference: for a reference a `braced_reference<T>`, which binds `x` as
//  `braced` does, where GCC's `T{x}` makes a temporary, and otherwise `T`, so
//  `T{x}` keeps the value of a constant that fits a narrower type
//
template<typename T>
struct braced_reference
{
    T value;

    template<typename X>
    constexpr braced_reference(X&& x) : value(braced<T>(CPP2_FORWARD(x))) { }

    constexpr operator T() const { return static_cast<T>(value); }
};

template<typename T>
using braced_constant = std::conditional_t<std::is_reference_v<T>, braced_reference<T>, T>;

//  Assigns one value `m = (x)`: `m = x` when `x` is an `M` or of a class
//  derived from `M`, as `braced<M>(x)` copies it, since `m = {x}` would take
//  such an `x` as an initializer_list's one element; else `m = {x}`, which
//  rejects narrowing; else, for an `x` not of arithmetic type, `m = x`, as
//  for an assignment template; else `m = M{x}`, which may call an explicit
//  constructor, as `m: M = (x)` does. `m` may be a proxy such as
//  std::vector<bool>'s element
//
template<typename T, typename X>
constexpr auto assign_one(T&& m, X&& x) -> void
{
    using M = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<std::remove_cvref_t<X>, M> ||
                  std::is_base_of_v<M, std::remove_cvref_t<X>>) {
        m = CPP2_FORWARD(x);
    }
    else if constexpr (requires { m = {CPP2_FORWARD(x)}; }) {
        m = {CPP2_FORWARD(x)};
    }
    else if constexpr (!std::is_arithmetic_v<std::remove_cvref_t<X>> &&
                       requires { m = CPP2_FORWARD(x); }) {
        m = CPP2_FORWARD(x);
    }
    else if constexpr (requires { M{CPP2_FORWARD(x)}; }) {
        m = M{CPP2_FORWARD(x)};
    }
    else {
        m = {CPP2_FORWARD(x)};
    }
}

//  Assigns the default value `m = ()`: `m = M{}`, rather than what `{}`
//  converts to, else `m = {}`, for a proxy such as std::vector<bool>'s
//  element, which has no default value of its own
//
template<typename T>
constexpr auto assign_default(T&& m) -> void
{
    using M = std::remove_cvref_t<T>;
    if constexpr (requires { M{}; }) {
        m = M{};
    }
    else {
        m = {};
    }
}

//  The type of the value that sets a member from a list, `m = assigned_type<M>{a, b}`:
//  `M`, or the `value_type` of an `M` without a move assignment that is assignable
//  from its `value_type`, as a `std::atomic`
//
template<typename M>
struct assigned_value { using type = M; };

template<typename M>
    requires (!std::is_move_assignable_v<M>) && requires { typename M::value_type; } &&
        std::is_assignable_v<M&, typename M::value_type>
struct assigned_value<M> { using type = typename M::value_type; };

template<typename M>
using assigned_type = typename assigned_value<M>::type;

//  Sets a member from the one value `x` of its default initializer `m: M = (x)`:
//  `m = x` when `M` is assignable from `x`, else `m = M{x}`
//
template<typename M, typename X>
constexpr auto assign_braced(M& m, X&& x) -> void
{
    if constexpr (std::is_assignable_v<M&, X&&>) {
        m = CPP2_FORWARD(x);
    }
    else {
        m = M{CPP2_FORWARD(x)};
    }
}

//  The operand by which a base `B` is set from the one value `x`, as
//  `B::operator=(assign_operand<B>(x))`: `x` when `B` is assignable from
//  `x`, else `B{x}`, as `assign_braced` sets a member, which an abstract
//  `B` cannot construct
//
template<typename B, typename X>
constexpr auto assign_operand(X&& x) -> decltype(auto)
{
    if constexpr (std::is_assignable_v<B&, X&&>) {
        return CPP2_FORWARD(x);
    }
    else {
        static_assert(
            !std::is_abstract_v<B>,
            "cpp2:abstract-base-assignment: an abstract base is set from one value only by an assignment it declares from that value - leave it with 'B = _;' or set its members"
        );
        return B{CPP2_FORWARD(x)};
    }
}


} // impl



//-----------------------------------------------------------------------
//
//  to_string for string interpolation
//
//-----------------------------------------------------------------------
//
//  For use when returning "no such thing", such as
//  when customizing "as" for std::variant
struct nonesuch_ {
    auto operator==(auto const&) -> bool { return false; }
};
constexpr inline nonesuch_ nonesuch;

//  Suppress spurious MSVC warnings about unreachable code
#ifdef _MSC_VER
#pragma warning( push )
#pragma warning( disable : 4702 )
#endif
//  A std::integral_constant, such as the std::true_type that `x is T` may return
template< typename X >
concept integral_constant_like = requires {
    requires std::is_base_of_v<std::integral_constant<typename X::value_type, X::value>, X>;
};

//  The text of a value with no conversion to text, which warns where an
//  interpolation or a to_string call converts it
template<typename X>
[[deprecated("no conversion to text exists for this type - give it a to_string() member, a free to_string(x), a cpp2::to_string overload or an operator<<")]]
inline auto no_text_conversion() -> std::string
{
    return "(customize me - no cpp2::to_string overload exists for this type)";
}

//  A proxy for one bit, such as a std::vector<bool> or std::bitset element:
//  a class that converts to bool and has flip()
template<typename X>
concept bit_reference = std::is_class_v<X> && std::is_convertible_v<X, bool>
    && requires (X& x) { x.flip(); };

//  A std::atomic, whose text is that of the value it holds
template<typename X>
constexpr bool is_atomic = false;
template<typename X>
constexpr bool is_atomic<std::atomic<X>> = true;

//  A free to_string(x) that argument-dependent lookup finds, which UFCS
//  x.to_string() calls: the deleted template hides cpp2::to_string, and loses
//  to a function that takes an X and is not a template
namespace adl_text {
    template<typename X> void to_string(X const&) = delete;
    template<typename X>
    concept has_to_string = requires (X const& x) { { to_string(x) } -> std::convertible_to<std::string>; };
    inline auto call_to_string(auto const& x) -> std::string { return to_string(x); }
}

//  A range with a conversion to text of its own, a member or free to_string or
//  an operator<<, which comes before std::format's text of it as a range
template<typename X>
concept range_with_own_text = std::ranges::input_range<X const> && (
    requires (X const& x) { { x.to_string() } -> std::convertible_to<std::string>; } ||
    adl_text::has_to_string<X> ||
    requires (X const& x) { { (std::stringstream() << x).str() } -> std::convertible_to<std::string>; });

//  An enumeration whose text is its underlying integer: one with no free
//  to_string, and unscoped (std::to_string converts it) or with no operator<<
template<typename X>
concept enum_as_integer = std::is_enum_v<X> && !adl_text::has_to_string<X> && (
    requires (X const& x) { std::to_string(x); } ||
    !requires (X const& x) { std::stringstream() << x; });

//  A character type other than char, as its character encoded in UTF-8; a
//  value that is no Unicode scalar value is U+FFFD
inline auto char_to_utf8(char32_t c) -> std::string
{
    if ((c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF) { c = 0xFFFD; }
    if (c < 0x80) { return std::string(1, char(c)); }
    if (c < 0x800) { return { char(0xC0 | (c >> 6)), char(0x80 | (c & 0x3F)) }; }
    if (c < 0x10000) { return { char(0xE0 | (c >> 12)), char(0x80 | ((c >> 6) & 0x3F)), char(0x80 | (c & 0x3F)) }; }
    return { char(0xF0 | (c >> 18)), char(0x80 | ((c >> 12) & 0x3F)), char(0x80 | ((c >> 6) & 0x3F)), char(0x80 | (c & 0x3F)) };
}

inline auto to_string(auto const& x) -> std::string
{
    using X = CPP2_TYPEOF(x);

    //  Handle degenerate case
    if constexpr (std::is_same_v<X, std::string>) {
        return x;
    }

    //  Else a std::atomic as the value it holds
    else if constexpr (is_atomic<X>) {
        return cpp2::to_string(x.load());
    }

    //  Else customize bool, also a bit reference
    else if constexpr (std::is_same_v<X, bool> || bit_reference<X>) {
        return x ? "true" : "false";
    }

    //  Else the null pointer constant by its name
    else if constexpr (std::is_null_pointer_v<X>) {
        return "nullptr";
    }

    //  Else a std::integral_constant by its value
    else if constexpr (integral_constant_like<X>) {
        return cpp2::to_string(X::value);
    }

    //  Else customize char (before int), also char8_t as its code unit
    else if constexpr (std::is_same_v<X, char> || std::is_same_v<X, char8_t>) {
        return std::string(1, char(x));
    }

    //  Else the other character types as their character
    else if constexpr (is_any<X, wchar_t, char16_t, char32_t>) {
        return char_to_utf8(char32_t(x));
    }

    //  Else prefer string_view if available, which includes char*
    else if constexpr (std::is_convertible_v<X, std::string_view>) {
        return std::string{ x };
    }

#if defined(__cpp_lib_format) || (defined(_MSC_VER) && _MSC_VER >= 1929)
    //  Else as std::format formats it, as with a format specification: a
    //  floating-point value in the shortest form that reads back as it, a
    //  range without its own text, or a type with a std::formatter
    else if constexpr (std::is_default_constructible_v<std::formatter<X, char>>
        && !range_with_own_text<X>) {
        return std::format("{}", x);
    }
#endif

    //  Else prefer a member to_string() if available
    else if constexpr( requires { { x.to_string() } -> std::convertible_to<std::string>; } ) {
        return x.to_string();
    }

    //  Else a free to_string(x), as UFCS calls it
    else if constexpr (adl_text::has_to_string<X>) {
        return adl_text::call_to_string(x);
    }

    //  Else an enumeration, as std::byte, by its underlying integer
    else if constexpr (enum_as_integer<X>) {
        return cpp2::to_string(+static_cast<std::underlying_type_t<X>>(x));
    }

    //  Else prefer std::to_string if available
    else if constexpr( requires { std::to_string(x); } ) {
        return std::to_string(x);
    }

    //  Else prefer streaming << if available
    else if constexpr( requires { { (std::stringstream() << x).str() } -> std::convertible_to<std::string>; } ) {
        return (std::stringstream() << x).str();
    }

    //  Else complain about a 'nonesuch' result
    else if constexpr( std::is_same_v<X, nonesuch_> ) {
        return "(invalid type)";
    }

    //  Else prompt to customize
    else {
        return no_text_conversion<X>();
    }
}
#ifdef _MSC_VER
#pragma warning( pop )
#endif

inline auto to_string(std::same_as<std::any> auto const&) -> std::string
{
    return "std::any";
}

template <typename... Ts>
inline auto to_string(std::variant<Ts...> const& v) -> std::string;

template < typename T, typename U>
inline auto to_string(std::pair<T,U> const& p) -> std::string;

template < typename... Ts>
inline auto to_string(std::tuple<Ts...> const& t) -> std::string;

template<typename T>
inline auto to_string(std::reference_wrapper<T> const& r) -> std::string;

template<typename T>
inline auto to_string(std::optional<T> const& o) -> std::string {
    if (o.has_value()) {
        return cpp2::to_string(o.value());
    }
    return "(empty)";
}

template <typename... Ts>
inline auto to_string(std::variant<Ts...> const& v) -> std::string
{
    if (v.valueless_by_exception()) return "(empty)";

    return std::visit([](auto&& arg) -> std::string {
        //  A std::monostate alternative is empty, and is not converted to text
        if constexpr (std::is_same_v<CPP2_TYPEOF(arg), std::monostate>) {
            return "(empty)";
        }
        else {
            return cpp2::to_string(arg);
        }
    }, v);
}

//  A std::pair or std::tuple that std::format formats as it, as a range's
//  elements are, `(1, "a")`; else as the text of its elements
template < typename T, typename U>
inline auto to_string(std::pair<T,U> const& p) -> std::string
{
#if defined(__cpp_lib_format) || (defined(_MSC_VER) && _MSC_VER >= 1929)
    if constexpr (std::is_default_constructible_v<std::formatter<std::pair<T,U>, char>>) {
        return std::format("{}", p);
    }
#endif
    return "(" + cpp2::to_string(p.first) + ", " + cpp2::to_string(p.second) + ")";
}

template < typename... Ts>
inline auto to_string(std::tuple<Ts...> const& t) -> std::string
{
#if defined(__cpp_lib_format) || (defined(_MSC_VER) && _MSC_VER >= 1929)
    if constexpr (std::is_default_constructible_v<std::formatter<std::tuple<Ts...>, char>>) {
        return std::format("{}", t);
    }
#endif
    if constexpr (sizeof...(Ts) == 0) {
        return "()";
    } else {
        std::string out = "(" + cpp2::to_string(std::get<0>(t));
        std::apply([&out](auto&&, auto&&... args) {
            ((out += ", " + cpp2::to_string(args)), ...);
        }, t);
        out += ")";
        return out;
    }
}

//  A std::reference_wrapper as the value it refers to
template<typename T>
inline auto to_string(std::reference_wrapper<T> const& r) -> std::string
{
    return cpp2::to_string(r.get());
}

//  MSVC supports it but doesn't define __cpp_lib_format until the ABI stablizes, but here
//  don't care about that, so consider it as supported since VS 2019 16.10 (_MSC_VER 1929)
#if defined(__cpp_lib_format) || (defined(_MSC_VER) && _MSC_VER >= 1929)
template<typename T>
constexpr bool is_reference_wrapper = false;
template<typename T>
constexpr bool is_reference_wrapper<std::reference_wrapper<T>> = true;

inline auto to_string(auto&& value, std::string_view fmt) -> std::string
{
    if constexpr (integral_constant_like<CPP2_TYPEOF(value)>) {
        auto v = CPP2_TYPEOF(value)::value;
        return std::vformat(fmt, std::make_format_args(v));
    }
    else if constexpr (is_reference_wrapper<CPP2_TYPEOF(value)>) {
        return to_string(value.get(), fmt);
    }
    else if constexpr (is_atomic<CPP2_TYPEOF(value)>) {
        return to_string(value.load(), fmt);
    }
    else if constexpr (bit_reference<CPP2_TYPEOF(value)>) {
        bool b = value;
        return std::vformat(fmt, std::make_format_args(b));
    }
    else if constexpr (std::is_default_constructible_v<std::formatter<CPP2_TYPEOF(value), char>>
        && !range_with_own_text<CPP2_TYPEOF(value)>) {
        return std::vformat(fmt, std::make_format_args(value));
    }
    else if constexpr (enum_as_integer<CPP2_TYPEOF(value)>) {
        return to_string(+static_cast<std::underlying_type_t<CPP2_TYPEOF(value)>>(value), fmt);
    }
    //  Else a type std::format cannot format, or a range with its own text, as its text
    else {
        auto text = cpp2::to_string(value);
        return std::vformat(fmt, std::make_format_args(text));
    }
}
#else
inline auto to_string(auto&& value, std::string_view) -> std::string
{
    //  This Cpp1 implementation does not support <format>-ted string interpolation
    //  so the best we can do is ignore the formatting request (degraded operation
    //  seems better than a dynamic error message string or a hard error)
    return to_string(CPP2_FORWARD(value));
}
#endif


namespace impl {

//  A piece of an interpolated string literal: a literal's characters, a null
//  character included, or a converted value
struct concat_piece {
    std::string_view text;
    template<std::size_t N>
    constexpr concat_piece(char const (&literal)[N]) : text{literal, N - 1} { }
    constexpr concat_piece(std::string const& value) : text{value} { }
};

//  An interpolated string literal joins its pieces with one braced list,
//  which evaluates them left to right
constexpr auto concat(std::initializer_list<concat_piece> pieces) -> std::string
{
    auto size = std::size_t{0};
    for (auto piece : pieces) {
        size += piece.text.size();
    }
    auto result = std::string{};
    result.reserve(size);
    for (auto piece : pieces) {
        result += piece.text;
    }
    return result;
}

//-----------------------------------------------------------------------
//
//  is and as
//
//-----------------------------------------------------------------------
//

//-------------------------------------------------------------------------------------------------------------
//  Built-in is
//

//  For designating "holds no value" -- used only with is, not as
//  TODO: Does this really warrant a new synonym? Perhaps "is void" is enough
using empty = void;


//  Templates
//
template <template <typename...> class C, typename X>
constexpr auto is( X&& ) {
    if constexpr (specialization_of_template<X, C>) {
        return std::true_type{};
    }
    else {
        return std::false_type{};
    }
}

template <template <typename, auto> class C, typename X>
constexpr auto is( X&& ) {
    if constexpr (specialization_of_template_type_and_nttp<X, C>) {
        return std::true_type{};
    }
    else {
        return std::false_type{};
    }
}

template <template <auto...> class C, typename X>
constexpr auto is( X&& ) {
    if constexpr (specialization_of_template_nttp<X, C>) {
        return std::true_type{};
    }
    else {
        return std::false_type{};
    }
}

//  Types
//
template< typename C, typename X >
constexpr auto is( X const& x ) -> auto {
    if constexpr (
        std::is_same_v<std::remove_cv_t<C>, std::remove_cv_t<X>>
        || std::is_base_of_v<C, X>
    )
    {
        return std::true_type{};
    }
    //  A downcast from a class without a virtual function cannot be tested
    else if constexpr (
        std::is_base_of_v<X, C>
        && !std::is_polymorphic_v<X>
    )
    {
        static_assert(
            dependent_false<C>::value,
            "cpp2:downcast-not-polymorphic: 'is' cannot test a downcast from a class that is not polymorphic, which has no virtual function"
            );
        return false;
    }
    else if constexpr (
        std::is_polymorphic_v<C>
        && std::is_polymorphic_v<X>
    )
    {
#ifdef CPP2_NO_RTTI
        static_assert(
            dependent_false<C>::value,
            "cpp2:downcast-without-rtti: 'is' cannot test a downcast with -fno-rtti, which disables dynamic_cast"
            );
#endif
        return Dynamic_cast<C const*>(&x) != nullptr;
    }
    else if constexpr (
        (
            std::is_same_v<X, std::nullptr_t>
            || requires { *x; X(); }
        )
        && std::is_same_v<C, empty>
    )
    {
        return x == X();
    }
    //  A pointer is tested by its pointee, which the cv-qualifiers of
    //  C's pointee do not change; a 'void*' is only a 'void*'. A test that
    //  is static for the pointee, as for a base, does not depend on null.
    else if constexpr (
        std::is_pointer_v<C>
        && std::is_pointer_v<X>
    )
    {
        using P = std::remove_cv_t<std::remove_pointer_t<C>>;
        if constexpr (std::is_void_v<std::remove_pointer_t<X>>) {
            return std::bool_constant<std::is_void_v<P>>{};
        }
        else if constexpr (std::is_same_v<decltype(is<P>(*x)), std::true_type>
                           || std::is_same_v<decltype(is<P>(*x)), std::false_type>) {
            return decltype(is<P>(*x)){};
        }
        else {
            if (x != nullptr) {
                return bool{is<P>(*x)};
            }
            return false;
        }
    }
    else {
        return std::false_type{};
    }
}


//  Values: `std::false_type` for a value that can never match `x`
//
constexpr auto is( auto const& x, auto&& value ) -> auto
{
    //  Value with customized operator_is case
    if constexpr (valid_custom_is_operator<CPP2_TYPEOF(x), decltype(value)>) {
        return static_cast<bool>(x.op_is(value));
    }

    //  Predicate case
    else if constexpr (valid_predicate<decltype(value), decltype(x)>) {
        return static_cast<bool>(value(x));
    }

    //  Value equality case: C/C++ arrays or individual values
    else if constexpr (std::is_array_v<CPP2_TYPEOF(x)> && std::is_array_v<CPP2_TYPEOF(value)>) {
        if (std::ssize(x) == std::ssize(value)) {
            return std::equal( std::begin(x), std::end(x), std::begin(value));
        }
        return false;
    }
    else if constexpr (requires{ bool{x == value}; }) {
        return bool{x == value};
    }
    else {
        return std::false_type{};
    }
}

//-----------------------------------------------------------------------
//
//  and "is predicate" for generic function used as predicate, for a subject
//  that is no std::variant, std::optional, std::expected or std::any, whose
//  own `is` takes a predicate, of the value it holds or of itself
//

template <typename X>
constexpr bool holds_tested_value =
    specialization_of_template<X, std::variant> || specialization_of_template<X, std::optional>
    || std::is_same_v<X, std::any>
#ifdef __cpp_lib_expected
    || specialization_of_template<X, std::expected>
#endif
    ;

template <typename X>
    requires (!holds_tested_value<X>)
constexpr auto is( X const& x, bool (*value)(X const&) ) -> bool {
    return value(x);
}

//-------------------------------------------------------------------------------------------------------------
//  Built-in as
//

//  The 'as' cast functions are <To, From> so use that order here
//  If it's confusing, we can switch this to <From, To>

template< typename To, typename From >
constexpr auto is_unsafe_pointer_conversion_v =
    std::is_pointer_v<To>
    && std::is_pointer_v<From>
// Work around Clang <= 15 C++20 mode not conforming to C++20 P0929
#if (defined(__clang_major__) && __clang_major__ <= 15)
    && !std::is_same_v<std::remove_cvref_t<To>, void*>
#else
    && !requires (To t, From f) { t = f; }
#endif
    ;

//  A pointer to a polymorphic base cast to a pointer to a type derived from
//  it, or to another polymorphic class (a cross-cast), which 'as' checks with
//  dynamic_cast
template< typename To, typename From >
constexpr auto is_dynamic_pointer_downcast_v =
    std::is_pointer_v<To>
    && std::is_pointer_v<From>
    && (std::is_base_of_v<std::remove_cv_t<std::remove_pointer_t<From>>, std::remove_cv_t<std::remove_pointer_t<To>>>
        || (std::is_polymorphic_v<std::remove_cv_t<std::remove_pointer_t<From>>>
            && std::is_polymorphic_v<std::remove_cv_t<std::remove_pointer_t<To>>>
            && !std::is_base_of_v<std::remove_cv_t<std::remove_pointer_t<To>>, std::remove_cv_t<std::remove_pointer_t<From>>>))
    && requires (From f) { dynamic_cast<To>(f); }
    ;

//  A polymorphic class cast to a class derived from it or to another
//  polymorphic class, or a pointer to one cast to a pointer to such a class,
//  which 'as' checks with dynamic_cast
template< typename To, typename From >
constexpr auto is_polymorphic_downcast_v =
    std::is_pointer_v<To> == std::is_pointer_v<From>
    && std::is_polymorphic_v<std::remove_cv_t<std::remove_pointer_t<From>>>
    && !std::is_same_v<std::remove_cv_t<std::remove_pointer_t<To>>, std::remove_cv_t<std::remove_pointer_t<From>>>
    && (std::is_base_of_v<std::remove_cv_t<std::remove_pointer_t<From>>, std::remove_cv_t<std::remove_pointer_t<To>>>
        || (std::is_polymorphic_v<std::remove_cv_t<std::remove_pointer_t<To>>>
            && !std::is_base_of_v<std::remove_cv_t<std::remove_pointer_t<To>>, std::remove_cv_t<std::remove_pointer_t<From>>>))
    ;

template <typename... Ts>
constexpr auto program_violates_type_safety_guarantee = sizeof...(Ts) < 0;

//  An integer other than bool cast to bool, which 'as' rejects for `x != 0`
template< typename To, typename From >
constexpr auto is_integer_as_bool_v =
    std::is_same_v<To, bool> && std::is_integral_v<From> && !std::is_same_v<From, bool>;

//  For literals we can check for safe 'narrowing' at a compile time (e.g., 1 as std::size_t)
template< typename C, auto x >
constexpr bool is_castable_v =
    std::is_integral_v<C> &&
    std::is_integral_v<CPP2_TYPEOF(x)> &&
    !(static_cast<CPP2_TYPEOF(x)>(static_cast<C>(x)) != x ||
        (
            (std::is_signed_v<C> != std::is_signed_v<CPP2_TYPEOF(x)>) &&
            ((static_cast<C>(x) < C{}) != (x < CPP2_TYPEOF(x){}))
        )
    );

//  An integer constant that a floating-point type represents exactly
template< typename C, auto x >
constexpr bool is_exact_floating_v = [] {
    using X = CPP2_TYPEOF(x);
    if constexpr (std::is_floating_point_v<C> && std::is_integral_v<X> && !std::is_same_v<X, bool>) {
        using U = std::make_unsigned_t<X>;
        //  Every value fits, else the shift is narrower than U
        if constexpr (std::numeric_limits<C>::digits >= std::numeric_limits<U>::digits) {
            return true;
        }
        else {
            auto magnitude = U(x);
            if constexpr (std::is_signed_v<X>) { if (x < 0) { magnitude = U(0) - U(x); } }
            return magnitude <= (U(1) << std::numeric_limits<C>::digits);
        }
    }
    else {
        return false;
    }
}();

//  As
//

template< typename C, auto x >
    requires (std::is_arithmetic_v<C> && std::is_arithmetic_v<CPP2_TYPEOF(x)>)
constexpr auto as() -> auto
{
    if constexpr ( is_castable_v<C, x> || is_exact_floating_v<C, x> ) {
        return static_cast<C>(x);
    } else {
        return nonesuch;
    }
}

template< typename C, auto x >
    requires (std::is_same_v<C, std::string> && std::is_integral_v<CPP2_TYPEOF(x)>)
constexpr auto as() -> auto
{
    return cpp2::to_string(CPP2_FORWARD(x));
}

//  A `@newtype`, `@quantity` or `@unit` type (cppfrontier experiment
//  `newtype`) constructible from the literal without narrowing
template< typename C, auto x >
    requires (requires { typename C::cpp2_newtype_rep; C{x}; })
constexpr auto as() -> auto
{
    return C{x};
}

//  Work around MSVC modules bugs: source_location doesn't work correctly if imported via a module
#if defined(_MSC_VER) && defined(CPP2_IMPORT_STD)
    #define CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT_AS
    #define CPP2_SOURCE_LOCATION_ARG_AS
#else
    #define CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT_AS    CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT
    #define CPP2_SOURCE_LOCATION_ARG_AS                   CPP2_SOURCE_LOCATION_ARG
#endif

//  An `as` in a requires clause or a type passes no location: Clang cannot
//  mangle a default `std::source_location::current()` in a template's signature
#if defined(CPP2_USE_SOURCE_LOCATION) && !(defined(_MSC_VER) && defined(CPP2_IMPORT_STD))
    #define CPP2_SOURCE_LOCATION_NONE_AS                  , std::source_location{}
#else
    #define CPP2_SOURCE_LOCATION_NONE_AS
#endif
//  Whether `as<C>` of a `std::any`, `std::optional`, `std::expected` or
//  `std::variant` `x` can return a `C` it holds: any `C` of a `std::any`, the
//  value type or a base of it of a `std::optional` or `std::expected`, and an
//  alternative of a `std::variant`, whatever the cv-qualifiers of `C`
template< typename C, typename X >
constexpr bool can_hold_as = false;

template< typename X >
constexpr bool is_expected_v = false;

#ifdef __cpp_lib_expected
template< typename C, typename T, typename E >
constexpr bool can_hold_as<C, std::expected<T, E>> =
    !std::is_void_v<T> && (std::is_same_v<std::remove_cv_t<C>, T> || std::is_base_of_v<std::remove_cv_t<C>, T>);

template< typename T, typename E >
constexpr bool is_expected_v<std::expected<T, E>> = true;
#endif

template< typename C >
constexpr bool can_hold_as<C, std::any> = true;

template< typename C, typename T >
constexpr bool can_hold_as<C, std::optional<T>> =
    std::is_same_v<std::remove_cv_t<C>, T> || std::is_base_of_v<std::remove_cv_t<C>, T>;

//  Whether `as<C>` of a `std::optional` `x` of a pointer returns its value
//  converted to `C`, a pointer to a base of its pointee
template< typename C, typename X >
constexpr bool optional_pointer_upcast = false;

template< typename C, typename T >
constexpr bool optional_pointer_upcast<C, std::optional<T>> =
    std::is_pointer_v<C> && std::is_pointer_v<T> && !std::is_same_v<std::remove_cv_t<C>, T>
    && std::is_base_of_v<std::remove_cv_t<std::remove_pointer_t<C>>, std::remove_cv_t<std::remove_pointer_t<T>>>
    && std::is_convertible_v<T, C>;

template< typename C, typename... Ts >
constexpr bool can_hold_as<C, std::variant<Ts...>> = (std::is_same_v<std::remove_cv_t<C>, std::remove_cv_t<Ts>> || ...);

//  Whether a `std::variant` has a const alternative that `as<C>` may return
template< typename C, typename X >
constexpr bool has_const_alternative = false;

template< typename C, typename... Ts >
constexpr bool has_const_alternative<C, std::variant<Ts...>> =
    ((std::is_const_v<Ts> && std::is_same_v<std::remove_cv_t<C>, std::remove_cv_t<Ts>>) || ...);

template< typename C >
constexpr auto as(auto&& x CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT_AS) -> decltype(auto)
    //  This "requires" list may need to be tweaked further. The idea is to have
    //  this function used for all the cases it's supposed to cover, but not
    //  hide user-supplied extensions (such as the ones later in this file for
    //  std:: polymorphic types like any/optional/variant)
    requires (
                (std::is_scalar_v<CPP2_TYPEOF(x)> && !std::is_enum_v<CPP2_TYPEOF(x)>)
            ||  std::is_floating_point_v<CPP2_TYPEOF(x)>
            ||  std::is_base_of_v<C, CPP2_TYPEOF(x)>
            ||  std::is_base_of_v<CPP2_TYPEOF(x), C>
            ||  (std::is_polymorphic_v<C> && std::is_polymorphic_v<CPP2_TYPEOF(x)>)
            //  A std::any that can hold a `C`, and any std::variant,
            //  std::optional or std::expected, converts by its own `as`
            ||  (requires { C{CPP2_FORWARD(x)}; } && !can_hold_as<C, CPP2_TYPEOF(x)>
                 && !specialization_of_template<CPP2_TYPEOF(x), std::optional>
                 && !is_expected_v<CPP2_TYPEOF(x)>
                 && !specialization_of_template<CPP2_TYPEOF(x), std::variant>)
            )
{
    if constexpr (
        std::is_floating_point_v<C> &&
        std::is_floating_point_v<CPP2_TYPEOF(x)> &&
        sizeof(CPP2_TYPEOF(x)) > sizeof(C)
    )
    {
        return CPP2_COPY(nonesuch);
    }
    //  Signed/unsigned conversions to a not-smaller type are handled as a precondition,
    //  and trying to cast from a value that is in the half of the value space that isn't
    //  representable in the target type C is flagged as a type_safety contract violation
    else if constexpr (
        std::is_integral_v<C> &&
        std::is_integral_v<CPP2_TYPEOF(x)> &&
        std::is_signed_v<CPP2_TYPEOF(x)> != std::is_signed_v<C> &&
        sizeof(CPP2_TYPEOF(x)) <= sizeof(C)
    )
    {
        const C c = static_cast<C>(CPP2_FORWARD(x));
        type_safety.enforce(   // precondition check: must be round-trippable => not lossy
            static_cast<CPP2_TYPEOF(x)>(c) == x && (c < C{}) == (x < CPP2_TYPEOF(x){}),
            "dynamic lossy narrowing conversion attempt detected" CPP2_SOURCE_LOCATION_ARG_AS
        );
        return CPP2_COPY(c);
    }
    else if constexpr (std::is_same_v<C, std::string> && std::is_integral_v<CPP2_TYPEOF(x)>) {
        return cpp2::to_string(CPP2_FORWARD(x));
    }
    else if constexpr (std::is_same_v<C, CPP2_TYPEOF(x)>) {
        return CPP2_FORWARD(x);
    }
    //  A cast to a base or a derived class keeps the value category of `x`
    else if constexpr (std::is_base_of_v<C, CPP2_TYPEOF(x)>) {
        if constexpr (std::is_const_v<std::remove_reference_t<decltype(x)>>) {
            return cpp2::forward_like<decltype(x)>(static_cast<C const&>(x));
        } else {
            return cpp2::forward_like<decltype(x)>(static_cast<C&>(x));
        }
    }
    //  A downcast, or a cross-cast to another polymorphic class, checks with
    //  dynamic_cast, which throws std::bad_cast when `x` is no `C`
    else if constexpr (std::is_base_of_v<CPP2_TYPEOF(x), C>
                       || (std::is_polymorphic_v<C> && std::is_polymorphic_v<CPP2_TYPEOF(x)>)) {
        if constexpr (std::is_const_v<std::remove_reference_t<decltype(x)>>) {
            return cpp2::forward_like<decltype(x)>(Dynamic_cast<C const&>(x));
        } else {
            return cpp2::forward_like<decltype(x)>(Dynamic_cast<C&>(x));
        }
    }
    else if constexpr (is_dynamic_pointer_downcast_v<C, CPP2_TYPEOF(x)>)
    {
        return Dynamic_cast<C>(CPP2_FORWARD(x));
    }
    else if constexpr (
        is_unsafe_pointer_conversion_v<C, CPP2_TYPEOF(x)>
        )
    {
        return nonesuch;
    }
    else if constexpr (requires { C{CPP2_FORWARD(x)}; }) {
        //  Experiment: Recognize the nested `::value_type` pattern for some dynamic library types
        //  like std::optional, and try to prevent accidental narrowing conversions even when
        //  those types themselves don't defend against them
        if constexpr( requires { requires std::is_convertible_v<CPP2_TYPEOF(x), typename C::value_type>; } ) {
            if constexpr( is_narrowing_v<typename C::value_type, CPP2_TYPEOF(x)>) {
                return nonesuch;
            }
            else {
                return C{CPP2_FORWARD(x)};
            }
        }
        else {
            return C{CPP2_FORWARD(x)};
        }
    }
    else {
        return nonesuch;
    }
}


//-------------------------------------------------------------------------------------------------------------
//  std::variant is and as
//

template< typename C, specialization_of_template<std::variant> X >
constexpr auto is( X const& x ) -> auto
{
    if constexpr (
        std::is_same_v<std::remove_cv_t<C>, X>
        || std::is_base_of_v<C, X>
    )
    {
        return std::true_type{};
    }
    //  A type that is no alternative never matches, so an `inspect` leaves it out
    else if constexpr (!can_hold_as<C, X> && !std::is_same_v<C, empty>) {
        return std::false_type{};
    }
    else {
        if (x.valueless_by_exception()) {
            return std::is_same_v<C, empty>;
        }
        if constexpr (
            std::is_same_v<C, empty>
        )
        {
            if constexpr (requires { {variant_contains_type<std::monostate>(std::declval<X>())} -> std::same_as<std::true_type>; }) {
                return std::get_if<std::monostate>(&x) != nullptr;
            }
        }
        return type_find_if(x, [&]<typename It>(It const&) -> bool {
            if (x.index() == It::index) { return std::is_same_v<std::remove_cv_t<C>, std::remove_cv_t<std::variant_alternative_t<It::index, X>>>;}
            return false;
        }) != std::variant_npos;
    }
}


//  Whether `value` can match some alternative of variant X
template <typename X, typename V>
constexpr bool variant_value_applies = []<std::size_t... I>(std::index_sequence<I...>) {
    return (... || (valid_predicate<V, std::variant_alternative_t<I, X> const&>
                    || requires (std::variant_alternative_t<I, X> const& a, std::remove_reference_t<V>& v) { bool{ a == v }; }));
}(std::make_index_sequence<std::variant_size_v<X>>{});

template <specialization_of_template<std::variant> X>
constexpr auto is( X const& x, auto&& value ) -> auto
{
    //  A value of the variant's own type compares as `x == value`
    if constexpr (requires{ bool{ x == value }; }) {
        return bool{ x == value };
    }
    else if constexpr (!variant_value_applies<X, decltype(value)>) {
        return std::false_type{};
    }
    else {
        return type_find_if(x, [&]<typename It>(It const&) -> bool {
            if (x.index() == It::index) {
                if constexpr (valid_predicate<decltype(value), decltype(std::get<It::index>(x))>) {
                    return value(std::get<It::index>(x));
                } else if constexpr ( requires { bool{std::get<It::index>(x) == value}; }  ) {
                    return std::get<It::index>(x) == value;
                }
            }
            return false;
        }) != std::variant_npos;
    }
}

//  `as` the variant type itself is the general `as`, as for std::any and std::optional;
//  `as` a type that is no alternative and that `C{x}` would construct from the
//  variant is an error, and any other such type throws
template< typename C, specialization_of_template<std::variant> X >
    requires (!std::is_same_v<C, std::remove_cvref_t<X>>)
constexpr auto as(X&& x CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT_AS) -> decltype(auto)
{
    if constexpr (!can_hold_as<C, std::remove_cvref_t<X>> && requires { C{CPP2_FORWARD(x)}; }) {
        static_assert(
            dependent_false<C>::value,
            "cpp2:as-variant-alternative: 'as' a type that is no alternative of the std::variant - write (v as A) as T to convert the alternative A it holds"
            );
        return failed_value<C>();
    }
    else {
        //  Found separately from `ptr`, since GCC cannot compare the address of a
        //  temporary's alternative with null in a constant initializer
        using A = constness_like_t<C, decltype(x)>;
        std::conditional_t<has_const_alternative<C, std::remove_cvref_t<X>>, A const, A>* ptr = nullptr;
        auto found = false;
        type_find_if(CPP2_FORWARD(x), [&]<typename It>(It const&) -> bool {
            if constexpr (std::is_same_v< std::remove_cv_t<typename It::type>, std::remove_cv_t<C> >) { if (CPP2_FORWARD(x).index() ==  It::index) { ptr = &std::get<It::index>(x); found = true; return true; } }; 
            return false;
        });
        if (!found) { Throw( std::bad_variant_access(), "'as' cast failed for 'variant'" CPP2_SOURCE_LOCATION_ARG_AS); }
        return cpp2::forward_like<decltype(x)>(*ptr);
    }
}

//  An `@adt` type (cppfrontier experiment `adt`): `is` and `as` look through
//  it to the `std::variant` of its cases that `cpp2_adt_value()` returns
template< typename X >
concept adt = requires (X const& x) {
    { x.cpp2_adt_value() } -> specialization_of_template<std::variant>;
};

template< typename C, adt X >
constexpr auto is( X const& x ) -> auto {
    if constexpr (std::is_same_v<std::remove_cv_t<C>, X> || std::is_base_of_v<C, X>) {
        return std::true_type{};
    }
    else {
        return bool{is<C>(x.cpp2_adt_value())};
    }
}

template< typename C, typename V >
constexpr bool is_variant_alternative = false;

template< typename C, typename... Ts >
constexpr bool is_variant_alternative<C, std::variant<Ts...>> = (std::is_same_v<C, Ts> || ...);

//  `as` a case only, so other conversions of the type are the general `as`
template< typename C, typename X >
    requires (adt<std::remove_cvref_t<X>> && is_variant_alternative<C,
        std::remove_cvref_t<decltype(std::declval<X const&>().cpp2_adt_value())>>)
auto as( X&& x CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT_AS ) -> decltype(auto) {
    return as<C>(CPP2_FORWARD(x).cpp2_adt_value() CPP2_SOURCE_LOCATION_ARG_AS);
}

//  A type that a tuple pattern of N names `is (a, b)` takes apart with a
//  structured binding: tuple-like, an
//  array or an aggregate of N elements. An aggregate has N elements when N
//  values initialize it and N + 1 do not, each value given alone or, for an
//  array member, in braces
struct destructurable_element {
    template< typename U >
    operator U() const;
};

template< std::size_t >
using destructurable_element_t = destructurable_element;

template< typename T, std::size_t... I >
constexpr bool aggregate_size(std::index_sequence<I...>) {
    return (requires { T{ destructurable_element_t<I>{}... }; }
            && !requires { T{ destructurable_element_t<I>{}..., destructurable_element{} }; })
        || (requires { T{ {destructurable_element_t<I>{}}... }; }
            && !requires { T{ {destructurable_element_t<I>{}}..., {destructurable_element{}} }; });
}

template< typename T, std::size_t N >
constexpr bool destructurable_size = std::is_aggregate_v<T> && !std::is_union_v<T>
    && aggregate_size<T>(std::make_index_sequence<N>{});

template< typename T, std::size_t N >
    requires requires { std::tuple_size<T>::value; }
constexpr bool destructurable_size<T, N> = std::tuple_size<T>::value == N;

template< typename T, std::size_t N >
    requires std::is_array_v<T>
constexpr bool destructurable_size<T, N> = std::extent_v<T> == N;

template< typename T, std::size_t N >
concept destructurable = destructurable_size<T, N>;

//-------------------------------------------------------------------------------------------------------------
//  std::any is and as
//

//  is Type
//
template<typename T, std::same_as<std::any> X>
    requires (!std::is_same_v<std::remove_cv_t<T>, X>)
constexpr auto is( X const& x ) -> bool{
    if (!x.has_value()) {
        return std::is_same_v<T,empty>;
    }
    //  An `any` holds only objects, and `any_cast` needs no RTTI
    if constexpr (std::is_object_v<std::remove_cvref_t<T>>) {
        return std::any_cast<std::remove_cvref_t<T>>(&x) != nullptr;
    }
    return false;
}

//  is Value
//
//  A value matches only a held value of its own type, which is not an array
//  or a std::any; a predicate that does not take the std::any tests a held
//  value of its parameter's type, as for a std::optional
constexpr auto is( std::any const& x, auto&& value ) -> auto
{
    //  Predicate case
    if constexpr (valid_predicate<decltype(value), decltype(x)>) {
        return static_cast<bool>(value(x));
    }
    else if constexpr (requires { requires std::is_object_v<argument_of_t<decltype(value)>>; }) {
        auto pvalue = std::any_cast<argument_of_t<decltype(value)>>(&x);
        return pvalue != nullptr && static_cast<bool>(value(*pvalue));
    }

    //  Value case
    else if constexpr (!std::is_array_v<CPP2_TYPEOF(value)> && !std::is_same_v<CPP2_TYPEOF(value), std::any>
                       && requires{ bool{ *std::any_cast<CPP2_TYPEOF(value)>(&x) == value }; }) {
        auto pvalue = std::any_cast<CPP2_TYPEOF(value)>(&x);
        return pvalue && *pvalue == value;
    }
    else {
        return std::false_type{};
    }
}


//  as
//
template<typename T, same_type_as<std::any> X>
    requires (!std::is_same_v<T, std::any>)
constexpr auto as( X && x CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT_AS ) -> decltype(auto) {
    constness_like_t<T, X>* ptr = std::any_cast<std::remove_cv_t<T>>( &x );
    if (!ptr) { Throw( std::bad_any_cast(), "'as' cast failed for 'std::any'" CPP2_SOURCE_LOCATION_ARG_AS); }
    return cpp2::forward_like<X>(*ptr);
}


//-------------------------------------------------------------------------------------------------------------
//  std::optional is and as
//

//  is Type
//
template<typename T, specialization_of_template<std::optional> X>
    requires (!std::is_same_v<std::remove_cv_t<T>, X> && !std::is_base_of_v<T, X>)
constexpr auto is( X const& x ) -> auto { 
    //  A type the optional cannot hold, which `as` rejects
    if constexpr (!std::same_as<T, empty> && !can_hold_as<T, X> && !optional_pointer_upcast<T, X>) {
        return std::false_type{};
    }
    else {
        if (!x.has_value()) {
            return std::same_as<T, empty>;
        }
        return can_hold_as<T, X> || optional_pointer_upcast<T, X>;
    }
}

//  is Value
//
template<typename T>
constexpr auto is( std::optional<T> const& x, auto&& value ) -> auto
{
    //  Predicate case: of the value held, as of a std::variant's alternative,
    //  unless the predicate's parameter is the optional
    if constexpr (requires { requires same_type_as<argument_of_t<decltype(value)>, std::optional<T>>; }) {
        return static_cast<bool>(value(x));
    }
    else if constexpr (valid_predicate<decltype(value), T const&>) {
        return x.has_value() && static_cast<bool>(value(*x));
    }
    else if constexpr (valid_predicate<decltype(value), decltype(x)>) {
        return static_cast<bool>(value(x));
    }

    //  Value case: `x == value`, as for other types, so an empty `x` is `std::nullopt`
    else if constexpr (requires{ bool{ x == value }; }) {
        return bool{ x == value };
    }
    else {
        return std::false_type{};
    }
}


//  as
//
//  `as` a type the optional cannot hold, such as `bool`, is an error, as
//  `is` that type is false
template<typename T, specialization_of_template<std::optional> X>
    requires (!std::is_same_v<T, std::remove_cvref_t<X>>)
constexpr auto as( X&& x CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT_AS ) -> decltype(auto) { 
    if constexpr (!can_hold_as<T, std::remove_cvref_t<X>> && !optional_pointer_upcast<T, std::remove_cvref_t<X>>) {
        static_assert(
            dependent_false<T>::value,
            "cpp2:as-optional-value: 'as' a type the std::optional cannot hold - write o.has_value() to test for a value, or (o as V) as T to convert the V it holds"
            );
        return failed_value<T>();
    }
    else if constexpr (optional_pointer_upcast<T, std::remove_cvref_t<X>>) {
        if (!x.has_value()) { Throw( std::bad_optional_access(), "'as' cast failed for 'std::optional'" CPP2_SOURCE_LOCATION_ARG_AS); }
        return static_cast<T>(*x);
    }
    else {
        //  Found separately from `ptr`, as for `std::variant`
        constness_like_t<T, X>* ptr = nullptr;
        auto found = false;
        if constexpr (can_hold_as<T, std::remove_cvref_t<X>>) {
            if (x.has_value()) {
                ptr = &static_cast<constness_like_t<T, X>&>(*x);
                found = true;
            }
        }
        if (!found) { Throw( std::bad_optional_access(), "'as' cast failed for 'std::optional'" CPP2_SOURCE_LOCATION_ARG_AS); }
        return cpp2::forward_like<X>(*ptr);
    }
}



//-------------------------------------------------------------------------------------------------------------
//  std::expected is and as
//
#ifdef __cpp_lib_expected

//  is Type: a type the expected cannot hold, which `as` rejects, is false,
//  as for std::optional
//
template<typename T, typename X>
    requires (
        is_expected_v<X> && !std::is_same_v<std::remove_cv_t<T>, X> && !std::is_base_of_v<T, X>
        && !std::is_same_v<T, std::unexpected<typename X::error_type>>
    )
constexpr auto is(X const& x) -> auto
{
    if constexpr (std::is_same_v<T, empty>) {
        return !x.has_value();
    }
    else if constexpr (!can_hold_as<T, X>) {
        return std::false_type{};
    }
    else {
        return x.has_value();
    }
}

//  is std::unexpected<T> Type
//
template<typename T, typename X>
    requires (
        std::is_same_v<T, std::unexpected<typename X::error_type>>
        && std::is_same_v<X, std::expected<typename X::value_type, typename X::error_type>>
    )
constexpr auto is(X const& x) -> bool
{
    return !x.has_value();
}


//  is Value
//
template<typename T, typename U>
constexpr auto is(std::expected<T, U> const& x, auto&& value) -> auto
{
    //  Predicate case: of the value held, as for a std::optional
    if constexpr (requires { requires same_type_as<argument_of_t<decltype(value)>, std::expected<T, U>>; }) {
        return static_cast<bool>(value(x));
    }
    else if constexpr (requires{ bool{ value(*x) }; }) {
        return x.has_value() && static_cast<bool>(value(*x));
    }
    else if constexpr (requires{ bool{ value(x) }; }) {
        return static_cast<bool>(value(x));
    }
    else if constexpr (std::is_function_v<decltype(value)> || requires{ &value.operator(); }) {
        return std::false_type{};
    }

    //  Value case: `x == value`, as for other types, so an `x` holding an
    //  error `e` is `std::unexpected(e)`
    else if constexpr (requires{ bool{ x == value }; }) {
        return bool{ x == value };
    }
    else {
        return std::false_type{};
    }
}


//  as: the value or a base of it, keeping the value category of `x`; a type
//  the expected cannot hold, such as `bool`, is an error, as for std::optional
//
template<typename T, typename X>
    requires (
        is_expected_v<std::remove_cvref_t<X>> && !std::is_same_v<T, std::remove_cvref_t<X>>
        && !std::is_same_v<T, std::unexpected<typename std::remove_cvref_t<X>::error_type>>
    )
constexpr auto as(X&& x CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT_AS) -> decltype(auto)
{
    if constexpr (!can_hold_as<T, std::remove_cvref_t<X>>) {
        static_assert(
            dependent_false<T>::value,
            "cpp2:as-expected-value: 'as' a type the std::expected cannot hold - write e.has_value() to test for a value, or (e as V) as T to convert the V it holds"
            );
        return failed_value<T>();
    }
    else {
        //  The exception that `x.value()` throws
        if (!x.has_value()) {
            Throw( std::bad_expected_access<typename std::remove_cvref_t<X>::error_type>(cpp2::forward_like<X>(x.error())),
                "'as' cast failed for 'std::expected'" CPP2_SOURCE_LOCATION_ARG_AS);
        }
        return cpp2::forward_like<X>(static_cast<constness_like_t<T, X>&>(*x));
    }
}

//  as std::unexpected<T>
//
template<typename T, typename X>
    requires (
        std::is_same_v<T, std::unexpected<typename X::error_type>>
        && std::is_same_v<X, std::expected<typename X::value_type, typename X::error_type>>
    )
constexpr auto as(X const& x CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT_AS) -> decltype(auto)
{
    // It's UB to call `error` if `has_value` is true.
    if (x.has_value()) {
        Throw(
            std::runtime_error("Cannot cast 'expected' to 'unexpected' because it has a value"),
            "Cannot cast 'expected' to 'unexpected' because it has a value" CPP2_SOURCE_LOCATION_ARG_AS);
    }

    return std::unexpected<typename X::error_type>(x.error());
}
#endif


//  `T is X` for a type `T`: whether `x is X` is statically true for an `x` of
//  type `T`, and for `void`, whether `X` is `void`; for a constant `T`, as in
//  a type, it is `T is X`. A downcast or a cross-cast, which `x is X` tests at
//  run time or cannot test, is false without instantiating that test.
//
template<typename X, typename T>
constexpr auto is_class_cast_test_v =
    std::is_class_v<X> && std::is_class_v<T> && !std::is_base_of_v<X, T>
    && (std::is_base_of_v<T, X> || (std::is_polymorphic_v<X> && std::is_polymorphic_v<T>));

template<typename X, typename T>
constexpr auto type_is() -> bool {
    if constexpr (std::is_void_v<T>) { return std::is_void_v<X>; }
    else if constexpr (std::is_pointer_v<X> == std::is_pointer_v<T>
                       && is_class_cast_test_v<std::remove_cv_t<std::remove_pointer_t<X>>,
                                               std::remove_cv_t<std::remove_pointer_t<T>>>) {
        return false;
    }
    else { return std::is_same_v<decltype(is<X>(std::declval<T const&>())), std::true_type>; }
}

template<template<typename...> class X, typename T>
constexpr auto type_is() -> bool {
    if constexpr (std::is_void_v<T>) { return false; }
    else { return std::is_same_v<decltype(is<X>(std::declval<T const&>())), std::true_type>; }
}

template<template<typename, auto> class X, typename T>
constexpr auto type_is() -> bool {
    if constexpr (std::is_void_v<T>) { return false; }
    else { return std::is_same_v<decltype(is<X>(std::declval<T const&>())), std::true_type>; }
}

template<template<auto...> class X, typename T>
constexpr auto type_is() -> bool {
    if constexpr (std::is_void_v<T>) { return false; }
    else { return std::is_same_v<decltype(is<X>(std::declval<T const&>())), std::true_type>; }
}

template<typename X, auto V>
constexpr auto type_is() -> bool { return static_cast<bool>(is<X>(V)); }

template<template<typename...> class X, auto V>
constexpr auto type_is() -> bool { return static_cast<bool>(is<X>(V)); }

template<template<typename, auto> class X, auto V>
constexpr auto type_is() -> bool { return static_cast<bool>(is<X>(V)); }

template<template<auto...> class X, auto V>
constexpr auto type_is() -> bool { return static_cast<bool>(is<X>(V)); }


//  A value query outside generic code: a value that can never match is an error
//
constexpr auto is_value( auto const& x, auto&& value ) -> bool
{
    static_assert(!std::is_same_v<decltype(is(x, CPP2_FORWARD(value))), std::false_type>,
        "cpp2:is-value-incomparable: value cannot be compared with the subject");
    return is(x, CPP2_FORWARD(value));
}

template <typename X>
    requires (!holds_tested_value<X>)
constexpr auto is_value( X const& x, bool (*value)(X const&) ) -> bool {
    return value(x);
}

} // impl


//-----------------------------------------------------------------------
//
//  A variation of GSL's final_action_success / finally
//
//  finally ensures something is run at the end of a scope always
//
//  finally_success ensures something is run at the end of a scope
//      if no exception is thrown
//
//  finally_presuccess ensures a group of add'd operations are run
//      immediately before (not after) the return if no exception is
//      thrown - right now this is used only for postconditions, so
//      they can inspect named return values before they're moved from
//
//-----------------------------------------------------------------------
//

template <class F>
class finally_success
{
public:
    constexpr explicit finally_success(const F& ff) noexcept : f{ff} { }
    constexpr explicit finally_success(F&& ff) noexcept : f{std::move(ff)} { }

    constexpr ~finally_success() noexcept
    {
        if (invoke && ecount == std::uncaught_exceptions()) {
            f();
        }
    }

    constexpr finally_success(finally_success&& that) noexcept
        : f(std::move(that.f)), invoke(std::exchange(that.invoke, false))
    { }

    finally_success(finally_success const&) = delete;
    void operator= (finally_success const&) = delete;
    void operator= (finally_success&&)      = delete;

private:
    F f;
    int  ecount = std::uncaught_exceptions();
    bool invoke = true;
};


template <class F>
class finally
{
public:
    constexpr explicit finally(const F& ff) noexcept : f{ff} { }
    constexpr explicit finally(F&& ff) noexcept : f{std::move(ff)} { }

    constexpr ~finally() noexcept { f(); }

    constexpr finally(finally&& that) noexcept
        : f(std::move(that.f)), invoke(std::exchange(that.invoke, false))
    { }

    finally       (finally const&) = delete;
    void operator=(finally const&) = delete;
    void operator=(finally&&)      = delete;

private:
    F f;
    bool invoke = true;
};


class finally_presuccess
{
    //  The checks are stored without std::function, which is not constexpr,
    //  so that a constexpr function's postconditions run in a constant evaluation
    struct check {
        constexpr virtual ~check() = default;
        constexpr virtual auto operator()() const -> void = 0;
    };
    template<typename F>
    struct check_of final : check {
        F f;
        constexpr explicit check_of(F const& f_) : f{f_} { }
        constexpr auto operator()() const -> void override { f(); }
    };

public:
    constexpr finally_presuccess() {
        if (!std::is_constant_evaluated()) { ecount = std::uncaught_exceptions(); }
    }

    constexpr auto add(const auto& f) {
        fs.reserve(fs.size() + 1);
        fs.push_back(new check_of<std::remove_cvref_t<decltype(f)>>(f));
    }

    //  In compiled Cpp2 code, this function will be called
    //  immediately before 'return' (both explicit and implicit); what a
    //  violation handler throws is held for the destructor to throw, so that
    //  it leaves the function rather than reaching a handler in its body
    constexpr auto run() {
#ifndef CPP2_NO_EXCEPTIONS
        if (!std::is_constant_evaluated()) {
            try { run_checks(); }
            catch (...) { thrown = new std::exception_ptr(std::current_exception()); }
            return;
        }
#endif
        run_checks();
    }

    //  A function that returns an error checks no postcondition
    constexpr auto dismiss() -> void { invoke = false; }

    //  A return with a value leaves the checks to the destructor, which runs
    //  after the value is computed; a violation handler may throw from it
    constexpr ~finally_presuccess() noexcept(false) {
        struct release {
            std::vector<check const*>& fs;
            constexpr ~release() { for (auto const* f : fs) { delete f; } }
        } checks{fs};
#ifndef CPP2_NO_EXCEPTIONS
        if (thrown) {
            struct release_thrown {
                std::exception_ptr* thrown;
                constexpr ~release_thrown() { delete thrown; }
            } held{thrown};
            if (ecount == std::uncaught_exceptions()) { std::rethrow_exception(*thrown); }
            return;
        }
#endif
        run_checks();
    }

    finally_presuccess(finally_presuccess const&) = delete;
    void operator=    (finally_presuccess const&) = delete;
    void operator=    (finally_presuccess &&)     = delete;

private:
    constexpr auto run_checks() -> void {
        if (invoke && (std::is_constant_evaluated() || ecount == std::uncaught_exceptions())) {
            for (auto const* f : fs) {
                (*f)();
            }
        }
        invoke = false;
    }

    std::vector<check const*> fs;
#ifndef CPP2_NO_EXCEPTIONS
    std::exception_ptr* thrown = nullptr;
#endif
    int  ecount = 0;
    bool invoke = true;
};


//-----------------------------------------------------------------------
//
//  args: see main() arguments as a container of string_views
//
//  Does not perform any dynamic memory allocation - each string_view
//  is directly bound to the string provided by the host environment
// 
//  Note: These string_views happen to be null-terminated. We ought
//        to also have a std::zstring_view to express that...
//
//-----------------------------------------------------------------------
//
struct args
{
    constexpr args(int c, char** v) : argc{c}, argv{v} {}

    class iterator {
    public:
        constexpr iterator(int c, char** v, int start) : argc{c}, argv{v}, curr{start} {}

        constexpr auto operator*() const {
            if (curr < argc) { return std::string_view{ argv[curr] }; }
            else             { return std::string_view{}; }
        }

        constexpr auto operator+(int i) -> iterator  {
            if (i > 0) { return { argc, argv, std::min(curr+i, argc) }; }
            else       { return { argc, argv, std::max(curr+i, 0   ) }; }
        }
        constexpr auto operator-(int i) -> iterator  { return operator+(-i); }
        constexpr auto operator++()     -> iterator& { curr = std::min(curr+1, argc);  return *this; }
        constexpr auto operator--()     -> iterator& { curr = std::max(curr-1, 0   );  return *this; }
        constexpr auto operator++(int)  -> iterator  { auto old = *this;  ++*this;  return old; }
        constexpr auto operator--(int)  -> iterator  { auto old = *this;  --*this;  return old; }

        constexpr auto operator<=>(iterator const&) const = default;

    private:
        int    argc;
        char** argv;
        int    curr;
    };

    constexpr auto begin()  const -> iterator       { return iterator{ argc, argv, 0    }; }
    constexpr auto end()    const -> iterator       { return iterator{ argc, argv, argc }; }
    constexpr auto cbegin() const -> iterator       { return begin(); }
    constexpr auto cend()   const -> iterator       { return end(); }
    constexpr auto size()   const -> std::size_t    { return cpp2::unchecked_narrow<std::size_t>(ssize()); }
    constexpr auto ssize()  const -> std::ptrdiff_t { return argc; }

    constexpr auto operator[](int i) const {
        if (0 <= i && i < ssize())        { return std::string_view{ argv[i] }; }
        else                              { return std::string_view{}; }
    }

    mutable int        argc = 0;        //  'mutable' is for compatibility with frameworks that take 'int& argc'
    char**             argv = nullptr;
};

constexpr auto make_args(int argc, char** argv) -> args
{
    return args{argc, argv};
}


//-----------------------------------------------------------------------
//
//  range: a range of [begin, end) or [first, last]
//
//  TT is the type we actually store for 'first' and 'last', without cv
//  qualifiers, so that a const_iterator, range<const T>::iterator, steps.
// 
//  If T is integral, store a widened representation to ensure that
//  the past-the-end value is representable even if [first,last] are
//  numeric_limits<T> [min,max].
// 
//  This lets us represent all ranges as half-open ranges using just
//  'first' and (possibly-adjusted-by-one) 'last' without any extra
//  data or a Closed parameter etc. = single simpler implementation.
//
//-----------------------------------------------------------------------
//
//  The origin a range's iterator holds only for a floating-point range
struct range_no_origin {
    auto operator<=>(range_no_origin const&) const = default;
};

template<typename T>
class range
{
    using TT = std::conditional_t<
        std::is_integral_v<T>, 
        std::conditional_t<
            std::is_signed_v<T>, 
            std::ptrdiff_t, 
            std::size_t
        >, 
        std::remove_cv_t<T>
    >;

    TT first;
    TT last;

    template<typename U>
    friend constexpr auto contains(range<U> const& r, auto const& t) -> bool;

public:
    using difference_type = std::ptrdiff_t;
    using value_type      = T;
    using pointer         = T*;
    using reference       = T&;

    constexpr range(
        T const&                       f,
        std::type_identity_t<T> const& l,
        bool                           include_last = false
    )
        //  For smaller-than-size_t/ptrdiff_t numeric types, these will widen
        : first{ f }
        , last{ l }
    {
        //  Represent all ranges as half-open; after this we can forget the flag
        //  A floating-point last becomes the next value after it, which a
        //  value is before exactly when it is at most the last
        if constexpr (std::is_floating_point_v<T>) {
            if (include_last) { last = std::nextafter(last, std::numeric_limits<TT>::infinity()); }
        }
        else if (include_last) { 
            if constexpr (std::integral<TT>) {
                if (last == std::numeric_limits<TT>::max()) {
                    impl::Throw( std::runtime_error(
                        "range with last == numeric_limits<T>::max() will overflow"
                    ), "range with last == numeric_limits<T>::max() will overflow");
                }
            }
            ++last; 
        }
        //  An arithmetic range whose last is before its first is empty
        if constexpr (std::is_arithmetic_v<T>) {
            if (last < first) { last = first; }
        }
        //  Its size must fit in a std::ptrdiff_t: an integer range's
        //  difference, modulo 2^N, is exact
        constexpr auto max_size = std::numeric_limits<std::ptrdiff_t>::max();
        if constexpr (std::integral<TT>) {
            bounds_safety.enforce(static_cast<std::size_t>(last) - static_cast<std::size_t>(first) <= max_size,
                "range has more elements than std::ptrdiff_t can count");
        }
        else if constexpr (std::is_floating_point_v<T>) {
            bounds_safety.enforce(last - first < static_cast<TT>(max_size),
                "range has more elements than std::ptrdiff_t can count");
        }
    }

    //  The value of an iterator or subscript out of the range
    static constexpr auto out_of_range(TT const& last) -> T {
        if constexpr (std::default_initializable<T>) { return T{}; }
        else { return last; }
    }

    //  A floating-point range's iterator steps an index from 0 to the size,
    //  since `++` may not reach the last exactly, and its value is the
    //  origin, the range's first, plus the index
    static constexpr bool indexed = std::is_floating_point_v<T>;
    using origin_type = std::conditional_t<indexed, TT, range_no_origin>;

    class iterator 
    {
        TT first;
        TT last;
        TT curr;
        [[no_unique_address]] origin_type origin;

        constexpr auto value(TT const& at) const -> T {
            if constexpr (indexed) {
                return origin + at;
            }
            else if constexpr (std::is_same_v<std::remove_cv_t<T>, TT>) { 
                return at;
            }
            else {
                return unchecked_narrow<T>(at);
            }
        }

        // Helper type trait to check for the existence of iterator_category
        template <typename I, typename = void>
        struct range_iterator_category {
            using tag = std::random_access_iterator_tag;
        };
        template <typename I>
        struct range_iterator_category<I, std::void_t<typename std::iterator_traits<I>::iterator_category>> {
            using tag = typename std::iterator_traits<I>::iterator_category;
        };

    public:
        using difference_type   = std::ptrdiff_t;
        using value_type        = T;
        using pointer           = T*;
        using reference         = T&;
        using iterator_category = typename range_iterator_category<T>::tag;

        constexpr iterator() requires std::default_initializable<TT> : first{}, last{}, curr{}, origin{} { }

        constexpr iterator(TT const& f, TT const& l, TT start, origin_type o = {}) : first{ f }, last{ l }, curr{ start }, origin{ o } {}

        auto operator<=>(iterator const&) const = default;

        constexpr operator typename range<const T>::iterator() const { return {first, last, curr, origin}; }

        //  In this section, we don't use relational comparisons so that
        //  this works when T is a less-powerful-than-random-access iterator
        //
        constexpr auto operator*() const -> T
        {
            if (curr != last) { 
                return value(curr);
            }
            else { 
                return out_of_range(last);
            }
        }

        constexpr auto operator++()    -> iterator& { if (curr != last ) { ++curr; }  return *this; }
        constexpr auto operator--()    -> iterator& { if (curr != first) { --curr; }  return *this; }
        constexpr auto operator++(int) -> iterator  { auto old = *this;  ++*this;  return old; }
        constexpr auto operator--(int) -> iterator  { auto old = *this;  --*this;  return old; }

        //  And now all the random-access operations which can use relational
        //  comparisons (these functions are valid if T is random-access)
        //
        constexpr auto operator[](difference_type i) const -> T {
            if (curr + i != last) { 
                return value(curr + i);
            }
            else {
                return out_of_range(last);
            }
        }

        constexpr auto operator+=(difference_type i) -> iterator& 
            { if (curr + i <= last ) { curr += i; } else { curr = last;  }  return *this; }
        constexpr auto operator-=(difference_type i) -> iterator& 
            { if (curr - i >= first) { curr -= i; } else { curr = first; }  return *this; }

        friend 
        constexpr auto operator+ (difference_type i, iterator const& iter) -> iterator 
            { auto ret = iter;  return ret += i; }

        constexpr auto operator+ (difference_type i   ) const -> iterator        { auto ret = *this;  return ret += i; }
        constexpr auto operator- (difference_type i   ) const -> iterator        { auto ret = *this;  return ret -= i; }
        constexpr auto operator- (iterator        that) const -> difference_type { return curr - that.curr; }
    };

    using const_iterator = typename range<const T>::iterator;

    constexpr auto cbegin() const -> const_iterator { return begin(); }
    constexpr auto cend()   const -> const_iterator { return end(); }
    constexpr auto begin()  const -> const_iterator { return at(false); }
    constexpr auto end()    const -> const_iterator { return at(true); }
    constexpr auto begin()        -> iterator       { return at(false); }
    constexpr auto end()          -> iterator       { return at(true); }
    constexpr auto size()   const -> std::size_t    { return unchecked_narrow<std::size_t>(ssize()); }
    constexpr auto ssize()  const -> std::ptrdiff_t {
        //  A floating-point range holds each first + i before last
        //  (exactly, as last - first may round across an integer)
        if constexpr (std::is_floating_point_v<T>) {
            auto n = static_cast<std::ptrdiff_t>(std::ceil(last - first));
            while (0 < n && !(first + (n - 1) < last)) { --n; }
            while (first + n < last) { ++n; }
            return n;
        }
        else { return last - first; }
    }
    constexpr auto empty()  const -> bool           { return first == last; }

private:
    //  The iterator at the first, or past the last
    constexpr auto at(bool past) const -> iterator {
        if constexpr (indexed) {
            auto size = static_cast<TT>(ssize());
            return iterator{ TT{}, size, past ? size : TT{}, first };
        }
        else {
            return iterator{ first, last, past ? last : first };
        }
    }

public:

    constexpr auto front() const -> T { 
        type_safety.enforce(!empty()); 
        if constexpr (std::is_same_v<std::remove_cv_t<T>, TT>) { 
            return first;
        }
        else {
            return unchecked_narrow<T>(first);
        }
    }

    constexpr auto back() const -> T { 
        type_safety.enforce(!empty()); 
        if constexpr (indexed) {
            return first + (ssize() - 1);
        }
        else if constexpr (std::is_same_v<std::remove_cv_t<T>, TT>) { 
            auto ret = last; 
            return --ret;
        }
        else {
            auto ret = unchecked_narrow<T>(last);
            return --ret;
        }
    }

    constexpr auto operator[](difference_type i) const -> T
    {
        if (0 <= i && i < ssize()) { 
            if constexpr (std::is_same_v<std::remove_cv_t<T>, TT>) { 
                return first + i;
            }
            else {
                return unchecked_narrow<T>(first + i);
            }
        }
        else { 
            return out_of_range(last); 
        }
    }
};

//  CTAD deduction guide for a `range` whose first and last have different types.
//  Deduces the `std::common_type` for them, if one exists, which the constructor
//  converts both to.
template <typename T, typename U>
    requires has_common_type<T, U>
range(
    T const& f,
    U const& l,
    bool     include_last = false
) -> range<std::common_type_t<T, U>>;

//  Whether t is in the half-open [first, last), which needs only `<` and
//  `<=` of the bounds, so a range of a forward iterator works. Integers
//  compare by value, also of mixed signedness, as both bounds are tested
template<typename T>
constexpr auto contains(range<T> const& r, auto const& t)
    -> bool
{
    if constexpr (std::is_integral_v<T> && std::is_integral_v<CPP2_TYPEOF(t)>) {
        return std::cmp_less_equal(r.first, +t) && std::cmp_less(+t, r.last);
    }
    else {
        return r.first <= t && t < r.last;
    }
}

template<typename T>
constexpr auto sum(range<T> const& r)
    -> T 
{ 
    return std::accumulate(r.begin(), r.end(), T{});
}


//-----------------------------------------------------------------------
//
//  alien_memory: memory typed as T but that is outside C++ and that the
//                compiler may not assume it knows anything at all about
//
//-----------------------------------------------------------------------
//
template<typename T>
using alien_memory = T volatile;


//-----------------------------------------------------------------------
//
//  has_flags:  query whether a flag_enum value has all flags in 'flags' set
//
//  flags       set of flags to check
//
//  Returns a function object that takes a 'value' of the same type as
//  'flags', and evaluates to true if and only if 'value' has set all of
//  the bits set in 'flags'
//
//-----------------------------------------------------------------------
//
template <typename T>
constexpr auto has_flags(T flags)
{
    return [=](T value) { return (value & flags) == flags; };
}


//-----------------------------------------------------------------------
//
//  Speculative: RAII wrapping for the C standard library
//
//  As part of embracing compatibility while also reducing what we have to
//  teach and learn about C++ (which includes the C standard library), I
//  was curious to see if we can improve use of the C standard library
//  from Cpp2 code... UFCS is a part of that, and then RAII destructors is
//  another that goes hand in hand with that, hence this section...
//  but see caveat note at the end.
//
//-----------------------------------------------------------------------
//
template<typename T, typename D>
class c_raii {
    T t;
    D dtor;
public:
    c_raii( T t_, D d )
        : t{ t_ }
        , dtor{ d }
    { }

    ~c_raii() { dtor(t); }

    operator T&() { return t; }

    c_raii(c_raii const&)         = delete;
    auto operator=(c_raii const&) = delete;
};

inline auto fopen( const char* filename, const char* mode ) {

    //  Suppress annoying deprecation warning about fopen
    #ifdef _MSC_VER
        #pragma warning( push )
        #pragma warning( disable : 4996 )
    #endif

    auto x = std::fopen(filename, mode);

    #ifdef _MSC_VER
        #pragma warning( pop )
    #endif

    if (!x) {
        impl::Throw(std::make_error_condition(std::errc::no_such_file_or_directory), "'fopen' attempt failed");
    }
    return c_raii( x, &std::fclose );
}

//  Caveat: There's little else in the C stdlib that allocates a resource...
//
//      malloc          is already wrapped like this via std::unique_ptr, which
//                        typically uses malloc or gets memory from the same pool
//      thrd_create     std::jthread is better
//
//  ... is that it? I don't think it's useful to provide a c_raii just for fopen,
//  but perhaps c_raii may be useful for bringing forward third-party C code too,
//  with cpp2::fopen as a starting example.




//-----------------------------------------------------------------------
//
//  "Unchecked" opt-outs for safety checks
//
//-----------------------------------------------------------------------
//

CPP2_FORCE_INLINE constexpr auto unchecked_cmp_less(auto&& t, auto&& u) 
    -> decltype(auto)
    requires requires {CPP2_FORWARD(t) < CPP2_FORWARD(u);}
{
    return CPP2_FORWARD(t) < CPP2_FORWARD(u);
}

CPP2_FORCE_INLINE constexpr auto unchecked_cmp_less_eq(auto&& t, auto&& u) 
    -> decltype(auto)
    requires requires {CPP2_FORWARD(t) <= CPP2_FORWARD(u);}
{
    return CPP2_FORWARD(t) <= CPP2_FORWARD(u);
}

CPP2_FORCE_INLINE constexpr auto unchecked_cmp_greater(auto&& t, auto&& u) 
    -> decltype(auto)
    requires requires {CPP2_FORWARD(t) > CPP2_FORWARD(u);}
{
    return CPP2_FORWARD(t) > CPP2_FORWARD(u);
}

CPP2_FORCE_INLINE constexpr auto unchecked_cmp_greater_eq(auto&& t, auto&& u) 
    -> decltype(auto)
    requires requires {CPP2_FORWARD(t) >= CPP2_FORWARD(u);}
{
    return CPP2_FORWARD(t) >= CPP2_FORWARD(u);
}

CPP2_FORCE_INLINE constexpr auto unchecked_div(auto&& t, auto&& u) 
    -> decltype(auto)
    requires requires {CPP2_FORWARD(t) / CPP2_FORWARD(u);}
{
    return CPP2_FORWARD(t) / CPP2_FORWARD(u);
}

CPP2_FORCE_INLINE constexpr auto unchecked_dereference(auto&& p) 
-> decltype(auto)
    requires requires {*CPP2_FORWARD(p);}
{
    return *CPP2_FORWARD(p);
}

CPP2_FORCE_INLINE constexpr auto unchecked_subscript(auto&& a, auto&& b) 
    -> decltype(auto)
    requires requires {CPP2_FORWARD(a)[b];}
{
    return CPP2_FORWARD(a)[b];
}

//  `p + n` and `p - q` of raw pointers, which are pointer arithmetic in Cpp2
CPP2_FORCE_INLINE constexpr auto unchecked_offset(auto p, auto n) 
    -> decltype(p)
    requires (std::is_pointer_v<decltype(p)> && std::is_integral_v<decltype(n)>)
{
    return p + n;
}

CPP2_FORCE_INLINE constexpr auto unchecked_difference(auto p, auto q) 
    -> std::ptrdiff_t
    requires (std::is_pointer_v<decltype(p)> && std::is_pointer_v<decltype(q)> && requires {p - q;})
{
    return p - q;
}


namespace impl {

//-----------------------------------------------------------------------
//
//  Signed/unsigned comparison checks
//
//-----------------------------------------------------------------------
//
template<typename T, typename U>
CPP2_FORCE_INLINE constexpr auto cmp_mixed_signedness_check() -> void
{
    if constexpr (
        std::is_same_v<T, bool> ||
        std::is_same_v<U, bool>
        )
    {
        static_assert(
            program_violates_type_safety_guarantee<T, U>,
            "cpp2:bool-ordering: comparing bool values using < <= >= > is unsafe and not allowed - are you missing parentheses?"
            );
    }
    else if constexpr (
        std::is_integral_v<T> &&
        std::is_integral_v<U>
        )
    {
        //  An unsigned integer narrower than int promotes to int, whose
        //  non-negative value compares with either signedness
        if constexpr (
            std::is_signed_v<T> != std::is_signed_v<U> &&
            sizeof(std::conditional_t<std::is_signed_v<T>, U, T>) >= sizeof(int)
            )
        {
            //  Note: It's tempting here to "just call std::cmp_*() instead"
            //  which does signed/unsigned relational comparison correctly
            //  for negative values, and so silently "fix that for you." But
            //  doing that has security pitfalls for the reasons described at
            //  https://github.com/hsutter/cppfront/issues/220, so this
            //  static_assert to reject the comparison is the right way to go.
            static_assert(
                program_violates_type_safety_guarantee<T, U>,
                "cpp2:mixed-sign-comparison: mixed signed/unsigned comparison is unsafe - prefer using .ssize() instead of .size(), consider using std::cmp_less or similar instead, or consider explicitly casting one of the values to change signedness by using 'as' or 'cpp2::unchecked_narrow'"
                );
        }
    }
}


CPP2_FORCE_INLINE constexpr auto cmp_less(auto&& t, auto&& u) 
    -> decltype(auto)
    requires requires {CPP2_FORWARD(t) < CPP2_FORWARD(u);}
{
    cmp_mixed_signedness_check<CPP2_TYPEOF(t), CPP2_TYPEOF(u)>();
    return CPP2_FORWARD(t) < CPP2_FORWARD(u);
}

CPP2_FORCE_INLINE constexpr auto cmp_less(auto&& t, auto&& u) 
    -> decltype(auto)
{
    static_assert(
        program_violates_type_safety_guarantee<decltype(t), decltype(u)>,
        "cpp2:incompatible-comparison: attempted to compare '<' for incompatible types"
        );
    return false;
}


CPP2_FORCE_INLINE constexpr auto cmp_less_eq(auto&& t, auto&& u) 
    -> decltype(auto)
    requires requires {CPP2_FORWARD(t) <= CPP2_FORWARD(u);}
{
    cmp_mixed_signedness_check<CPP2_TYPEOF(t), CPP2_TYPEOF(u)>();
    return CPP2_FORWARD(t) <= CPP2_FORWARD(u);
}

CPP2_FORCE_INLINE constexpr auto cmp_less_eq(auto&& t, auto&& u) 
    -> decltype(auto)
{
    static_assert(
        program_violates_type_safety_guarantee<decltype(t), decltype(u)>,
        "cpp2:incompatible-comparison: attempted to compare '<=' for incompatible types"
        );
    return false;
}


CPP2_FORCE_INLINE constexpr auto cmp_greater(auto&& t, auto&& u) 
    -> decltype(auto)
    requires requires {CPP2_FORWARD(t) > CPP2_FORWARD(u);}
{
    cmp_mixed_signedness_check<CPP2_TYPEOF(t), CPP2_TYPEOF(u)>();
    return CPP2_FORWARD(t) > CPP2_FORWARD(u);
}

CPP2_FORCE_INLINE constexpr auto cmp_greater(auto&& t, auto&& u) 
    -> decltype(auto)
{
    static_assert(
        program_violates_type_safety_guarantee<decltype(t), decltype(u)>,
        "cpp2:incompatible-comparison: attempted to compare '>' for incompatible types"
        );
    return false;
}


CPP2_FORCE_INLINE constexpr auto cmp_greater_eq(auto&& t, auto&& u) 
    -> decltype(auto)
    requires requires {CPP2_FORWARD(t) >= CPP2_FORWARD(u);}
{
    cmp_mixed_signedness_check<CPP2_TYPEOF(t), CPP2_TYPEOF(u)>();
    return CPP2_FORWARD(t) >= CPP2_FORWARD(u);
}

CPP2_FORCE_INLINE constexpr auto cmp_greater_eq(auto&& t, auto&& u) 
    -> decltype(auto)
{
    static_assert(
        program_violates_type_safety_guarantee<decltype(t), decltype(u)>,
        "cpp2:incompatible-comparison: attempted to compare '>=' for incompatible types"
        );
    return false;
}


//  A comparison with a non-negative literal of a signed type, which converts
//  to either signedness without changing its value, rejects only bool operands;
//  so the mixed-sign comparison warning does not apply. So does one with a
//  constant initialized with such a literal, whose type is in Constants, if a
//  constant is signed
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#define CPP2_CMP_LITERAL(name, op) \
template<typename... Constants> \
CPP2_FORCE_INLINE constexpr auto name(auto&& t, auto&& u) \
    -> decltype(auto) \
    requires requires {CPP2_FORWARD(t) op CPP2_FORWARD(u);} \
{ \
    static_assert( \
        !std::is_same_v<CPP2_TYPEOF(t), bool> && !std::is_same_v<CPP2_TYPEOF(u), bool>, \
        "cpp2:bool-ordering: comparing bool values using < <= >= > is unsafe and not allowed - are you missing parentheses?" \
        ); \
    if constexpr (sizeof...(Constants) > 0 && !(std::is_signed_v<Constants> || ...)) { \
        cmp_mixed_signedness_check<CPP2_TYPEOF(t), CPP2_TYPEOF(u)>(); \
    } \
    return CPP2_FORWARD(t) op CPP2_FORWARD(u); \
} \
template<typename... Constants> \
CPP2_FORCE_INLINE constexpr auto name(auto&& t, auto&& u) \
    -> decltype(auto) \
{ \
    static_assert( \
        program_violates_type_safety_guarantee<decltype(t), decltype(u)>, \
        "cpp2:incompatible-comparison: attempted to compare '" #op "' for incompatible types" \
        ); \
    return false; \
}
CPP2_CMP_LITERAL(cmp_less_literal, <)
CPP2_CMP_LITERAL(cmp_less_eq_literal, <=)
CPP2_CMP_LITERAL(cmp_greater_literal, >)
CPP2_CMP_LITERAL(cmp_greater_eq_literal, >=)
#undef CPP2_CMP_LITERAL
#pragma GCC diagnostic pop


//  The literal 0 as an operand of a checked comparison, which a comparison
//  category, such as the result of <=>, compares with only as a literal; any
//  other operand is compared with 0 as usual
struct zero_literal { };
inline constexpr auto zero = zero_literal{};

template<typename T>
concept comparison_category =
    std::is_same_v<T, std::partial_ordering> ||
    std::is_same_v<T, std::weak_ordering> ||
    std::is_same_v<T, std::strong_ordering>;

#define CPP2_CMP_ZERO(name, op) \
CPP2_FORCE_INLINE constexpr auto name(auto&& t, zero_literal) \
    -> decltype(auto) \
{ \
    if constexpr (comparison_category<CPP2_TYPEOF(t)>) { return CPP2_FORWARD(t) op 0; } \
    else { return ::cpp2::impl::name(CPP2_FORWARD(t), 0); } \
} \
CPP2_FORCE_INLINE constexpr auto name(zero_literal, auto&& u) \
    -> decltype(auto) \
{ \
    if constexpr (comparison_category<CPP2_TYPEOF(u)>) { return 0 op CPP2_FORWARD(u); } \
    else { return ::cpp2::impl::name(0, CPP2_FORWARD(u)); } \
}
CPP2_CMP_ZERO(cmp_less, <)
CPP2_CMP_ZERO(cmp_less_eq, <=)
CPP2_CMP_ZERO(cmp_greater, >)
CPP2_CMP_ZERO(cmp_greater_eq, >=)
CPP2_CMP_ZERO(cmp_less_literal, <)
CPP2_CMP_ZERO(cmp_less_eq_literal, <=)
CPP2_CMP_ZERO(cmp_greater_literal, >)
CPP2_CMP_ZERO(cmp_greater_eq_literal, >=)
#undef CPP2_CMP_ZERO


//  A literal converts to any other type as an object of its type does
template< typename C, auto x >
    requires (
        !std::is_arithmetic_v<C> && !std::is_same_v<C, std::string>
        && requires { as<C>(x); }
        && !std::is_same_v<CPP2_TYPEOF(as<C>(x)), nonesuch_>
        && !requires { typename C::cpp2_newtype_rep; C{x}; }
    )
constexpr auto as() -> auto
{
    return as<C>(x);
}


//-----------------------------------------------------------------------
//
//  A static-asserting "as" for better diagnostics than raw 'nonesuch'
//
//  Note for the future: This needs go after all 'as', which is fine for
//  the ones in this file but will have problems with further user-
//  defined 'as' customizations. One solution would be to make the main
//  'as' be a class template, and have all customizations be actual
//  specializations... that way name lookup should find the primary
//  template first and then see later specializations. Or we could just
//  remove this and live with the 'nonesuch' error messages. Either way,
//  we don't need anything more right now, this solution is fine to
//  unblock general progress
//
//-----------------------------------------------------------------------
//
template< typename C >
constexpr auto as_( auto&& x CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT_AS ) -> decltype(auto)
{
    //  The value of a failed UFCS call, already reported
    if constexpr (std::is_same_v<CPP2_TYPEOF(x), ufcs_failure>) {
        return failed_value<C>();
    }
    else if constexpr (is_integer_as_bool_v<C, CPP2_TYPEOF(x)>) {
        static_assert(
            program_violates_type_safety_guarantee<C, CPP2_TYPEOF(x)>,
            "cpp2:as-bool-integer: 'as bool' of an integer is not a test - write x != 0"
        );
        return failed_value<C>();
    }
    else if constexpr (std::is_same_v<C, bool> && std::is_pointer_v<CPP2_TYPEOF(x)>) {
        static_assert(
            program_violates_type_safety_guarantee<C, CPP2_TYPEOF(x)>,
            "cpp2:as-bool-pointer: 'as bool' of a pointer is not a test - write p != nullptr"
        );
        return failed_value<C>();
    }
    else if constexpr (
        std::is_pointer_v<CPP2_TYPEOF(x)>
        && (specialization_of_template<C, std::unique_ptr>
            || specialization_of_template<C, std::shared_ptr>)
        )
    {
        static_assert(
            program_violates_type_safety_guarantee<C, CPP2_TYPEOF(x)>,
            "cpp2:as-raw-pointer-ownership: 'as' does not take ownership of a raw pointer - taking ownership is not a conversion; write std::unique_ptr<T>(p) or std::shared_ptr<T>(p)"
        );
        return failed_value<C>();
    }
    //  An `@enum` or `@flag_enum` value converts to an integer type as its
    //  underlying value does, so `c as int` of an `@enum<u8>` widens
    else if constexpr (
        std::is_integral_v<C> && !std::is_same_v<C, bool>
        && requires {
            { x.get_raw_value() } -> std::integral;
            static_cast<decltype(x.get_raw_value())>(x);
        }
        )
    {
        return CPP2_COPY(as_<C>(x.get_raw_value() CPP2_SOURCE_LOCATION_ARG_AS));
    }
    else if constexpr (is_narrowing_v<C, CPP2_TYPEOF(x)>) {
        static_assert(
            program_violates_type_safety_guarantee<C, CPP2_TYPEOF(x)>,
            "cpp2:as-narrowing: 'as' does not allow unsafe possibly-lossy narrowing conversions - if you're sure you want this, use 'unchecked_narrow<T>' to explicitly force the conversion and possibly lose information"
        );
        return failed_value<C>();
    }
#ifdef CPP2_NO_RTTI
    else if constexpr (is_polymorphic_downcast_v<C, CPP2_TYPEOF(x)>) {
        static_assert(
            program_violates_type_safety_guarantee<C, CPP2_TYPEOF(x)>,
            "cpp2:downcast-without-rtti: 'as' cannot check a downcast with -fno-rtti, which disables dynamic_cast - if you're sure you want this, use `unchecked_cast<T>()` to explicitly force the cast"
            );
        return failed_value<C>();
    }
#endif
    else if constexpr (
        is_unsafe_pointer_conversion_v<C, CPP2_TYPEOF(x)>
        && !is_dynamic_pointer_downcast_v<C, CPP2_TYPEOF(x)>
        )
    {
        static_assert(
            program_violates_type_safety_guarantee<C, CPP2_TYPEOF(x)>,
            "cpp2:as-unsafe-pointer: 'as' does not allow unsafe pointer conversions - if you're sure you want this, use `unchecked_cast<T>()` to explicitly force the cast"
            );
        return failed_value<C>();
    }
    //  A `@newtype`, `@quantity` or `@unit` value (cppfrontier experiment
    //  `newtype`) converts to its underlying type by its explicit conversion
    //  function, which `C{x}` would take as an initializer_list's element
    else if constexpr( requires { requires std::is_same_v<C, typename CPP2_TYPEOF(x)::cpp2_newtype_rep>; } ) {
        return static_cast<C>(CPP2_FORWARD(x));
    }
    //  and of an arithmetic underlying type to another arithmetic type as
    //  its underlying value does, so `c as i64` of a `@newtype<i32>` widens
    else if constexpr( requires {
        requires std::is_arithmetic_v<C>
            && std::is_arithmetic_v<typename CPP2_TYPEOF(x)::cpp2_newtype_rep>;
    } ) {
        return CPP2_COPY(as_<C>(
            static_cast<typename CPP2_TYPEOF(x)::cpp2_newtype_rep>(CPP2_FORWARD(x))
            CPP2_SOURCE_LOCATION_ARG_AS));
    }
    else if constexpr( !requires { as<C>(CPP2_FORWARD(x)); } ) {
        static_assert(
            program_violates_type_safety_guarantee<C, CPP2_TYPEOF(x)>,
            "cpp2:as-no-conversion: No safe 'as' cast available - please check your cast"
        );
        return failed_value<C>();
    }
    else if constexpr( std::is_same_v< CPP2_TYPEOF(as<C>(CPP2_FORWARD(x))), nonesuch_ > ) {
        static_assert(
            program_violates_type_safety_guarantee<C, CPP2_TYPEOF(x)>,
            "cpp2:as-no-conversion: No safe 'as' cast available - please check your cast"
        );
        return failed_value<C>();
    }
    //  else, with the caller's location for an 'as' that checks at run time
    else if constexpr (requires { as<C>(CPP2_FORWARD(x) CPP2_SOURCE_LOCATION_ARG_AS); }) {
        return as<C>(CPP2_FORWARD(x) CPP2_SOURCE_LOCATION_ARG_AS);
    }
    else {
        return as<C>(CPP2_FORWARD(x));
    }
}

template< typename C, auto x >
constexpr auto as_() -> decltype(auto)
{
    if constexpr (is_integer_as_bool_v<C, CPP2_TYPEOF(x)>) {
        return as_<C>(x);
    }
    else if constexpr (requires { as<C, x>(); }) {
        if constexpr( std::is_same_v< CPP2_TYPEOF((as<C, x>())), nonesuch_ > ) {
            static_assert(
                program_violates_type_safety_guarantee<C, CPP2_TYPEOF(x)>,
                "cpp2:as-narrowing: 'as' does not allow unsafe possibly-lossy narrowing conversions - if you're sure you want this, use `unchecked_narrow<T>()` to explicitly force the conversion and possibly lose information"
                );
            return failed_value<C>();
        }
        else {
            return as<C,x>();
        }
    }
    else {
        return as_<C>(x);
    }
}

//  The value that an inspect alternative `is P as c` or `is P(a, b)` binds:
//  `x as P` for a type `P`, and `x`
//  itself for a template `P`, whose `is` tests the type of `x`, or `nonesuch`
//  when `x` is not a specialization of `P`
template< typename C, typename X >
    requires requires (X& x) { as<C>(x); }
constexpr auto bound_value( X& x ) -> decltype(auto) {
#ifdef CPP2_NO_RTTI
    static_assert(
        !is_polymorphic_downcast_v<C, X>,
        "cpp2:downcast-without-rtti: 'as' cannot check a downcast with -fno-rtti, which disables dynamic_cast - if you're sure you want this, use `unchecked_cast<T>()` to explicitly force the cast"
        );
#endif
    return as<C>(x);
}

template< template <typename...> class C, typename X >
constexpr auto bound_value( X& x ) -> decltype(auto) {
    if constexpr (specialization_of_template<X, C>) {
        return (x);
    }
    else {
        return nonesuch;
    }
}

template< template <typename, auto> class C, typename X >
constexpr auto bound_value( X& x ) -> decltype(auto) {
    if constexpr (specialization_of_template_type_and_nttp<X, C>) {
        return (x);
    }
    else {
        return nonesuch;
    }
}

template< template <auto...> class C, typename X >
constexpr auto bound_value( X& x ) -> decltype(auto) {
    if constexpr (specialization_of_template_nttp<X, C>) {
        return (x);
    }
    else {
        return nonesuch;
    }
}

//  A UFCS call CPP2_UFCS(f)(obj)(params...): ufcs_function holds the lambda
//  that CPP2_UFCS(f) generates, and ufcs_receiver the object, so the object
//  is evaluated before the arguments, as in a member call obj.f(params...).
//  The lambda makes the first of the calls obj.f(params...) and
//  f(obj, params...) that compiles, or returns ufcs_nonviable when neither
//  does. It has no requires-clause, because Clang checks one without the
//  enclosing function template's block-scope using-declarations, and takes a
//  qualified name of a static and a non-static member overload as a call of
//  the non-static one without an object.
//  GCC's -Wdangling-reference takes a reference that the call returns for one
//  into these temporaries, so the call is exempt, as a call of the lambda is
#if __has_cpp_attribute(gnu::no_dangling)
    #define CPP2_UFCS_NO_DANGLING [[gnu::no_dangling]]
#else
    #define CPP2_UFCS_NO_DANGLING
#endif

//  The parameter that tells an implementation of a trait (experiment 'trait')
//  apart from the others, so that none is a better match for a call
template<string_util::fixed_string>
struct implementation {
    constexpr implementation(int) noexcept {}
};

//  The kinds of UFCS call: CPP2_UFCS_NONLOCAL, which lowering writes where a
//  call that no form takes must not be viable (in a requires-expression or
//  clause, or a namespace-scope function object), and CPP2_UFCS, whose kind
//  carries the function's name for the static assertion of a failed call
struct ufcs_nonlocal {};

template<string_util::fixed_string Name>
struct ufcs_local {};

//  The condition of a failed call's static assertion, which the compilers
//  print with the kind, and so the function's name
template<typename Kind>
constexpr bool ufcs_call_compiles = false;

struct ufcs_nonviable {};

//  Whether the lambda F takes the object and the arguments
template<typename F, typename Obj, typename... Params>
concept ufcs_viable =
    !std::is_same_v<decltype(std::declval<F const&>()(std::declval<Obj>(), std::declval<Params>()...)), ufcs_nonviable>;

template<typename F, typename Obj, typename Kind>
struct ufcs_receiver {
    F f;
    Obj&& obj;

    template<typename... Params>
    [[nodiscard]] CPP2_UFCS_NO_DANGLING constexpr auto operator()(Params&&... params) const
        noexcept(noexcept(f(CPP2_FORWARD(obj), CPP2_FORWARD(params)...))) -> decltype(auto)
        requires ufcs_viable<F, Obj, Params...>
    {
        return f(CPP2_FORWARD(obj), CPP2_FORWARD(params)...);
    }

    //  A CPP2_UFCS call that no form takes is one static assertion, or none
    //  when the object is a failed call's value, and returns a ufcs_failure
    template<typename... Params>
    constexpr auto operator()(Params&&...) const noexcept -> ufcs_failure
        requires (!std::is_same_v<Kind, ufcs_nonlocal> && !ufcs_viable<F, Obj, Params...>)
    {
        if constexpr (std::is_same_v<std::remove_cvref_t<Obj>, ufcs_failure>) {
        }
        //  It compiles with the object as an lvalue
        else if constexpr (ufcs_viable<F, Obj&, Params...>) {
            static_assert(ufcs_call_compiles<Kind>, "cpp2:inout-last-use: this call takes its object only as an lvalue, such as an 'inout' parameter, but this is the object's definite last use, which passes it as an rvalue, so the value the call leaves in it would never be used - to discard it, add '_ = obj;' after the call");
        }
        else {
            static_assert(ufcs_call_compiles<Kind>, "cpp2:ufcs-no-viable: neither 'obj.f(args...)' nor 'f(obj, args...)' compiles for this call - check the function's name, and the types of the object and the arguments");
        }
        return {};
    }
};

template<typename F, typename Kind = ufcs_nonlocal>
struct ufcs_function {
    F f;
    Kind kind{};

    template<typename Obj>
    constexpr auto operator()(Obj&& obj) const noexcept -> ufcs_receiver<F, Obj, Kind> {
        return {f, CPP2_FORWARD(obj)};
    }
};

} // impl


}

using cpp2::cpp2_new;


//  Stabilize line numbers for "compatibility" static assertions
//  and UFCS error output to keep regression test outputs cleaner
#line 9999

//-----------------------------------------------------------------------
//
//  CPP2_UFCS: Variadic macro generating a variadic lambda, oh my...
//
//-----------------------------------------------------------------------
//

#define CPP2_UFCS_IDENTITY(...)  __VA_ARGS__
#define CPP2_UFCS_REMPARENS(...) __VA_ARGS__

// Ideally, the expression `CPP2_UFCS_IS_NOTHROW` expands to
// is in the _noexcept-specifier_ of the UFCS lambda, but without 'std::declval'.
// To workaround [GCC bug 101043](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=101043),
// we instead make it a template parameter of the UFCS lambda.
// But using a template parameter, Clang also ICEs on an application.
// So we use these `NOTHROW` macros to fall back to the ideal for when not using GCC.
#define CPP2_UFCS_IS_NOTHROW(MVFWD,QUALID,TEMPKW,...) \
   requires { requires  requires { std::declval<Obj>().CPP2_UFCS_REMPARENS QUALID TEMPKW __VA_ARGS__(std::declval<Params>()...); }; \
              requires    noexcept(std::declval<Obj>().CPP2_UFCS_REMPARENS QUALID TEMPKW __VA_ARGS__(std::declval<Params>()...)); } \
|| requires { requires !requires { std::declval<Obj>().CPP2_UFCS_REMPARENS QUALID TEMPKW __VA_ARGS__(std::declval<Params>()...); }; \
              requires noexcept(MVFWD(CPP2_UFCS_REMPARENS QUALID __VA_ARGS__)(std::declval<Obj>(), std::declval<Params>()...)); }
#define CPP2_UFCS_IS_NOTHROW_PARAM(...)                     /*empty*/
#define CPP2_UFCS_IS_NOTHROW_ARG(MVFWD,QUALID,TEMPKW,...)   CPP2_UFCS_IS_NOTHROW(MVFWD,QUALID,TEMPKW,__VA_ARGS__)
#if defined(__GNUC__) && !defined(__clang__)
    #undef  CPP2_UFCS_IS_NOTHROW_PARAM
    #undef  CPP2_UFCS_IS_NOTHROW_ARG
    #define CPP2_UFCS_IS_NOTHROW_PARAM(MVFWD,QUALID,TEMPKW,...) , bool IsNothrow = CPP2_UFCS_IS_NOTHROW(MVFWD,QUALID,TEMPKW,__VA_ARGS__)
    #define CPP2_UFCS_IS_NOTHROW_ARG(...)                       IsNothrow
    #if __GNUC__ < 11
        #undef  CPP2_UFCS_IS_NOTHROW_PARAM
        #undef  CPP2_UFCS_IS_NOTHROW_ARG
        #define CPP2_UFCS_IS_NOTHROW_PARAM(...)    /*empty*/
        #define CPP2_UFCS_IS_NOTHROW_ARG(...)      false // GCC 10 UFCS is always potentially-throwing.
    #endif
#endif

//  CPP2_UFCS(f)(obj)(params...): see ufcs_function
#define CPP2_UFCS_(LAMBDADEFCAPT,KIND,MVFWD,QUALID,TEMPKW,...) \
cpp2::impl::ufcs_function{ \
[LAMBDADEFCAPT]< \
    typename Obj, typename... Params \
    CPP2_UFCS_IS_NOTHROW_PARAM(MVFWD,QUALID,TEMPKW,__VA_ARGS__) \
  > \
  CPP2_LAMBDA_NO_DISCARD (Obj&& obj, Params&& ...params) CPP2_FORCE_INLINE_LAMBDA_CLANG \
  noexcept(CPP2_UFCS_IS_NOTHROW_ARG(MVFWD,QUALID,TEMPKW,__VA_ARGS__)) CPP2_FORCE_INLINE_LAMBDA -> decltype(auto) \
  { \
    if constexpr (requires{ CPP2_FORWARD(obj).CPP2_UFCS_REMPARENS QUALID TEMPKW __VA_ARGS__(CPP2_FORWARD(params)...); }) { \
        return CPP2_FORWARD(obj).CPP2_UFCS_REMPARENS QUALID TEMPKW __VA_ARGS__(CPP2_FORWARD(params)...); \
    } \
    else if constexpr (requires{ MVFWD(CPP2_UFCS_REMPARENS QUALID __VA_ARGS__)(CPP2_FORWARD(obj), CPP2_FORWARD(params)...); }) { \
        return MVFWD(CPP2_UFCS_REMPARENS QUALID __VA_ARGS__)(CPP2_FORWARD(obj), CPP2_FORWARD(params)...); \
    } \
    else { \
        return cpp2::impl::ufcs_nonviable{}; \
    } \
  } \
  KIND(__VA_ARGS__) \
}

//  The kinds of call: a CPP2_UFCS call's kind names the function, and its
//  receiver has the failure overload
#define CPP2_UFCS_LOCAL(...) , cpp2::impl::ufcs_local<#__VA_ARGS__>{}
#define CPP2_UFCS_NONLOCAL_KIND(...)

#define CPP2_UFCS(...)                                    CPP2_UFCS_(&,CPP2_UFCS_LOCAL,CPP2_UFCS_IDENTITY,(),,__VA_ARGS__)
#define CPP2_UFCS_MOVE(...)                               CPP2_UFCS_(&,CPP2_UFCS_LOCAL,std::move,(),,__VA_ARGS__)
#define CPP2_UFCS_FORWARD(...)                            CPP2_UFCS_(&,CPP2_UFCS_LOCAL,CPP2_FORWARD,(),,__VA_ARGS__)
#define CPP2_UFCS_TEMPLATE(...)                           CPP2_UFCS_(&,CPP2_UFCS_LOCAL,CPP2_UFCS_IDENTITY,(),template,__VA_ARGS__)
#define CPP2_UFCS_QUALIFIED_TEMPLATE(QUALID,...)          CPP2_UFCS_(&,CPP2_UFCS_LOCAL,CPP2_UFCS_IDENTITY,QUALID,template,__VA_ARGS__)
#define CPP2_UFCS_NONLOCAL(...)                           CPP2_UFCS_(,CPP2_UFCS_NONLOCAL_KIND,CPP2_UFCS_IDENTITY,(),,__VA_ARGS__)
#define CPP2_UFCS_TEMPLATE_NONLOCAL(...)                  CPP2_UFCS_(,CPP2_UFCS_NONLOCAL_KIND,CPP2_UFCS_IDENTITY,(),template,__VA_ARGS__)
#define CPP2_UFCS_QUALIFIED_TEMPLATE_NONLOCAL(QUALID,...) CPP2_UFCS_(,CPP2_UFCS_NONLOCAL_KIND,CPP2_UFCS_IDENTITY,QUALID,template,__VA_ARGS__)


//  GCC 10 doesn't support 'requires' in forward declarations in some cases
//  Workaround: Disable the requires clause where that gets reasonable behavior
//  Diagnostic: static_assert the other cases that can't be worked around
#if !defined(__clang__) && defined(__GNUC__) && __GNUC__ == 10
    #define CPP2_REQUIRES(...) /* empty */
    #define CPP2_REQUIRES_(...) static_assert(false, "cpp2:gcc-version: GCC 11 or higher is required to support variables and type-scope functions that have a 'requires' clause. This includes a type-scope 'forward' parameter of non-wildcard type, such as 'func: (this, forward s: std::string)', which relies on being able to add a 'requires' clause - in that case, use 'forward s: _' instead if you need the result to compile with GCC 10.")
#else
    #define CPP2_REQUIRES(...) requires (__VA_ARGS__)
    #define CPP2_REQUIRES_(...) requires (__VA_ARGS__)
#endif

//  Restore clang signed-to-unsigned conversion warnings
#ifdef __clang__
    #pragma clang diagnostic pop
#endif

#endif // CPP2_CPP2UTIL_H
