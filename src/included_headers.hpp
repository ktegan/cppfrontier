#pragma once

#include <cppfrontier/pipeline.hpp>
#include <cppfrontier/source.hpp>
#include <cppfrontier/translator.hpp>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace cppfrontier {

// The path of the file at `path`, the same for each spelling of it.
[[nodiscard]] auto canonical_path(const std::string& path) -> std::string;

// The `.h2` headers that one translation reads. Each `#include "x.h2"` or
// `#include <x.h2>` is found as a Cpp1 compiler finds it, in the including
// file's directory (only for `"x.h2"`) and then in the include directories,
// and each header is read and translated up
// to its declarations once. A header included again while it is being read,
// through a cycle, includes nothing there, as its guard makes it.
class included_headers final {
public:
    // Translates a header's text up to its declarations, reading the headers
    // it includes through this set.
    using translate_function =
        std::function<translation_result(const translation_input&, const translation_options&,
                                         included_headers&)>;

    struct header final {
        std::string path;
        translation_result translation;
        // What its declarations take that a named return type may avoid.
        named_return_names names;
        // The headers it includes, with the line of each `#include`.
        std::vector<std::pair<std::uint32_t, std::size_t>> includes;
        // Its first error, `path(line,col): message`, in the header that has
        // it when that is one it includes.
        std::string first_error;
    };

    explicit included_headers(translate_function translate) : translate_{std::move(translate)} {}

    // Marks the input at `path` as being read, so that a header that includes
    // it includes nothing there.
    auto enter_input(const std::string& path) -> void;
    // The headers that the `#include "x.h2"` and `<x.h2>` directives of
    // `source`, the file at `from`, name, with the line of each, those outside
    // `#if` groups first, read with `options`; one error at each outside `#if` groups that is not
    // found or read, nests too deep or has errors of its own. A whole-file include
    // guard is no `#if` group. `program` and `tokens` are the parsed
    // declarations and the tokens of `source`: an `include-cycle` error is
    // each first use in them of a type, function or object that a file being
    // read, which `source` includes through a cycle from an `#include` among
    // its leading lines, declares.
    auto include(const source_text& source, const std::string& from, const ir_program& program,
                 const token_list& tokens, const translation_options& options,
                 std::vector<diagnostic>& diagnostics)
        -> std::vector<std::pair<std::uint32_t, std::size_t>>;
    [[nodiscard]] auto at(std::size_t index) const -> const header& { return headers_[index]; }
    // The paths of the headers read, in the order they were first included.
    [[nodiscard]] auto paths() const -> std::vector<std::string>;
    // The names that the headers that `direct` names and those they include
    // take, each header without errors once. Its `spaces_of` is valid while
    // this set is.
    [[nodiscard]] auto named_return_names_of(
        const std::vector<std::pair<std::uint32_t, std::size_t>>& direct) const
        -> included_named_return_names;

private:
    [[nodiscard]] auto first_error(const translation_result& translation,
                                   const std::string& path) const -> std::string;

    // A file being read: its path, its parsed declarations and its number of
    // leading lines once it includes headers, and the line of the `#include`
    // it reads.
    struct open_file final {
        std::string path;
        const ir_program* program = nullptr;
        std::uint32_t code_begin = 0;
        std::uint32_t line = 0;
    };
    // The uses in `tokens` of the namespace-scope types, functions and objects
    // that `file` declares, which the file of `program` cannot see when the
    // `#include` that `file` reads is among its leading lines.
    auto report_cycle_uses(const open_file& file, const source_text& source,
                           const ir_program& program, const token_list& tokens,
                           std::vector<diagnostic>& diagnostics) const -> void;

    std::deque<header> headers_;
    // The headers by their canonical path, and the files being read, by
    // canonical path and outermost first.
    std::map<std::string, std::size_t> by_path_;
    std::map<std::string, open_file> reading_;
    // Each name of the form of a named return type that a header takes, with
    // the header and the namespace of each.
    std::map<std::string, std::vector<std::pair<std::size_t, std::string>>, std::less<>>
        named_returns_by_name_;
    std::vector<open_file*> open_;
    // The headers being read, outermost first.
    std::vector<std::size_t> stack_;
    // The first error of the header that each error at `path(line,col)`
    // reports has errors.
    std::map<std::string, std::string> nested_errors_;
    translate_function translate_;
};

// Adds the declarations of the headers that `direct` names, and of those they
// include, each header once and those it includes first, to
// `program.included`, with their symbols. Each is at the position of the
// `#include` line of `direct` through which it is first reached. A header
// with errors adds none.
auto add_included_declarations(ir_program& program, const included_headers& headers,
                               const std::vector<std::pair<std::uint32_t, std::size_t>>& direct)
    -> void;

// Adds the namespace-scope declarations of the Cpp1 lines of the same
// headers to `cpp1`, each at the same `#include` line.
auto add_included_cpp1_declarations(cpp1_model& cpp1, const included_headers& headers,
                                    const std::vector<std::pair<std::uint32_t, std::size_t>>& direct)
    -> void;

}
