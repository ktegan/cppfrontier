#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <cppfrontier/decisions.hpp>
#include <cppfrontier/experiments.hpp>

namespace cppfrontier {

enum class trace_sink_kind : std::uint8_t { none, stderr_stream };

struct trace_sink final {
    trace_sink_kind kind = trace_sink_kind::none;
};

// How the generated file gets the standard library: inferred `#include`s, or
// all of it through `cpp2util.h` (`CPP2_INCLUDE_STD` or `CPP2_IMPORT_STD`).
enum class standard_library_mode : std::uint8_t { inferred, include_all, import_all };

struct translation_options final {
    // The path written in `#line` directives, whose directory an included
    // `.h2` header is searched in first.
    std::string source_path;
    // The directories an included `.h2` header is searched in after that.
    std::vector<std::string> include_directories;
    // The text of the file at a path, such as an editor's unsaved text, or
    // none to read the file.
    std::function<std::optional<std::string>(const std::string&)> read_file;
    bool include_standard_headers = true;
    standard_library_mode standard_library = standard_library_mode::inferred;
    bool check_division_by_zero = true;
    bool check_subscripts = true;
    bool check_null_dereference = true;
    // `<`, `<=`, `>` and `>=` through `cpp2::impl::cmp_*`, which rejects mixed-sign integers.
    bool check_comparisons = true;
    bool exceptions = true;
    bool rtti = true;
    // Rejects Cpp1 lines other than comments and imports.
    bool pure_cpp2 = false;
    bool line_directives = true;
    // A leading comment naming the translator and its version.
    bool emit_version_info = false;
    // When set, the output is wrapped in `#ifndef`/`#define` of this name.
    std::string header_guard;
    // The opt-in language experiments; a stage asks `experiments.enabled("name")`.
    experiment_set experiments;
    // `-checked-arithmetic`: integer arithmetic, shifts and `T(x)` conversions
    // through `cpp2::checked_*` (runtime/cpp2checked.h), which report a result
    // the type cannot hold.
    bool checked_arithmetic = false;

    // Enables experiment `name`, or every one for "all", as
    // `experiment_set::enable` does. `checked-arithmetic`, an experiment that
    // became `-checked-arithmetic`, names that flag, which "all" sets too.
    auto enable_experiment(std::string_view name) -> bool {
        if (name == "checked-arithmetic" || name == "all") checked_arithmetic = true;
        return name == "checked-arithmetic" || experiments.enable(name);
    }
    // The typed check `invalidated-view`, a use of a borrow after a change to
    // what it refers into; off with `-no-invalidated-view`.
    bool check_invalidated_view = true;
    // With `check_invalidated_view`, a store of a borrow of an object that ends
    // with the function into one that outlives it is `escaping-borrow`; off
    // with `-no-escaping-store`.
    bool check_escaping_store = true;
    // With `check_invalidated_view`, reads the standard library's borrow
    // rules (runtime/borrow-rules.txt); off with `-no-default-borrow-rules`.
    bool default_borrow_rules = true;
    // With `check_invalidated_view`, a Cpp1 free function with no body,
    // borrow rule or attribute returns a borrow of its arguments
    // (`-strict-borrows`, P1179's default).
    bool strict_borrows = false;
    // The borrow rules files (`-borrow-rules=path`), read after the defaults.
    std::vector<std::string> borrow_rules;
    // The decision round's choices, when Clang compiles the translation: a
    // definite last use is moved unless these keep it unmoved. Without them
    // (`-translate-only`), lowering keeps a last use unmoved where the callee
    // is one the translator knows takes a non-const lvalue reference
    // (decision 43).
    std::optional<decisions> decided;
    // A test hook: when set, lowering also compares the declaration bindings
    // with its text scans of names, and stores here where they disagree.
    std::vector<std::string>* binding_shadow = nullptr;
};

}
