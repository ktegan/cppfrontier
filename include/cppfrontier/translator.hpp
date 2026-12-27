#pragma once

#include <algorithm>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <cppfrontier/ir.hpp>
#include <cppfrontier/lowered.hpp>
#include <cppfrontier/options.hpp>

namespace cppfrontier {

// Makes each warning among `diagnostics` that `options` asks to be an error one.
auto raise_warnings(const translation_options& options, std::vector<diagnostic>& diagnostics) -> void;

struct translation_result final {
    translation_options options;
    // The input's path.
    std::string path;
    std::string cpp1;
    // The source of each `@print` type, written to stdout at translation time.
    std::string printed;
    token_list tokens;
    std::vector<diagnostic> diagnostics;
    // `lowered.main.line_map()`.
    std::vector<std::pair<source_position, source_position>> source_map;
    // `cpp1` with the Cpp2 nodes its text was made for.
    lowered_unit lowered;
    // The paths of the `.h2` headers read, those its headers include too.
    std::vector<std::string> headers;
    ir_program program;

    [[nodiscard]] auto has_errors() const noexcept -> bool {
        return std::any_of(diagnostics.begin(), diagnostics.end(), [](const diagnostic& value) {
            return value.severity == diagnostic_severity::error;
        });
    }
};

class translator final {
public:
    [[nodiscard]] translation_result translate(const translation_input& input, translation_options options = {}) const;
    // Translates a file without a path.
    [[nodiscard]] translation_result translate_source(std::string source, translation_options options = {}) const;
};

// The translation of `input`, or one with an `internal-error` diagnostic when it throws.
[[nodiscard]] auto translate_or_report(const translation_input& input, const translation_options& options)
    -> translation_result;

struct file_request final {
    std::uint64_t index = 0;
    translation_input input;
    translation_options options;
};

struct file_result final {
    std::uint64_t index = 0;
    translation_result translation;
};

class parallel_translator final {
public:
    explicit parallel_translator(unsigned worker_count = 0) noexcept;
    // A request whose translation throws completes with an `internal-error` diagnostic.
    // `finish`, if given, runs on each result in the worker that
    // translated it, such as to compile it; an exception it throws is an
    // `internal-error` diagnostic of the result.
    [[nodiscard]] std::vector<file_result> translate_files(
        const std::vector<file_request>& requests,
        const std::function<void(file_result&)>& finish = {});

private:
    unsigned worker_count_;
};
}
