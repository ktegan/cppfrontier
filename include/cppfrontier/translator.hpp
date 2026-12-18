#pragma once

#include <algorithm>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include <cppfrontier/ir.hpp>
#include <cppfrontier/lowered.hpp>
#include <cppfrontier/options.hpp>

namespace cppfrontier {

struct translation_result final {
    translation_options options;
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
    [[nodiscard]] translation_result translate_source(const std::string& source) const;
    [[nodiscard]] translation_result translate_source(const std::string& source, translation_options options) const;
};

struct file_request final {
    std::uint64_t index = 0;
    std::string source;
    translation_options options;
};

struct file_result final {
    std::uint64_t index = 0;
    translation_result translation;
    bool completed = false;
};

class parallel_translator final {
public:
    explicit parallel_translator(unsigned worker_count = 0) noexcept;
    // Stops the batches in progress; a cancel that stops no request stops the
    // next batch instead. Requests not yet started are returned with
    // `completed` false.
    void request_cancel();
    // A request whose translation throws completes with an `internal-error` diagnostic.
    // `finish`, if given, runs on each completed result in the worker that
    // translated it, such as to compile it; an exception it throws is an
    // `internal-error` diagnostic of the result.
    [[nodiscard]] std::vector<file_result> translate_files(
        const std::vector<file_request>& requests,
        const std::function<void(file_result&)>& finish = {});

private:
    struct batch;

    unsigned worker_count_;
    std::mutex mutex_;
    std::vector<batch*> running_;
    // A cancel for the next batch.
    bool pending_cancel_ = false;
    // Whether the current cancel has stopped a request of a running batch.
    bool cancel_effective_ = false;
};
}
