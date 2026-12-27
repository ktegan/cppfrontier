#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include <cppfrontier/experiments.hpp>

namespace cppfrontier {

enum class trace_sink_kind : std::uint8_t { none, stderr_stream };

struct trace_sink final {
    trace_sink_kind kind = trace_sink_kind::none;
};

// How the generated file gets the standard library: inferred `#include`s, or
// all of it through `cpp2util.h` (`CPP2_INCLUDE_STD` or `CPP2_IMPORT_STD`).
enum class standard_library_mode : std::uint8_t { inferred, include_all, import_all };

// A file to translate.
struct translation_input final {
    std::string source;
    // The path written in `#line` directives, whose directory an included
    // `.h2` header is searched in first.
    std::string path;
    // When set, the output is wrapped in `#ifndef`/`#define` of this name.
    std::string header_guard;
};

// The settings of a translation, which hold for each file of it.
struct translation_options final {
    // The directories an included `.h2` header is searched in after its
    // includer's.
    std::vector<std::string> include_directories;
    // The text of the file at a path, such as an editor's unsaved text, or
    // none to read the file.
    std::function<std::optional<std::string>(const std::string&)> read_file;
    standard_library_mode standard_library = standard_library_mode::inferred;
    bool check_division_by_zero = true;
    bool check_subscripts = true;
    bool check_null_dereference = true;
    // `<`, `<=`, `>` and `>=` through `cpp2::impl::cmp_*`, which rejects mixed-sign integers.
    bool check_comparisons = true;
    bool exceptions = true;
    bool rtti = true;
    // The C++ standard Clang checks the translation as: "c++20", "c++23" or "c++26".
    std::string standard = "c++23";
    // Rejects Cpp1 lines other than comments and imports.
    bool pure_cpp2 = false;
    bool line_directives = true;
    // A leading comment naming the translator and its version.
    bool emit_version_info = false;
    // The opt-in language experiments; a stage asks `experiments.enabled("name")`.
    experiment_set experiments;
    // `-checked-arithmetic`: integer arithmetic, shifts and `T(x)` conversions
    // through `cpp2::checked_*` (runtime/cpp2checked.h), which report a result
    // the type cannot hold.
    bool checked_arithmetic = false;
    // The typed check `invalidated-view`, a use of a borrow after a change to
    // what it refers into; off with `-no-invalidated-view`.
    bool check_invalidated_view = true;
    // With `check_invalidated_view`, a store of a borrow of an object that ends
    // with the function into one that outlives it is `escaping-borrow`; off
    // with `-no-escaping-store`.
    bool check_escaping_store = true;
    // The typed check `use-after-move` of a use of a name after an explicit
    // move; off with `-no-use-after-move`.
    bool check_use_after_move = true;
    // The typed check `copied-last-use`, a warning on a copy at the last use
    // of a name that moving it would avoid; off with `-no-copied-last-use`.
    bool check_copied_last_use = true;
    // `-Werror` and `-Werror=code`: every warning, and those of these codes, are errors.
    bool warnings_are_errors = false;
    std::set<std::string, std::less<>> error_codes;
    // `-upstream-warnings`: warns of code that upstream cppfront accepts too
    // and gives another meaning.
    bool upstream_warnings = false;
    // `-view-capture-warnings`: with `check_invalidated_view`, warns of a
    // function expression that outlives the function and captures a view that
    // the caller passed by value, which copies the view alone.
    bool view_capture_warnings = false;
    // Reads the standard library's borrow rules (runtime/borrow-rules.txt),
    // which every typed check reads; off with `-no-default-borrow-rules`.
    bool default_borrow_rules = true;
    // The borrow rules files (`-borrow-rules=path`), read after the defaults.
    std::vector<std::string> borrow_rules;
};

}
