#pragma once

// Renaming what a name declares or refers to, in every file that is searched.

#include <cppfrontier/language_server.hpp>
#include <cppfrontier/source.hpp>
#include <cppfrontier/translator.hpp>

#include "definitions.hpp"
#include "fact_entries.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cppfrontier::lsp {

// A file that rename searches: an open document, or a header one includes.
struct searched_file final {
    std::string uri;
    // Whether it is an open document.
    bool open = false;
    // The canonical path; empty for a document that is not a file.
    std::string path;
    std::vector<std::string> lines;
    const translation_result* translation = nullptr;
    // Clang's facts of its names; null when none are current, as `unbound` says.
    const std::vector<fact_entry>* facts = nullptr;
    std::string unbound;
    definitions bound;
    std::vector<source_line> categories;

    [[nodiscard]] auto key() const -> const std::string& { return path.empty() ? uri : path; }
    // `name` at `at`, for a message.
    [[nodiscard]] auto place(std::string_view name, source_position at) const -> std::string {
        return "'" + std::string{name} + "' at " + std::filesystem::path{key()}.filename().string() + ":" +
               std::to_string(at.line) + ":" + std::to_string(at.column);
    }
};

struct rename_request final {
    const std::vector<searched_file>& files;
    // The file of `files` that holds the name, and where.
    const searched_file& here;
    source_position position;
    // Absent to ask only whether the name can be renamed.
    std::optional<std::string_view> new_name;
    // The workspace folder, or empty.
    const std::string& workspace;
    const header_reader& header_text;
};

// What renaming the name at `position` renames, or why it cannot be renamed.
[[nodiscard]] auto rename(const rename_request& request) -> rename_response;

}
