#pragma once

#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iosfwd>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <cppfrontier/json.hpp>
#include <cppfrontier/language_server.hpp>

// A Language Server Protocol adapter over `language_server`, speaking JSON-RPC
// 2.0 with full-document synchronization.
namespace cppfrontier::lsp {

// The next `Content-Length` framed message, or nothing at the end of `input`
// or on a malformed header.
[[nodiscard]] auto read_message(std::istream& input) -> std::optional<std::string>;
auto write_message(std::ostream& output, std::string_view content) -> void;

// The 0-based UTF-16 offset of each 0-based byte offset in `line`, and of its
// end: a byte inside a character has the offset of its start. Bytes that are
// not valid UTF-8 count as one code unit each.
[[nodiscard]] auto utf16_offsets(std::string_view line) -> std::vector<std::uint32_t>;
// The 0-based UTF-16 offset of 1-based byte column `column` in `line`.
[[nodiscard]] auto utf16_offset(std::string_view line, std::uint32_t column) -> std::uint32_t;
// The 1-based byte column of 0-based UTF-16 offset `offset` in `line`. An
// offset inside a surrogate pair is the start of its character, and one past
// the end of the line is the end of the line.
[[nodiscard]] auto byte_column(std::string_view line, std::uint32_t offset) -> std::uint32_t;

class session final {
public:
    // The messages to send in reply to `message`: a response to a request,
    // and any notifications. With `more_input`, a document that the message
    // opens or changes is translated when the next message is handled, unless
    // that opens or changes documents too, so that only the latest text of
    // each document is translated. A translated document's diagnostics are
    // the translator's, with Clang's from its last check where the text did
    // not change; a request checks the documents first.
    auto handle(std::string_view message, bool more_input = false) -> std::vector<std::string>;
    // Checks each translated document with Clang, parsing only the bodies of
    // the declarations its edit changed, and publishes the diagnostics that
    // changed: its own and those of the headers it includes.
    auto check() -> std::vector<std::string>;
    // Whether a document that `check` parsed only some bodies of is not yet
    // checked whole, or one's preamble for the next check is neither built
    // nor being built.
    [[nodiscard]] auto has_idle_work() const -> bool;
    // Starts building each such preamble on a thread of its own, then checks
    // one such document whole and publishes the diagnostics that changed. A
    // whole check ends, and stays to do, once `stop` is true.
    auto idle(const std::function<bool()>& stop = {}) -> std::vector<std::string>;
    // Waits for the preambles being built, and keeps them.
    auto finish_preparing() -> void;
    [[nodiscard]] auto server() const noexcept -> const language_server& { return server_; }
    [[nodiscard]] auto exited() const noexcept -> bool { return exit_code_.has_value(); }
    // 0 after `shutdown` then `exit`, else 1.
    [[nodiscard]] auto exit_code() const noexcept -> int { return exit_code_.value_or(EXIT_FAILURE); }

private:
    struct document final {
        std::uint64_t version = 0;
        std::vector<std::string> lines;
        // The `utf16_offsets` of each line, or none for an ASCII line, whose byte
        // and UTF-16 columns agree.
        std::vector<std::vector<std::uint32_t>> utf16;
        // Whether the text begins with a byte order mark, which the translator
        // skips and the client counts as a character of the first line.
        bool byte_order_mark = false;
    };

    // The lines of `text`, read as a document's.
    [[nodiscard]] static auto read_document(std::string_view text) -> document;
    auto dispatch(const std::string& method, const json::value& params,
                  std::vector<std::string>& notifications) -> json::value;
    // The replies to `message`, before pending documents are translated.
    auto respond(std::string_view message) -> std::vector<std::string>;
    // Records the text of an open document, which `translate_pending` translates.
    auto open(const std::string& uri, std::uint64_t version, std::string text) -> void;
    // Translates each document opened or changed since the last call and
    // publishes its diagnostics, then those of each open document that
    // includes one and was not translated after it, once.
    auto translate_pending(std::vector<std::string>& notifications) -> void;
    // Translates a document and publishes its diagnostics.
    auto translate(const std::string& uri, std::uint64_t version, std::string text,
                   std::vector<std::string>& notifications) -> void;
    // Publishes the diagnostics of `uri`, an open document or a header file,
    // unless they are those last published and not `always`.
    auto publish(const std::string& uri, std::vector<std::string>& notifications, bool always) -> void;
    // The lines of `uri`: an open document's, else those of the file at `path`.
    [[nodiscard]] auto lines_of(const std::string& uri, const std::string& path) const -> document;
    // The 1-based position of `params`' `position` in the open document `uri`.
    [[nodiscard]] auto position_in(const std::string& uri, const json::value& params) const
        -> std::optional<source_position>;
    // Translates an open document again, as the language server holds it.
    auto reopen(const std::string& uri, std::vector<std::string>& notifications) -> void;
    [[nodiscard]] auto to_lsp(const document& file, source_position position) const -> json::value;
    [[nodiscard]] auto to_lsp(const document& file, const source_span& span) const -> json::value;

    language_server server_;
    std::map<std::string, document> documents_;
    // The diagnostics last published for each URI.
    std::map<std::string, std::string> published_;
    // The documents opened or changed and not yet translated, each with its text.
    std::vector<std::pair<std::string, std::string>> pending_;
    bool initialized_ = false;
    // The client registers file watchers dynamically.
    bool watch_headers_ = false;
    bool shutdown_ = false;
    std::optional<int> exit_code_;
};

// Serves `input` until `exit` or the end of input; returns the exit code. A
// document is checked with Clang when no input is waiting, and checked whole
// once input pauses.
auto run(std::istream& input, std::ostream& output) -> int;

}
