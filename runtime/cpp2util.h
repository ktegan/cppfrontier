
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
    #include <cerrno>
    #include <compare>
    #include <concepts>
    #include <cstddef>
    #include <cstdint>
    #include <cstdio>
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
    #include <utility>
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
#else
    #define CPP2_SOURCE_LOCATION_PARAM
    #define CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT
    #define CPP2_SOURCE_LOCATION_PARAM_SOLO
    #define CPP2_SOURCE_LOCATION_ARG
    #define CPP2_SOURCE_LOCATION_VALUE              std::string("")
#endif

//  For C++23: make this std::string_view and drop the macro
//      Before C++23 std::string_view was not guaranteed to be trivially copyable,
//      and so in<T> will pass it by const& and really it should be by value
#define CPP2_MESSAGE_PARAM  char const*
#define CPP2_CONTRACT_MSG   cpp2::message_to_cstr_adapter

inline auto message_to_cstr_adapter( CPP2_MESSAGE_PARAM msg ) -> CPP2_MESSAGE_PARAM { return msg ? msg : ""; }
inline auto message_to_cstr_adapter( std::string const& msg ) -> CPP2_MESSAGE_PARAM { return msg.c_str(); }

class contract_group {
public:
    using handler = void (*)(CPP2_MESSAGE_PARAM msg CPP2_SOURCE_LOCATION_PARAM);

    constexpr contract_group  (handler h = {}) : reporter{h} { }
    constexpr auto set_handler(handler h = {}) { reporter = h; }
    constexpr auto is_active  () const -> bool    { return reporter != handler{}; }

    constexpr auto enforce(bool b, CPP2_MESSAGE_PARAM msg = "" CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT)
                                          -> void { if (!b) report_violation(msg CPP2_SOURCE_LOCATION_ARG); }
    constexpr auto report_violation(CPP2_MESSAGE_PARAM msg = "" CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT)
                                          -> void { if (reporter) reporter(msg CPP2_SOURCE_LOCATION_ARG); }
private:
    handler reporter;
};

//  A contract that fails in a constant evaluation calls this function, which is
//  not constexpr, so the evaluation is not a constant expression
inline auto contract_violation_in_constant_evaluation() -> void { }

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

    auto is_id_char = [](char c) { 
        return std::isalnum(c) || c == '_';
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
            static_assert(flag, "Unsupported int_to_string Base");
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


//-----------------------------------------------------------------------
// 
//  Invalid/null dereference checking - cases that would result in UB.
//
//     - Null pointer
//     - std::unique_ptr that owns nothing
//     - std::shared_ptr with no managed object
//     - std::optional with no value
//     - std::expected containing an unexpected value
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

constexpr auto assert_not_null(auto&& arg CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> decltype(auto)
{
    //  NOTE: This "!= T{}" test may or may not work for STL iterators. The standard
    //        doesn't guarantee that using == and != will reliably report whether an
    //        STL iterator has the default-constructed value. So use it only for raw *...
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
//      integer_division_operand says, to enable the check
//

//  A class or enum that converts to an integer, as std::atomic<int> and
//  std::reference_wrapper<int> do by the conversion that `+x` applies, or a
//  std::chrono::duration of an integer, which divides as its count does
template<typename T>
concept integer_division_operand =
    requires (T const& t) { requires std::is_integral_v<decltype(+t)>; }
    || requires { T::zero(); requires std::is_integral_v<typename T::rep>; };

#define CPP2_ASSERT_NOT_ZERO_IMPL \
    requires (std::is_integral_v<CPP2_TYPEOF(arg)> && \
              integer_division_operand<NumType>) \
{ \
    if (0 == arg) { \
        type_safety.report_violation("integer division by zero attempt detected"  CPP2_SOURCE_LOCATION_ARG); \
    } \
    return arg; \
}

template<typename NumType, auto arg>
constexpr auto assert_not_zero([[maybe_unused]] char _ CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> auto
    CPP2_ASSERT_NOT_ZERO_IMPL

template<typename NumType, auto arg>
constexpr auto assert_not_zero([[maybe_unused]] char _ CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> auto
{
    return arg;
}

template<typename NumType>
constexpr auto assert_not_zero(auto   arg CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> auto
    CPP2_ASSERT_NOT_ZERO_IMPL

template<typename NumType>
constexpr auto assert_not_zero(auto&& arg CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> decltype(auto)
    requires (!std::is_integral_v<CPP2_TYPEOF(arg)>
              && integer_division_operand<CPP2_TYPEOF(arg)> && integer_division_operand<NumType>)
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

template<typename NumType>
constexpr auto assert_not_zero(auto&& arg CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> decltype(auto)
    requires (!integer_division_operand<CPP2_TYPEOF(arg)> || !integer_division_operand<NumType>)
{
    return CPP2_FORWARD(arg);
}

#define CPP2_ASSERT_NOT_ZERO(NumType, arg)          (cpp2::impl::assert_not_zero<NumType>((arg)))
#define CPP2_ASSERT_NOT_ZERO_LITERAL(NumType, arg)  (cpp2::impl::assert_not_zero<NumType, (arg)>('_'))


//-----------------------------------------------------------------------
// 
//  Subscript bounds checking - cases that would result in UB.
//  A container with a key_type, such as std::flat_map, is indexed by key,
//  so it is not checked.
//
#define CPP2_ASSERT_IN_BOUNDS_IMPL \
    requires (std::is_integral_v<CPP2_TYPEOF(arg)> && \
              requires { std::size(x); std::ssize(x); x[arg]; std::begin(x) + 2; } && \
              !requires { typename CPP2_TYPEOF(x)::key_type; }) \
{ \
    auto max = [&]() -> auto { \
        if constexpr (std::is_signed_v<CPP2_TYPEOF(arg)>) { return std::ssize(x); } \
        else { return std::size(x); } \
    }; \
    if (!(0 <= arg && arg < max())) { \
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

//  An index of a class or enum type that converts to an integer is converted
//  once, so the value checked is the one indexed by
constexpr auto assert_in_bounds(auto&& x, auto&& arg CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> decltype(auto)
    requires (!std::is_integral_v<CPP2_TYPEOF(arg)> &&
              requires { requires std::is_integral_v<decltype(+arg)>; } &&
              requires { std::size(x); std::ssize(x); x[+arg]; std::begin(x) + 2; } &&
              !requires { typename CPP2_TYPEOF(x)::key_type; })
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
    err += type_name<decltype(x)>();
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

template<typename T>
    requires (!std::is_void_v<T>)
using in =
    std::conditional_t <
        prefer_pass_by_value<T>,
        T const,
        T const&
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
            "a reference initialized from a temporary would dangle");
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
//  constructor, as `m: M = (x)` does
//
template<typename M, typename X>
constexpr auto assign_one(M& m, X&& x) -> void
{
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
[[deprecated("no conversion to text exists for this type - give it a to_string() member, a cpp2::to_string overload or an operator<<")]]
inline auto no_text_conversion() -> std::string
{
    return "(customize me - no cpp2::to_string overload exists for this type)";
}

inline auto to_string(auto const& x) -> std::string
{
    using X = CPP2_TYPEOF(x);

    //  Handle degenerate case
    if constexpr (std::is_same_v<X, std::string>) {
        return x;
    }

    //  Else customize bool
    else if constexpr (std::is_same_v<X, bool>) {
        return x ? "true" : "false";
    }

    //  Else a std::integral_constant by its value
    else if constexpr (integral_constant_like<X>) {
        return cpp2::to_string(X::value);
    }

    //  Else customize char (before int)
    else if constexpr (std::is_same_v<X, char>) {
        return std::string{ x };
    }

    //  Else prefer string_view if available, which includes char*
    else if constexpr (std::is_convertible_v<X, std::string_view>) {
        return std::string{ x };
    }

    //  Else prefer a member to_string() if available
    else if constexpr( requires { { x.to_string() } -> std::convertible_to<std::string>; } ) {
        return x.to_string();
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
    //  Need to guard this with is_any otherwise the get_if is illegal
    if constexpr (is_any<std::monostate, Ts...>) if (std::get_if<std::monostate>(&v) != nullptr) return "(empty)";

    return std::visit([](auto&& arg) -> std::string {
        return cpp2::to_string(arg);
    }, v);
}

template < typename T, typename U>
inline auto to_string(std::pair<T,U> const& p) -> std::string
{
    return "(" + cpp2::to_string(p.first) + ", " + cpp2::to_string(p.second) + ")";
}

template < typename... Ts>
inline auto to_string(std::tuple<Ts...> const& t) -> std::string
{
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

//  MSVC supports it but doesn't define __cpp_lib_format until the ABI stablizes, but here
//  don't care about that, so consider it as supported since VS 2019 16.10 (_MSC_VER 1929)
#if defined(__cpp_lib_format) || (defined(_MSC_VER) && _MSC_VER >= 1929)
inline auto to_string(auto&& value, std::string_view fmt) -> std::string
{
    if constexpr (integral_constant_like<CPP2_TYPEOF(value)>) {
        auto v = CPP2_TYPEOF(value)::value;
        return std::vformat(fmt, std::make_format_args(v));
    }
    else {
        return std::vformat(fmt, std::make_format_args(value));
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

//  An interpolated string literal joins its pieces with one braced list,
//  which evaluates them left to right
constexpr auto concat(std::initializer_list<std::string_view> pieces) -> std::string
{
    auto size = std::size_t{0};
    for (auto piece : pieces) {
        size += piece.size();
    }
    auto result = std::string{};
    result.reserve(size);
    for (auto piece : pieces) {
        result += piece;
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
    else if constexpr (
        std::is_polymorphic_v<C>
        && std::is_polymorphic_v<X>
    )
    {
#ifdef CPP2_NO_RTTI
        static_assert(
            dependent_false<C>::value,
            "'is' cannot test a downcast with -fno-rtti, which disables dynamic_cast"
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
//  and "is predicate" for generic function used as predicate
//

template <typename X>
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
        auto magnitude = U(x);
        if constexpr (std::is_signed_v<X>) { if (x < 0) { magnitude = U(0) - U(x); } }
        return std::numeric_limits<C>::digits >= std::numeric_limits<U>::digits
            || magnitude <= (U(1) << std::numeric_limits<C>::digits);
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
//  Whether `as<C>` of a `std::any`, `std::optional` or `std::variant` `x` can
//  return a `C` it holds: any `C` of a `std::any`, the value type or a base of
//  it of a `std::optional`, and an alternative of a `std::variant`, whatever
//  the cv-qualifiers of `C`
template< typename C, typename X >
constexpr bool can_hold_as = false;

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
            //  A std::any that can hold a `C`, and any std::variant or
            //  std::optional, converts by its own `as`
            ||  (requires { C{CPP2_FORWARD(x)}; } && !can_hold_as<C, CPP2_TYPEOF(x)>
                 && !specialization_of_template<CPP2_TYPEOF(x), std::optional>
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
            "'as' a type that is no alternative of the std::variant - write (v as A) as T to convert the alternative A it holds"
            );
        return nonesuch;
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
//  structured binding (cppfrontier experiment `patterns`): tuple-like, an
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
//  or a std::any
constexpr auto is( std::any const& x, auto&& value ) -> auto
{
    //  Predicate case
    if constexpr (valid_predicate<decltype(value), decltype(x)>) {
        return static_cast<bool>(value(x));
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
            "'as' a type the std::optional cannot hold - write o.has_value() to test for a value, or (o as V) as T to convert the V it holds"
            );
        return nonesuch;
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

//  is Type
//
template<typename T, typename X>
    requires std::is_same_v<X, std::expected<T, typename X::error_type>>
constexpr auto is(X const& x) -> bool
{
    return x.has_value();
}

template<typename T, typename U, typename V>
    requires std::is_same_v<T, empty>
constexpr auto is(std::expected<U, V> const& x) -> bool
{
    return !x.has_value();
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


//  as
//
template<typename T, typename X>
    requires std::is_same_v<X, std::expected<T, typename X::error_type>>
constexpr auto as(X const& x) -> decltype(auto)
{
    return x.value();
}

//  as std::unexpected<T>
//
template<typename T, typename X>
    requires (
        std::is_same_v<T, std::unexpected<typename X::error_type>>
        && std::is_same_v<X, std::expected<typename X::value_type, typename X::error_type>>
    )
constexpr auto as(X const& x) -> decltype(auto)
{
    // It's UB to call `error` if `has_value` is true.
    if (x.has_value()) {
        Throw(
            std::runtime_error("Cannot cast 'expected' to 'unexpected' because it has a value"),
            "Cannot cast 'expected' to 'unexpected' because it has a value");
    }

    return std::unexpected<typename X::error_type>(x.error());
}
#endif


//  `T is X` for a type `T`: whether `x is X` is statically true for an `x` of
//  type `T`, and for `void`, whether `X` is `void`; for a constant `T`, as in
//  a type, it is `T is X`
//
template<typename X, typename T>
constexpr auto type_is() -> bool {
    if constexpr (std::is_void_v<T>) { return std::is_void_v<X>; }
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

template<typename X, auto V>
constexpr auto type_is() -> bool { return static_cast<bool>(is<X>(V)); }

template<template<typename...> class X, auto V>
constexpr auto type_is() -> bool { return static_cast<bool>(is<X>(V)); }

template<template<typename, auto> class X, auto V>
constexpr auto type_is() -> bool { return static_cast<bool>(is<X>(V)); }


//  A value query outside generic code: a value that can never match is an error
//
constexpr auto is_value( auto const& x, auto&& value ) -> bool
{
    static_assert(!std::is_same_v<decltype(is(x, CPP2_FORWARD(value))), std::false_type>,
        "value cannot be compared with the subject");
    return is(x, CPP2_FORWARD(value));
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
//  TT is the type we actually store for 'first' and 'last'.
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
        T
    >;

    TT first;
    TT last;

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
        if (include_last) { 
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
    }

    //  The value of an iterator or subscript out of the range
    static constexpr auto out_of_range(TT const& last) -> T {
        if constexpr (std::default_initializable<T>) { return T{}; }
        else { return last; }
    }

    class iterator 
    {
        TT first;
        TT last;
        TT curr;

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

        constexpr iterator() requires std::default_initializable<TT> : first{}, last{}, curr{} { }

        constexpr iterator(TT const& f, TT const& l, TT start) : first{ f }, last{ l }, curr{ start } {}

        auto operator<=>(iterator const&) const = default;

        constexpr operator typename range<const T>::iterator() const { return {first, last, curr}; }

        //  In this section, we don't use relational comparisons so that
        //  this works when T is a less-powerful-than-random-access iterator
        //
        constexpr auto operator*() const -> T
        {
            if (curr != last) { 
                if constexpr (std::is_same_v<T, TT>) { 
                    return curr;
                }
                else {
                    return unchecked_narrow<T>(curr);
                }
            }
            else { 
                return out_of_range(last);
            }
        }

        //  An arithmetic iterator stops at last, which a floating-point
        //  range's elements may step past
        constexpr auto operator++()    -> iterator& {
            if (curr != last ) {
                ++curr;
                if constexpr (std::is_arithmetic_v<T>) { if (last < curr) { curr = last; } }
            }
            return *this;
        }
        constexpr auto operator--()    -> iterator& { if (curr != first) { --curr; }  return *this; }
        constexpr auto operator++(int) -> iterator  { auto old = *this;  ++*this;  return old; }
        constexpr auto operator--(int) -> iterator  { auto old = *this;  --*this;  return old; }

        //  And now all the random-access operations which can use relational
        //  comparisons (these functions are valid if T is random-access)
        //
        constexpr auto operator[](difference_type i) const -> T {
            if (curr + i != last) { 
                if constexpr (std::is_same_v<T, TT>) { 
                    return curr + i;
                }
                else {
                    return unchecked_narrow<T>(curr + i);
                }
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
    constexpr auto begin()  const -> const_iterator { return iterator{ first, last, first }; }
    constexpr auto end()    const -> const_iterator { return iterator{ first, last, last }; }
    constexpr auto begin()        -> iterator       { return iterator{ first, last, first }; }
    constexpr auto end()          -> iterator       { return iterator{ first, last, last }; }
    constexpr auto size()   const -> std::size_t    { return unchecked_narrow<std::size_t>(ssize()); }
    constexpr auto ssize()  const -> std::ptrdiff_t {
        //  A floating-point range holds each first + i before last
        if constexpr (std::is_floating_point_v<T>) { return static_cast<std::ptrdiff_t>(std::ceil(last - first)); }
        else { return last - first; }
    }
    constexpr auto empty()  const -> bool           { return first == last; }

    constexpr auto front() const -> T { 
        type_safety.enforce(!empty()); 
        if constexpr (std::is_same_v<T, TT>) { 
            return first;
        }
        else {
            return unchecked_narrow<T>(first);
        }
    }

    constexpr auto back() const -> T { 
        type_safety.enforce(!empty()); 
        if constexpr (std::is_same_v<T, TT>) { 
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
            if constexpr (std::is_same_v<T, TT>) { 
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

template<typename T>
constexpr auto contains(range<T> const& r, auto const& t)
    -> bool
{
    if (r.empty()) {
        return false;
    }
    return r.front() <= t && t <= r.back();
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
            "comparing bool values using < <= >= > is unsafe and not allowed - are you missing parentheses?"
            );
    }
    else if constexpr (
        std::is_integral_v<T> &&
        std::is_integral_v<U> &&
        std::is_signed_v<T> != std::is_signed_v<U>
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
            "mixed signed/unsigned comparison is unsafe - prefer using .ssize() instead of .size(), consider using std::cmp_less or similar instead, or consider explicitly casting one of the values to change signedness by using 'as' or 'cpp2::unchecked_narrow'"
            );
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
        "attempted to compare '<' for incompatible types"
        );
    return nonesuch;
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
        "attempted to compare '<=' for incompatible types"
        );
    return nonesuch;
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
        "attempted to compare '>' for incompatible types"
        );
    return nonesuch;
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
        "attempted to compare '>=' for incompatible types"
        );
    return nonesuch;
}


//  A comparison with a non-negative decimal literal, which converts to either
//  signedness without changing its value, rejects only bool operands; so the
//  mixed-sign comparison warning does not apply
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#define CPP2_CMP_LITERAL(name, op) \
CPP2_FORCE_INLINE constexpr auto name(auto&& t, auto&& u) \
    -> decltype(auto) \
{ \
    static_assert( \
        !std::is_same_v<CPP2_TYPEOF(t), bool> && !std::is_same_v<CPP2_TYPEOF(u), bool>, \
        "comparing bool values using < <= >= > is unsafe and not allowed - are you missing parentheses?" \
        ); \
    return CPP2_FORWARD(t) op CPP2_FORWARD(u); \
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
    if constexpr (is_integer_as_bool_v<C, CPP2_TYPEOF(x)>) {
        static_assert(
            program_violates_type_safety_guarantee<C, CPP2_TYPEOF(x)>,
            "'as bool' of an integer is not a test - write x != 0"
        );
    }
    else if constexpr (is_narrowing_v<C, CPP2_TYPEOF(x)>) {
        static_assert(
            program_violates_type_safety_guarantee<C, CPP2_TYPEOF(x)>,
            "'as' does not allow unsafe possibly-lossy narrowing conversions - if you're sure you want this, use 'unchecked_narrow<T>' to explicitly force the conversion and possibly lose information"
        );
    }
#ifdef CPP2_NO_RTTI
    else if constexpr (is_polymorphic_downcast_v<C, CPP2_TYPEOF(x)>) {
        static_assert(
            program_violates_type_safety_guarantee<C, CPP2_TYPEOF(x)>,
            "'as' cannot check a downcast with -fno-rtti, which disables dynamic_cast - if you're sure you want this, use `unchecked_cast<T>()` to explicitly force the cast"
            );
    }
#endif
    else if constexpr (
        is_unsafe_pointer_conversion_v<C, CPP2_TYPEOF(x)>
        && !is_dynamic_pointer_downcast_v<C, CPP2_TYPEOF(x)>
        )
    {
        static_assert(
            program_violates_type_safety_guarantee<C, CPP2_TYPEOF(x)>,
            "'as' does not allow unsafe pointer conversions - if you're sure you want this, use `unchecked_cast<T>()` to explicitly force the cast"
            );
    }
    //  A `@newtype`, `@quantity` or `@unit` value (cppfrontier experiment
    //  `newtype`) converts to its underlying type by its explicit conversion
    //  function, which `C{x}` would take as an initializer_list's element
    else if constexpr( requires { requires std::is_same_v<C, typename CPP2_TYPEOF(x)::cpp2_newtype_rep>; } ) {
        return static_cast<C>(CPP2_FORWARD(x));
    }
    else if constexpr( !requires { as<C>(CPP2_FORWARD(x)); } ) {
        static_assert(
            program_violates_type_safety_guarantee<C, CPP2_TYPEOF(x)>,
            "No safe 'as' cast available - please check your cast"
        );
    }
    else if constexpr( std::is_same_v< CPP2_TYPEOF(as<C>(CPP2_FORWARD(x))), nonesuch_ > ) {
        static_assert(
            program_violates_type_safety_guarantee<C, CPP2_TYPEOF(x)>,
            "No safe 'as' cast available - please check your cast"
        );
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
                "'as' does not allow unsafe possibly-lossy narrowing conversions - if you're sure you want this, use `unchecked_narrow<T>()` to explicitly force the conversion and possibly lose information"
                );
        }
        return as<C,x>();
    }
    else {
        return as_<C>(x);
    }
}

//  The value that an inspect alternative `is P as c` or `is P(a, b)` binds
//  (cppfrontier experiment `patterns`): `x as P` for a type `P`, and `x`
//  itself for a template `P`, whose `is` tests the type of `x`, or `nonesuch`
//  when `x` is not a specialization of `P`
template< typename C, typename X >
    requires requires (X& x) { as<C>(x); }
constexpr auto bound_value( X& x ) -> decltype(auto) {
#ifdef CPP2_NO_RTTI
    static_assert(
        !is_polymorphic_downcast_v<C, X>,
        "'as' cannot check a downcast with -fno-rtti, which disables dynamic_cast - if you're sure you want this, use `unchecked_cast<T>()` to explicitly force the cast"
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

//  A UFCS call CPP2_UFCS(f)(obj)(params...): ufcs_function holds the lambda
//  that CPP2_UFCS(f) generates, and ufcs_receiver the object, so the object
//  is evaluated before the arguments, as in a member call obj.f(params...)
template<typename F, typename Obj>
struct ufcs_receiver {
    F f;
    Obj&& obj;

    template<typename... Params>
    [[nodiscard]] constexpr auto operator()(Params&&... params) const
        noexcept(noexcept(f(CPP2_FORWARD(obj), CPP2_FORWARD(params)...))) -> decltype(auto)
        requires requires { f(CPP2_FORWARD(obj), CPP2_FORWARD(params)...); }
    {
        return f(CPP2_FORWARD(obj), CPP2_FORWARD(params)...);
    }
};

template<typename F>
struct ufcs_function {
    F f;

    template<typename Obj>
    constexpr auto operator()(Obj&& obj) const noexcept -> ufcs_receiver<F, Obj> {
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

#define CPP2_UFCS_EMPTY(...)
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

// Ideally, the expression `CPP2_UFCS_CONSTRAINT_ARG` expands to
// is in the _requires-clause_ of the UFCS lambda.
// To workaround an MSVC bug within a member function 'F' where UFCS is also for 'F'
// (<https://github.com/hsutter/cppfront/pull/506#issuecomment-1826086952>),
// we instead make it a template parameter of the UFCS lambda.
// But using a template parameter, Clang also ICEs and GCC rejects a local 'F'.
// Also, Clang rejects the SFINAE test case when using 'std::declval'.
// So we use these `CONSTRAINT` macros to fall back to the ideal for when not using MSVC.
#define CPP2_UFCS_CONSTRAINT_PARAM(...)                   /*empty*/
#define CPP2_UFCS_CONSTRAINT_ARG(MVFWD,QUALID,TEMPKW,...) \
   requires { CPP2_FORWARD(obj).CPP2_UFCS_REMPARENS QUALID TEMPKW __VA_ARGS__(CPP2_FORWARD(params)...); } \
|| requires { MVFWD(CPP2_UFCS_REMPARENS QUALID __VA_ARGS__)(CPP2_FORWARD(obj), CPP2_FORWARD(params)...); }
#if defined(_MSC_VER)
    #undef  CPP2_UFCS_CONSTRAINT_PARAM
    #undef  CPP2_UFCS_CONSTRAINT_ARG
    #define CPP2_UFCS_CONSTRAINT_PARAM(MVFWD,QUALID,TEMPKW,...) , bool IsViable = \
   requires { std::declval<Obj>().CPP2_UFCS_REMPARENS QUALID TEMPKW __VA_ARGS__(std::declval<Params>()...); } \
|| requires { MVFWD(CPP2_UFCS_REMPARENS QUALID __VA_ARGS__)(std::declval<Obj>(), std::declval<Params>()...); }
    #define CPP2_UFCS_CONSTRAINT_ARG(...)                 IsViable
#endif

//  CPP2_UFCS(f)(obj)(params...): see ufcs_function
#define CPP2_UFCS_(LAMBDADEFCAPT,SFINAE,MVFWD,QUALID,TEMPKW,...) \
cpp2::impl::ufcs_function{ \
[LAMBDADEFCAPT]< \
    typename Obj, typename... Params \
    CPP2_UFCS_IS_NOTHROW_PARAM(MVFWD,QUALID,TEMPKW,__VA_ARGS__) \
    CPP2_UFCS_CONSTRAINT_PARAM(MVFWD,QUALID,TEMPKW,__VA_ARGS__) \
  > \
  CPP2_LAMBDA_NO_DISCARD (Obj&& obj, Params&& ...params) CPP2_FORCE_INLINE_LAMBDA_CLANG \
  noexcept(CPP2_UFCS_IS_NOTHROW_ARG(MVFWD,QUALID,TEMPKW,__VA_ARGS__)) CPP2_FORCE_INLINE_LAMBDA -> decltype(auto) \
    SFINAE( requires CPP2_UFCS_CONSTRAINT_ARG(MVFWD,QUALID,TEMPKW,__VA_ARGS__) ) \
  { \
    if constexpr      (requires{ CPP2_FORWARD(obj).CPP2_UFCS_REMPARENS QUALID TEMPKW __VA_ARGS__(CPP2_FORWARD(params)...); }) { \
        return                   CPP2_FORWARD(obj).CPP2_UFCS_REMPARENS QUALID TEMPKW __VA_ARGS__(CPP2_FORWARD(params)...); \
    } \
    else if constexpr (requires{ MVFWD(CPP2_UFCS_REMPARENS QUALID __VA_ARGS__)(CPP2_FORWARD(obj), CPP2_FORWARD(params)...); }) { \
        return                   MVFWD(CPP2_UFCS_REMPARENS QUALID __VA_ARGS__)(CPP2_FORWARD(obj), CPP2_FORWARD(params)...); \
    } \
    else if constexpr (requires{ obj.CPP2_UFCS_REMPARENS QUALID TEMPKW __VA_ARGS__(CPP2_FORWARD(params)...); }) { \
        static_assert( cpp2::impl::dependent_false<Obj>::value, "error: implicit discard of an object's modified value is not allowed - this function call modifies 'obj', but 'obj' is never used again in the function so the new value is never used - if that's what you intended, add another line '_ = obj;' afterward to explicitly discard the new value of the object" ); \
        CPP2_FORWARD(obj).CPP2_UFCS_REMPARENS QUALID TEMPKW __VA_ARGS__(CPP2_FORWARD(params)...); \
        MVFWD(CPP2_UFCS_REMPARENS QUALID __VA_ARGS__)(CPP2_FORWARD(obj), CPP2_FORWARD(params)...); \
    } \
    else if constexpr (requires{ MVFWD(CPP2_UFCS_REMPARENS QUALID __VA_ARGS__)(obj, CPP2_FORWARD(params)...); }) { \
        static_assert( cpp2::impl::dependent_false<Obj>::value, "error: implicit discard of an object's modified value is not allowed - this function call modifies 'obj', but 'obj' is never used again in the function so the new value is never used - if that's what you intended, add another line '_ = obj;' afterward to explicitly discard the new value of the object" ); \
        CPP2_FORWARD(obj).CPP2_UFCS_REMPARENS QUALID TEMPKW __VA_ARGS__(CPP2_FORWARD(params)...); \
        MVFWD(CPP2_UFCS_REMPARENS QUALID __VA_ARGS__)(CPP2_FORWARD(obj), CPP2_FORWARD(params)...); \
    } \
    else { \
        static_assert( cpp2::impl::dependent_false<Obj>::value, "this function call syntax tries 'obj.func(...)', then 'func(obj,...);', but both failed - if this function call is passing a local variable that will be modified by the function, but that variable is never used again in the function so the new value is never used, that's likely the problem - if that's what you intended, add another line '_ = obj;' afterward to explicitly discard the new value of the object" ); \
        CPP2_FORWARD(obj).CPP2_UFCS_REMPARENS QUALID TEMPKW __VA_ARGS__(CPP2_FORWARD(params)...); \
        MVFWD(CPP2_UFCS_REMPARENS QUALID __VA_ARGS__)(CPP2_FORWARD(obj), CPP2_FORWARD(params)...); \
    } \
  } \
}

#define CPP2_UFCS(...)                                    CPP2_UFCS_(&,CPP2_UFCS_EMPTY,CPP2_UFCS_IDENTITY,(),,__VA_ARGS__)
#define CPP2_UFCS_MOVE(...)                               CPP2_UFCS_(&,CPP2_UFCS_EMPTY,std::move,(),,__VA_ARGS__)
#define CPP2_UFCS_FORWARD(...)                            CPP2_UFCS_(&,CPP2_UFCS_EMPTY,CPP2_FORWARD,(),,__VA_ARGS__)
#define CPP2_UFCS_TEMPLATE(...)                           CPP2_UFCS_(&,CPP2_UFCS_EMPTY,CPP2_UFCS_IDENTITY,(),template,__VA_ARGS__)
#define CPP2_UFCS_QUALIFIED_TEMPLATE(QUALID,...)          CPP2_UFCS_(&,CPP2_UFCS_EMPTY,CPP2_UFCS_IDENTITY,QUALID,template,__VA_ARGS__)
#define CPP2_UFCS_NONLOCAL(...)                           CPP2_UFCS_(,CPP2_UFCS_IDENTITY,CPP2_UFCS_IDENTITY,(),,__VA_ARGS__)
#define CPP2_UFCS_TEMPLATE_NONLOCAL(...)                  CPP2_UFCS_(,CPP2_UFCS_IDENTITY,CPP2_UFCS_IDENTITY,(),template,__VA_ARGS__)
#define CPP2_UFCS_QUALIFIED_TEMPLATE_NONLOCAL(QUALID,...) CPP2_UFCS_(,CPP2_UFCS_IDENTITY,CPP2_UFCS_IDENTITY,QUALID,template,__VA_ARGS__)


//  GCC 10 doesn't support 'requires' in forward declarations in some cases
//  Workaround: Disable the requires clause where that gets reasonable behavior
//  Diagnostic: static_assert the other cases that can't be worked around
#if !defined(__clang__) && defined(__GNUC__) && __GNUC__ == 10
    #define CPP2_REQUIRES(...) /* empty */
    #define CPP2_REQUIRES_(...) static_assert(false, "GCC 11 or higher is required to support variables and type-scope functions that have a 'requires' clause. This includes a type-scope 'forward' parameter of non-wildcard type, such as 'func: (this, forward s: std::string)', which relies on being able to add a 'requires' clause - in that case, use 'forward s: _' instead if you need the result to compile with GCC 10.")
#else
    #define CPP2_REQUIRES(...) requires (__VA_ARGS__)
    #define CPP2_REQUIRES_(...) requires (__VA_ARGS__)
#endif

//  Restore clang signed-to-unsigned conversion warnings
#ifdef __clang__
    #pragma clang diagnostic pop
#endif

#endif // CPP2_CPP2UTIL_H
