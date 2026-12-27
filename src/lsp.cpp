#include <cppfrontier/lsp.hpp>

#include <cppfrontier/command_line.hpp>

#include "unicode.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <istream>
#include <limits>
#include <ostream>
#include <set>
#include <sstream>
#include <thread>

namespace cppfrontier::lsp {

namespace {

constexpr auto max_message_size = std::size_t{1} << 28;
// Below 2^53, so a double holds each integer up to it exactly.
constexpr auto max_exact_integer = 9.0e15;

// A pause in typing, after which the check of the bodies starts, and the
// intervals at which input is looked for before and during it.
constexpr auto typing_pause = std::chrono::milliseconds{400};
constexpr auto pause_poll_interval = std::chrono::milliseconds{10};
constexpr auto check_poll_interval = std::chrono::milliseconds{5};

constexpr auto json_rpc_version = "2.0";

// The JSON-RPC and LSP error codes.
enum error_code : int {
    parse_error = -32700,
    invalid_request = -32600,
    method_not_found = -32601,
    invalid_parameters = -32602,
    server_not_initialized = -32002,
    request_refused = -32803,
};

// LSP's DiagnosticSeverity, MessageType, SymbolKind and CompletionItemKind.
namespace severity_code {
constexpr auto error = 1;
constexpr auto warning = 2;
constexpr auto information = 3;
}
constexpr auto information_message = 3;
namespace symbol_code {
constexpr auto module_name = 2;
constexpr auto namespace_name = 3;
constexpr auto class_name = 5;
constexpr auto interface = 11;
constexpr auto function = 12;
constexpr auto variable = 13;
}
namespace completion_code {
constexpr auto method = 2;
constexpr auto function = 3;
constexpr auto field = 5;
constexpr auto variable = 6;
constexpr auto class_name = 7;
constexpr auto module_name = 9;
constexpr auto keyword = 14;
constexpr auto type_parameter = 25;
}

constexpr auto publish_diagnostics_method = "textDocument/publishDiagnostics";
constexpr auto watch_registration_id = "cppfrontier-watch-headers";

// A document's URI and text.
using pending_document = std::pair<std::string, std::string>;

// The byte length and UTF-16 length of the character starting `text`; a byte
// that does not start a valid UTF-8 sequence is one of each.
auto next_character(std::string_view text) -> std::pair<std::size_t, std::uint32_t> {
    const auto [code_point, length] = unicode::first_character(text);
    if (length == 0) return {1, 1};
    return {length, code_point >= unicode::first_supplementary ? 2u : 1u};
}

auto lower(std::string_view text) -> std::string {
    auto result = std::string{text};
    for (auto& value : result) value = static_cast<char>(std::tolower(static_cast<unsigned char>(value)));
    return result;
}

auto response(const json::value& id, json::value result) -> std::string {
    return json::serialize(json::object{{"jsonrpc", json_rpc_version}, {"id", id}, {"result", std::move(result)}});
}

auto error_response(const json::value& id, error_code code, std::string_view message) -> std::string {
    return json::serialize(json::object{{"jsonrpc", json_rpc_version}, {"id", id},
        {"error", json::object{{"code", static_cast<int>(code)}, {"message", message}}}});
}

auto notification(std::string_view method, json::value params) -> std::string {
    return json::serialize(json::object{{"jsonrpc", json_rpc_version}, {"method", method},
                                        {"params", std::move(params)}});
}

auto symbol_kind(declaration_kind kind) -> int {
    switch (kind) {
    case declaration_kind::function: return symbol_code::function;
    case declaration_kind::object: return symbol_code::variable;
    case declaration_kind::namespace_node: return symbol_code::namespace_name;
    case declaration_kind::type: return symbol_code::class_name;
    case declaration_kind::concept_declaration: return symbol_code::interface;
    case declaration_kind::using_declaration: return symbol_code::module_name;
    }
    return symbol_code::variable;
}

// The lines of `text`, each ended by an LF, a CRLF or a CR, as the translator reads them.
auto split_lines(std::string_view text) -> std::vector<std::string> {
    auto lines = std::vector<std::string>{};
    for (;;) {
        const auto newline = text.find_first_of("\r\n");
        lines.emplace_back(text.substr(0, newline));
        if (newline == std::string_view::npos) break;
        text.remove_prefix(newline + (text.substr(newline).starts_with("\r\n") ? 2 : 1));
    }
    return lines;
}

// Invalid request parameters.
struct invalid_params final {
    std::string message = "Invalid params";
};
struct unknown_method final {};
// A request that the server cannot carry out, as a rename it rejects.
struct request_failed final {
    std::string message;
};

auto member(const json::value& value, std::string_view key) -> const json::value& {
    const auto* found = value.find(key);
    if (found == nullptr) throw invalid_params{};
    return *found;
}

auto string_member(const json::value& value, std::string_view key) -> const std::string& {
    const auto& found = member(value, key);
    if (!found.is_string()) throw invalid_params{};
    return found.as_string();
}

auto unsigned_member(const json::value& value, std::string_view key) -> std::uint64_t {
    const auto& found = member(value, key);
    if (!found.is_number() || found.as_number() < 0 || found.as_number() > max_exact_integer ||
        std::floor(found.as_number()) != found.as_number()) {
        throw invalid_params{};
    }
    return static_cast<std::uint64_t>(found.as_number());
}

}

auto read_message(std::istream& input) -> std::optional<std::string> {
    auto length = std::optional<std::size_t>{};
    auto header = std::string{};
    auto any_header = false;
    while (std::getline(input, header)) {
        if (header.ends_with('\r')) header.pop_back();
        if (header.empty()) {
            if (!any_header) continue;
            break;
        }
        any_header = true;
        const auto colon = header.find(':');
        if (colon == std::string::npos) return std::nullopt;
        if (lower(std::string_view{header}.substr(0, colon)) != "content-length") continue;
        // As in HTTP, spaces and tabs around the value are not part of it.
        auto value = std::string_view{header}.substr(colon + 1);
        value.remove_prefix(std::min(value.find_first_not_of(" \t"), value.size()));
        value.remove_suffix(value.size() - (value.find_last_not_of(" \t") + 1));
        auto parsed = std::size_t{0};
        const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
        if (result.ec != std::errc{} || result.ptr != value.data() + value.size() ||
            parsed > max_message_size) {
            return std::nullopt;
        }
        length = parsed;
    }
    if (!length || !input) return std::nullopt;
    auto content = std::string(*length, '\0');
    input.read(content.data(), static_cast<std::streamsize>(*length));
    if (static_cast<std::size_t>(input.gcount()) != *length) return std::nullopt;
    return content;
}

auto write_message(std::ostream& output, std::string_view content) -> void {
    output << "Content-Length: " << content.size() << "\r\n\r\n" << content;
    output.flush();
}

auto utf16_offsets(std::string_view line) -> std::vector<std::uint32_t> {
    auto offsets = std::vector<std::uint32_t>{};
    offsets.reserve(line.size() + 1);
    auto offset = std::uint32_t{0};
    for (auto position = std::size_t{0}; position < line.size();) {
        const auto [bytes, units] = next_character(line.substr(position));
        offsets.insert(offsets.end(), bytes, offset);
        position += bytes;
        offset += units;
    }
    offsets.push_back(offset);
    return offsets;
}

namespace {

// The offset in `text` of the LSP position `value`: a line past the last is
// the text's end, and a character past its line's end is the line's end.
auto text_offset(std::string_view text, const json::value& value) -> std::size_t {
    const auto character = unsigned_member(value, "character");
    auto begin = std::size_t{0};
    for (auto line = unsigned_member(value, "line"); line != 0; --line) {
        const auto newline = text.find_first_of("\r\n", begin);
        if (newline == std::string_view::npos) return text.size();
        begin = newline + (text.substr(newline).starts_with("\r\n") ? 2 : 1);
    }
    const auto end = std::min(text.find_first_of("\r\n", begin), text.size());
    return begin - 1 + byte_column(text.substr(begin, end - begin), static_cast<std::uint32_t>(
        std::min<std::uint64_t>(character, std::numeric_limits<std::uint32_t>::max())));
}

// Applies one of the `contentChanges` of a change to `text`: the text of a
// range, or without one, of the whole document.
auto apply_change(std::string& text, const json::value& change) -> void {
    const auto& replacement = string_member(change, "text");
    const auto* range = change.find("range");
    if (range == nullptr) {
        text = replacement;
        return;
    }
    const auto begin = text_offset(text, member(*range, "start"));
    const auto end = text_offset(text, member(*range, "end"));
    if (end < begin) throw invalid_params{};
    text.replace(begin, end - begin, replacement);
}

}

auto utf16_offset(std::string_view line, std::uint32_t column) -> std::uint32_t {
    return utf16_offsets(line)[std::min<std::size_t>(column == 0 ? 0 : column - 1, line.size())];
}

auto byte_column(std::string_view line, std::uint32_t offset) -> std::uint32_t {
    auto position = std::size_t{0};
    for (auto units = std::uint32_t{0}; position < line.size();) {
        const auto [bytes, width] = next_character(line.substr(position));
        if (units + width > offset) break;
        units += width;
        position += bytes;
    }
    return static_cast<std::uint32_t>(position + 1);
}

auto session::to_lsp(const document& file, source_position position) const -> json::value {
    const auto line = position.line == 0 ? 0 : position.line - 1;
    const auto text = line < file.lines.size() ? std::string_view{file.lines[line]}
                                               : std::string_view{};
    const auto byte = std::min<std::size_t>(position.column == 0 ? 0 : position.column - 1,
                                            text.size());
    const auto character = line < file.utf16.size() && !file.utf16[line].empty()
        ? file.utf16[line][byte] : static_cast<std::uint32_t>(byte);
    return json::object{{"line", line},
                        {"character", character + (line == 0 && file.byte_order_mark ? 1 : 0)}};
}

auto session::to_lsp(const document& file, const source_span& span) const -> json::value {
    auto end = span.end;
    if (end.line < span.begin.line ||
        (end.line == span.begin.line && end.column < span.begin.column)) {
        end = span.begin;
    }
    return json::object{{"start", to_lsp(file, span.begin)}, {"end", to_lsp(file, end)}};
}

auto session::read_document(std::string_view text) -> document {
    auto file = document{};
    file.lines = split_lines(text);
    file.byte_order_mark = file.lines.front().starts_with(unicode::byte_order_mark);
    if (file.byte_order_mark) file.lines.front().erase(0, unicode::byte_order_mark.size());
    for (const auto& line : file.lines) {
        const auto ascii = std::ranges::all_of(line, unicode::is_ascii);
        file.utf16.push_back(ascii ? std::vector<std::uint32_t>{} : utf16_offsets(line));
    }
    return file;
}

auto session::open(const std::string& uri, std::uint64_t version, std::string text) -> void {
    auto& file = documents_[uri];
    file = read_document(text);
    file.version = version;
    const auto found = std::ranges::find(pending_, uri, &pending_document::first);
    if (found != pending_.end()) found->second = std::move(text);
    else pending_.emplace_back(uri, std::move(text));
}

auto session::translate_pending(std::vector<std::string>& notifications) -> void {
    const auto pending = std::exchange(pending_, {});
    for (const auto& [uri, text] : pending) {
        translate(uri, documents_.at(uri).version, text, notifications);
    }
    auto dependents = std::vector<std::string>{};
    for (auto changed = pending.begin(); changed != pending.end(); ++changed) {
        for (auto& dependent : server_.dependents(changed->first)) {
            const auto later = std::ranges::find(changed, pending.end(), dependent,
                                                 &pending_document::first);
            if (later == pending.end() && std::ranges::find(dependents, dependent) ==
                                              dependents.end()) {
                dependents.push_back(std::move(dependent));
            }
        }
    }
    for (const auto& dependent : dependents) reopen(dependent, notifications);
}

auto session::translate(const std::string& uri, std::uint64_t version, std::string text,
                        std::vector<std::string>& notifications) -> void {
    server_.translate_document({uri, version, std::move(text)});
    publish(uri, notifications, true);
}

auto session::lines_of(const std::string& uri, const std::string& path) const -> document {
    if (const auto found = documents_.find(uri); found != documents_.end()) return found->second;
    auto input = std::ifstream{path.empty() ? uri_path(uri) : path, std::ios::binary};
    auto text = std::ostringstream{};
    text << input.rdbuf();
    // An editor opens a file without its byte order mark.
    auto file = read_document(text.str());
    file.byte_order_mark = false;
    return file;
}

auto session::publish(const std::string& uri, std::vector<std::string>& notifications, bool always) -> void {
    const auto found = documents_.find(uri);
    const auto file = lines_of(uri, {});
    const auto version = found != documents_.end() ? found->second.version : 0;
    auto diagnostics = json::array{};
    for (const auto& issue : server_.diagnostics(uri, version)) {
        const auto severity = issue.severity == diagnostic_severity::error ? severity_code::error
            : issue.severity == diagnostic_severity::warning ? severity_code::warning : severity_code::information;
        diagnostics.push_back(json::object{{"range", to_lsp(file, issue.span)},
            {"severity", severity}, {"code", issue.code}, {"source", "cppfrontier"},
            {"message", issue.message}});
    }
    auto serialized = json::serialize(diagnostics);
    auto& last = published_[uri];
    if (!always && last == serialized) return;
    last = std::move(serialized);
    auto params = json::object{{"uri", uri}, {"diagnostics", std::move(diagnostics)}};
    if (found != documents_.end()) params.emplace_back("version", version);
    notifications.push_back(notification(publish_diagnostics_method, std::move(params)));
}

auto session::check() -> std::vector<std::string> {
    auto notifications = std::vector<std::string>{};
    translate_pending(notifications);
    auto changed = std::vector<std::string>{};
    for (const auto& [uri, file] : documents_) {
        for (auto& other : server_.check_document(uri)) {
            if (std::ranges::find(changed, other) == changed.end()) changed.push_back(std::move(other));
        }
    }
    for (const auto& uri : changed) publish(uri, notifications, false);
    return notifications;
}

auto session::has_idle_work() const -> bool {
    return std::ranges::any_of(documents_, [&](const auto& value) {
        return server_.recheck_pending(value.first) || server_.prepare_pending(value.first);
    });
}

auto session::idle(const std::function<bool()>& stop) -> std::vector<std::string> {
    auto notifications = check();
    // The preambles build on threads of their own, while a document is checked whole.
    for (const auto& [uri, file] : documents_) server_.prepare_document(uri);
    for (const auto& [uri, file] : documents_) {
        if (!server_.recheck_pending(uri)) continue;
        for (const auto& changed : server_.recheck_document(uri, stop)) publish(changed, notifications, false);
        break;
    }
    return notifications;
}

auto session::finish_preparing() -> void {
    for (const auto& [uri, file] : documents_) server_.finish_preparing(uri);
}

auto session::position_in(const std::string& uri, const json::value& params) const
    -> std::optional<source_position> {
    const auto& position = member(params, "position");
    const auto line = unsigned_member(position, "line");
    const auto character = unsigned_member(position, "character");
    const auto found = documents_.find(uri);
    if (found == documents_.end() || line >= found->second.lines.size()) return std::nullopt;
    const auto& file = found->second;
    // A character past the line's end is its end.
    const auto skipped = line == 0 && file.byte_order_mark && character > 0 ? 1 : 0;
    const auto column = byte_column(file.lines[line], static_cast<std::uint32_t>(
        std::min<std::uint64_t>(character - skipped, std::numeric_limits<std::uint32_t>::max())));
    return source_position{static_cast<std::uint32_t>(line + 1), column};
}

auto session::reopen(const std::string& uri, std::vector<std::string>& notifications) -> void {
    if (auto text = server_.document_text(uri)) {
        auto& file = documents_[uri];
        file = read_document(text->second);
        file.version = text->first;
        translate(uri, text->first, std::move(text->second), notifications);
    }
}

auto session::dispatch(const std::string& method, const json::value& params,
                       std::vector<std::string>& notifications) -> json::value {
    if (method != "textDocument/didOpen" && method != "textDocument/didChange") {
        for (auto& checked : check()) notifications.push_back(std::move(checked));
    }
    if (method == "initialize") {
        // `initializationOptions: {flags: ["-checked-arithmetic", ...]}` gives the
        // command line's flags that set what a translation is checked as or
        // against; a relative include directory or borrow rules path is in the
        // first workspace folder, else in `rootUri`, else in the working directory.
        const auto* settings = params.find("initializationOptions");
        auto arguments = std::vector<std::string>{};
        if (const auto* flags = settings != nullptr ? settings->find("flags") : nullptr) {
            if (!flags->is_array()) throw invalid_params{};
            for (const auto& flag : flags->as_array()) {
                if (!flag.is_string()) throw invalid_params{};
                arguments.push_back(flag.as_string());
            }
        }
        auto parsed = parse_command_line(arguments);
        if (!parsed.error.empty()) throw invalid_params{"Invalid params: " + parsed.error};
        if (!parsed.driver_flags.empty()) {
            throw invalid_params{"Invalid params: the language server does not take " +
                                 parsed.driver_flags.front() + ", which sets no check"};
        }
        if (!parsed.files.empty()) {
            throw invalid_params{"Invalid params: '" + parsed.files.front() + "' is not a flag"};
        }
        auto root_path = std::filesystem::path{};
        const auto* folders = params.find("workspaceFolders");
        const auto* root = params.find("rootUri");
        if (folders != nullptr && folders->is_array() && !folders->as_array().empty()) {
            const auto* folder = folders->as_array().front().find("uri");
            if (folder != nullptr && folder->is_string()) root_path = uri_path(folder->as_string());
        }
        else if (root != nullptr && root->is_string()) {
            root_path = uri_path(root->as_string());
        }
        auto& options = parsed.translation;
        for (auto* paths : {&options.include_directories, &options.borrow_rules}) {
            for (auto& path : *paths) path = (root_path / path).string();
        }
        server_ = language_server{std::move(options)};
        if (!root_path.empty()) server_.set_workspace(root_path.string());
        initialized_ = true;
        const auto* capabilities = params.find("capabilities");
        const auto* workspace = capabilities != nullptr ? capabilities->find("workspace") : nullptr;
        const auto* watched = workspace != nullptr ? workspace->find("didChangeWatchedFiles")
                                                   : nullptr;
        const auto* dynamic = watched != nullptr ? watched->find("dynamicRegistration") : nullptr;
        watch_headers_ = dynamic != nullptr && dynamic->is_bool() && dynamic->as_bool();
        return json::object{
            {"capabilities", json::object{{"positionEncoding", "utf-16"},
                {"textDocumentSync", json::object{{"openClose", true}, {"change", 2}}},
                {"documentSymbolProvider", true}, {"definitionProvider", true},
                {"hoverProvider", true}, {"referencesProvider", true},
                {"renameProvider", json::object{{"prepareProvider", true}}},
                {"completionProvider", json::object{{"triggerCharacters", json::array{".", ":", "@"}}}},
                {"signatureHelpProvider", json::object{{"triggerCharacters", json::array{"(", ","}},
                                                       {"retriggerCharacters", json::array{")"}}}}}},
            {"serverInfo", json::object{{"name", "cppfrontier"}, {"version", CPPFRONTIER_VERSION}}}};
    }
    if (method == "shutdown") {
        shutdown_ = true;
        return {};
    }
    if (method == "exit") {
        exit_code_ = shutdown_ ? EXIT_SUCCESS : EXIT_FAILURE;
        return {};
    }
    // A client that registers watchers dynamically is asked to report changes
    // to `.h2` files, which open documents may include.
    if (method == "initialized") {
        if (watch_headers_) {
            notifications.push_back(json::serialize(json::object{{"jsonrpc", json_rpc_version},
                {"id", watch_registration_id}, {"method", "client/registerCapability"},
                {"params", json::object{{"registrations", json::array{json::object{
                    {"id", watch_registration_id},
                    {"method", "workspace/didChangeWatchedFiles"},
                    {"registerOptions", json::object{{"watchers", json::array{
                        json::object{{"globPattern", "**/*" + std::string{header_extension}}}}}}}}}}}}}));
        }
        return {};
    }
    // A header that changed on disk, and is not open, which would give its
    // text, changes the open documents that include it.
    if (method == "workspace/didChangeWatchedFiles") {
        const auto& changes = member(params, "changes");
        if (!changes.is_array()) throw invalid_params{};
        auto changed = std::set<std::string>{};
        for (const auto& change : changes.as_array()) {
            const auto& changed_uri = string_member(change, "uri");
            if (documents_.contains(changed_uri)) continue;
            for (const auto& dependent : server_.dependents(changed_uri)) changed.insert(dependent);
        }
        for (const auto& dependent : changed) reopen(dependent, notifications);
        return {};
    }
    constexpr std::string_view document_methods[] = {"textDocument/didOpen",
        "textDocument/didChange", "textDocument/didClose", "textDocument/documentSymbol",
        "textDocument/definition", "textDocument/hover", "textDocument/references",
        "textDocument/prepareRename", "textDocument/rename", "textDocument/completion",
        "textDocument/signatureHelp"};
    if (std::ranges::find(document_methods, method) == std::end(document_methods)) {
        throw unknown_method{};
    }
    const auto& text_document = member(params, "textDocument");
    const auto& uri = string_member(text_document, "uri");
    if (method == "textDocument/didOpen") {
        open(uri, unsigned_member(text_document, "version"), string_member(text_document, "text"));
        return {};
    }
    if (method == "textDocument/didChange") {
        const auto& changes = member(params, "contentChanges");
        if (!changes.is_array() || changes.as_array().empty()) throw invalid_params{};
        const auto version = unsigned_member(text_document, "version");
        // A change to a document that is not open, or older than its text, is ignored.
        const auto found = documents_.find(uri);
        if (found == documents_.end() || version <= found->second.version) return {};
        // Each change is of the text that those before it leave.
        const auto waiting = std::ranges::find(pending_, uri, &pending_document::first);
        auto text = waiting != pending_.end() ? waiting->second : server_.document_text(uri).value().second;
        for (const auto& change : changes.as_array()) apply_change(text, change);
        open(uri, version, std::move(text));
        return {};
    }
    if (method == "textDocument/didClose") {
        // The documents that include it read its file instead.
        const auto dependents = server_.dependents(uri);
        const auto headers = server_.close_document(uri);
        documents_.erase(uri);
        published_.erase(uri);
        notifications.push_back(notification(publish_diagnostics_method,
            json::object{{"uri", uri}, {"diagnostics", json::array{}}}));
        for (const auto& dependent : dependents) reopen(dependent, notifications);
        // Clang's diagnostics in the headers it included, which it no longer reports.
        for (const auto& header : headers) publish(header, notifications, false);
        return {};
    }
    const auto found = documents_.find(uri);
    if (method == "textDocument/documentSymbol") {
        auto symbols = json::array{};
        if (found == documents_.end()) return symbols;
        for (const auto& symbol : server_.symbols(uri).symbols) {
            symbols.push_back(json::object{{"name", symbol.name},
                {"kind", symbol_kind(symbol.kind)},
                {"location", json::object{{"uri", uri},
                    {"range", to_lsp(found->second, symbol.span)}}}});
        }
        return symbols;
    }
    const auto position = method == "textDocument/documentSymbol" ? std::nullopt : position_in(uri, params);
    if (!position) return {};
    const auto& file = found->second;
    if (method == "textDocument/definition") {
        const auto definition = server_.goto_definition(uri, file.version, *position);
        if (!definition.found) return {};
        const auto target = definition.uri.empty() ? uri : definition.uri;
        return json::object{{"uri", target}, {"range", to_lsp(lines_of(target, definition.path), definition.span)}};
    }
    if (method == "textDocument/hover") {
        const auto hover = server_.hover(uri, file.version, *position);
        if (!hover.found) return {};
        return json::object{
            {"contents", json::object{{"kind", "markdown"}, {"value", "```cpp2\n" + hover.text + "\n```"}}},
            {"range", to_lsp(file, hover.span)}};
    }
    if (method == "textDocument/completion") {
        // The code of each `completion_item::kind`.
        namespace code = completion_code;
        constexpr int kinds[] = {code::variable, code::field, code::function, code::method, code::class_name,
                                 code::type_parameter, code::module_name, code::keyword, code::function};
        auto items = json::array{};
        for (const auto& item : server_.completion(uri, file.version, *position)) {
            auto value = json::object{{"label", item.label}, {"kind", kinds[static_cast<std::size_t>(item.of)]},
                                      {"sortText", item.sort}};
            if (!item.detail.empty()) value.emplace_back("detail", item.detail);
            items.push_back(std::move(value));
        }
        return json::object{{"isIncomplete", false}, {"items", std::move(items)}};
    }
    if (method == "textDocument/signatureHelp") {
        const auto help = server_.signature_help(uri, file.version, *position);
        if (help.signatures.empty()) return {};
        auto signatures = json::array{};
        for (const auto& value : help.signatures) {
            const auto offsets = utf16_offsets(value.label);
            auto parameters = json::array{};
            for (const auto& [begin, end] : value.parameters) {
                parameters.push_back(json::object{{"label", json::array{offsets[begin], offsets[end]}}});
            }
            // The arguments of a pack are all its last parameter's.
            const auto active = value.variadic ? std::min(help.argument, value.parameters.size() - 1) : help.argument;
            signatures.push_back(json::object{{"label", value.label}, {"parameters", std::move(parameters)},
                                              {"activeParameter", active}});
        }
        return json::object{{"signatures", std::move(signatures)}, {"activeSignature", help.active},
                            {"activeParameter", help.argument}};
    }
    if (method == "textDocument/prepareRename" || method == "textDocument/rename") {
        const auto prepare = method == "textDocument/prepareRename";
        const auto renamed = prepare ? server_.prepare_rename(uri, file.version, *position)
                                     : server_.rename(uri, file.version, *position, string_member(params, "newName"));
        if (!renamed.error.empty()) throw request_failed{renamed.error};
        if (prepare) return json::object{{"range", to_lsp(file, renamed.span)}, {"placeholder", renamed.name}};
        auto changes = std::map<std::string, json::array>{};
        auto files = std::map<std::string, document>{};
        for (const auto& edit : renamed.edits) {
            auto at = files.find(edit.uri);
            if (at == files.end()) at = files.emplace(edit.uri, lines_of(edit.uri, edit.path)).first;
            changes[edit.uri].push_back(json::object{{"range", to_lsp(at->second, edit.span)},
                                                     {"newText", string_member(params, "newName")}});
        }
        if (!renamed.note.empty()) {
            notifications.push_back(notification("window/showMessage",
                json::object{{"type", information_message}, {"message", renamed.note}}));
        }
        auto result = json::object{};
        for (auto& [changed, edits] : changes) result.emplace_back(changed, std::move(edits));
        return json::object{{"changes", std::move(result)}};
    }
    const auto* context = params.find("context");
    const auto* declaration = context != nullptr ? context->find("includeDeclaration") : nullptr;
    auto locations = json::array{};
    auto files = std::map<std::string, document>{};
    for (const auto& location : server_.references(uri, file.version, *position,
                                                   declaration != nullptr && declaration->is_bool() &&
                                                       declaration->as_bool())) {
        auto at = files.find(location.uri);
        if (at == files.end()) at = files.emplace(location.uri, lines_of(location.uri, location.path)).first;
        locations.push_back(json::object{{"uri", location.uri}, {"range", to_lsp(at->second, location.span)}});
    }
    return locations;
}

auto session::handle(std::string_view message, bool more_input) -> std::vector<std::string> {
    auto replies = respond(message);
    if (!more_input) translate_pending(replies);
    return replies;
}

auto session::respond(std::string_view message) -> std::vector<std::string> {
    const auto parsed = json::parse(message);
    if (!parsed) return {error_response({}, parse_error, "Parse error")};
    // Batches are not supported.
    if (!parsed->is_object()) return {error_response({}, invalid_request, "Invalid request")};
    const auto* id = parsed->find("id");
    const auto* method = parsed->find("method");
    // Responses to server requests are ignored; the server sends none.
    if (method == nullptr && id != nullptr && parsed->find("jsonrpc") != nullptr &&
        (parsed->find("result") != nullptr || parsed->find("error") != nullptr)) {
        return {};
    }
    if (method == nullptr || !method->is_string() ||
        (id != nullptr && !id->is_number() && !id->is_string())) {
        return {error_response(id != nullptr ? *id : json::value{}, invalid_request, "Invalid request")};
    }
    const auto& name = method->as_string();
    const auto request = id != nullptr;
    if (!initialized_ && name != "initialize" && name != "exit") {
        if (!request) return {};
        return {error_response(*id, server_not_initialized, "Server not initialized")};
    }
    // `initialize` is sent once; another would discard the open documents.
    if (initialized_ && name == "initialize") {
        if (!request) return {};
        return {error_response(*id, invalid_request, "Invalid request: the server is already initialized")};
    }
    if (shutdown_ && name != "exit") {
        if (!request) return {};
        return {error_response(*id, invalid_request, "Invalid request: the server is shut down")};
    }
    const auto* params = parsed->find("params");
    const auto empty = json::value{};
    auto replies = std::vector<std::string>{};
    try {
        auto result = dispatch(name, params != nullptr ? *params : empty, replies);
        if (request) replies.push_back(response(*id, std::move(result)));
    }
    catch (const invalid_params& failure) {
        if (request) replies.push_back(error_response(*id, invalid_parameters, failure.message));
    }
    catch (const request_failed& failure) {
        if (request) replies.push_back(error_response(*id, request_refused, failure.message));
    }
    catch (const unknown_method&) {
        if (request) replies.push_back(error_response(*id, method_not_found, "Method not found: " + name));
    }
    return replies;
}

auto run(std::istream& input, std::ostream& output) -> int {
    auto server = session{};
    // Whether input arrives within a pause in typing; none will at its end.
    const auto input_arrives = [&input] {
        for (auto waited = std::chrono::milliseconds{0}; waited < typing_pause; waited += pause_poll_interval) {
            const auto available = input.rdbuf()->in_avail();
            if (available != 0) return available > 0;
            std::this_thread::sleep_for(pause_poll_interval);
        }
        return false;
    };
    // Whether input waits, asked at most once in an interval.
    const auto input_waits = [&input, asked = std::chrono::steady_clock::time_point{}]() mutable {
        const auto now = std::chrono::steady_clock::now();
        if (now - asked < check_poll_interval) return false;
        asked = now;
        return input.rdbuf()->in_avail() != 0;
    };
    while (const auto message = read_message(input)) {
        // Input that is waiting holds another message.
        const auto more_input = input.rdbuf()->in_avail() > 0;
        for (const auto& reply : server.handle(*message, more_input)) write_message(output, reply);
        if (server.exited()) break;
        if (more_input) continue;
        for (const auto& reply : server.check()) write_message(output, reply);
        while (server.has_idle_work() && !input_arrives()) {
            for (const auto& reply : server.idle(input_waits)) write_message(output, reply);
        }
    }
    return server.exit_code();
}

}
