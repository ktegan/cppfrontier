#pragma once

// The names that may complete a word, and the signatures of an open call.

#include <cppfrontier/experiments.hpp>
#include <cppfrontier/language_server.hpp>
#include <cppfrontier/translator.hpp>

#include "check_result.hpp"

#include <string>
#include <vector>

namespace cppfrontier::lsp {

struct completion_request final {
    const std::string& source;
    const std::vector<std::string>& lines;
    const experiment_set& experiments;
    source_position position;
    // What the last check found, and the translation of the text it checked;
    // null when there is none.
    const check_result* checked = nullptr;
    const translation_result* translation = nullptr;
};

// The names that may complete the word before the position.
[[nodiscard]] auto complete(const completion_request& request) -> std::vector<completion_item>;

// The functions that the innermost call open at the position may name.
[[nodiscard]] auto signatures(const completion_request& request) -> signature_response;

}
