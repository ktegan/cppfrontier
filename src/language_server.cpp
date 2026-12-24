#include <cppfrontier/language_server.hpp>
#include <cppfrontier/pipeline.hpp>
#include <cppfrontier/token.hpp>
#include <cppfrontier/translator.hpp>

#include <algorithm>
#include <cctype>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "clang/preamble.hpp"
#include "included_headers.hpp"
#include "lsp/check_result.hpp"
#include "lsp/completion.hpp"
#include "lsp/definitions.hpp"
#include "lsp/fact_entries.hpp"
#include "lsp/line_change.hpp"
#include "lsp/rename.hpp"
#include "lsp/source_words.hpp"
#include "unit_check.hpp"

namespace cppfrontier {

auto uri_path(std::string_view uri) -> std::string {
    constexpr auto scheme = std::string_view{"file://"};
    if (!uri.starts_with(scheme)) return {};
    uri.remove_prefix(scheme.size());
    // `file://host/path` names `/path`.
    uri.remove_prefix(std::min(uri.find('/'), uri.size()));
    const auto hex = [](char value) -> int {
        if (value >= '0' && value <= '9') return value - '0';
        if (value >= 'a' && value <= 'f') return value - 'a' + 10;
        if (value >= 'A' && value <= 'F') return value - 'A' + 10;
        return -1;
    };
    auto result = std::string{};
    for (auto index = std::size_t{0}; index < uri.size(); ++index) {
        if (uri[index] == '%' && index + 2 < uri.size() && hex(uri[index + 1]) >= 0 &&
            hex(uri[index + 2]) >= 0) {
            result += static_cast<char>(hex(uri[index + 1]) * 16 + hex(uri[index + 2]));
            index += 2;
        }
        else {
            result += uri[index];
        }
    }
    return result;
}

using namespace lsp;

namespace {

// A guard for a lowered header that each of its paths spells the same.
auto lowered_header_guard(const std::string& path) -> std::string {
    constexpr auto digits = std::string_view{"0123456789ABCDEF"};
    auto value = std::hash<std::string>{}(path);
    auto result = std::string{"CPPFRONTIER_LSP_"};
    for (auto index = 0; index < 16; ++index, value >>= 4) result += digits[value & 15];
    return result + "_CPP2";
}

}

struct language_server::state final {
    // The files that a translation looked for as headers, by canonical path,
    // each with its text, if there was one.
    using header_texts = std::map<std::string, std::optional<std::string>>;

    // A translation with the texts it was made from.
    struct translated_text final {
        std::string text;
        header_texts read;
        translation_result translated;
    };

    struct document final {
        std::uint64_t version = 0;
        std::string source;
        std::vector<std::string> lines;
        // The path of a `file:` URI's document, as `canonical_path` gives it.
        std::string path;
        header_texts read;
        translation_result translation;
        document_symbols symbols;
        definitions bound;
        // The lowered `.h2` headers the translation includes, which Clang
        // reads in place of their `.h` files, and their canonical paths.
        std::vector<lowered_file> lowered_headers;
        std::vector<clang_file> files;
        std::vector<std::string> header_paths;
        // The headers, by canonical path, that the last whole check lowered
        // with the decisions of a round, which a check of some bodies starts from.
        std::map<std::string, translated_text> decided_headers;
        // Whether the translation, and those of its headers, have no errors.
        bool checkable = false;
        // Whether the translation is not checked yet, and whether its last
        // check parsed only the bodies it changed.
        bool unchecked = false;
        bool partial = false;
        // The pending check: how the text changed since the last check, and
        // the declarations whose bodies it parses, unless `whole`.
        line_change change;
        line_extents touched;
        bool whole = true;
        // What the last check found, for the text it checked.
        std::optional<check_result> checked;
        // The translation of that text, while the document's is of another.
        std::optional<translation_result> checked_translation;
        // Clang's diagnostics and facts on the current text: the last
        // check's, outside what changed since.
        std::vector<diagnostic> clang_diagnostics;
        std::vector<fact_entry> facts;
        std::unique_ptr<document_checker> checker;
    };
    translation_options options;
    // The workspace folder, where the files that may include a header are.
    std::string workspace;
    std::unique_ptr<clang_session> session;
    std::map<std::string, document> documents;
    std::map<std::string, translated_text> headers;

    // The URI of the open document at `path`, else its `file:` URI.
    auto uri_of(const std::string& path) const -> std::string {
        const auto open = std::ranges::find(documents, path,
            [](const auto& value) -> const std::string& { return value.second.path; });
        return open != documents.end() ? open->first : file_uri(path);
    }

    // The text of the header at canonical `path`: an open document's, else the file's.
    auto header_text(const std::string& path) const -> std::optional<std::string> {
        for (const auto& [uri, open] : documents) {
            if (open.path == path) return open.source;
        }
        auto error = std::error_code{};
        if (!std::filesystem::is_regular_file(path, error)) return std::nullopt;
        auto input = std::ifstream{path, std::ios::binary};
        if (!input) return std::nullopt;
        auto text = std::ostringstream{};
        text << input.rdbuf();
        return text.str();
    }

    [[nodiscard]] auto header_reader() const -> lsp::header_reader {
        return [this](const std::string& path) { return header_text(path); };
    }

    // What renaming the name at `position` of `uri` renames, or why it cannot be renamed; to `new_name`, when given.
    auto rename_at(const std::string& uri, std::uint64_t version, source_position position,
                   std::optional<std::string_view> new_name) const -> rename_response {
        const auto open = documents.find(uri);
        if (open == documents.end() || open->second.version != version) {
            return {.error = "The document is not open at this version", .span = {}, .name = {}, .edits = {}, .note = {}};
        }
        const auto files = searched_files();
        return lsp::rename({.files = files, .here = *std::ranges::find(files, uri, &searched_file::uri),
                            .position = position, .new_name = new_name, .workspace = workspace,
                            .header_text = header_reader()});
    }

    // What completion at `position` of `uri` reads, when it is open at `version`.
    auto completion_at(const std::string& uri, std::uint64_t version, source_position position) const
        -> std::optional<completion_request> {
        const auto found = documents.find(uri);
        if (found == documents.end() || found->second.version != version) return std::nullopt;
        const auto& open = found->second;
        const auto* checked = open.checked ? &*open.checked : nullptr;
        const auto* translation = checked != nullptr && checked->lines == open.lines && open.checkable
            ? &open.translation : open.checked_translation ? &*open.checked_translation : nullptr;
        return completion_request{open.source, open.lines, options.experiments, position, checked, translation};
    }

    // The files rename searches: the open documents, then the lowered
    // headers they include that are not open, with the facts of the first
    // current check of an including document that parsed every body.
    auto searched_files() const -> std::vector<searched_file> {
        auto result = std::vector<searched_file>{};
        const auto categories = [&](const std::string& text) {
            return source_text::from_bytes(text, options.experiments).lines();
        };
        for (const auto& [uri, open] : documents) {
            const auto current = open.checkable && !open.unchecked;
            result.push_back({.uri = uri, .open = true, .path = open.path, .lines = open.lines, .translation = &open.translation,
                              .facts = current ? &open.facts : nullptr,
                              .unbound = open.checkable ? "is not checked yet" : "has errors",
                              .bound = open.bound, .categories = categories(open.source)});
        }
        for (const auto& [uri, open] : documents) {
            if (!open.checkable || open.unchecked || !open.checked) continue;
            for (const auto& path : open.header_paths) {
                const auto known = std::ranges::find(result, path, &searched_file::path);
                const auto facts = open.checked->header_facts.find(path);
                const auto* found = facts != open.checked->header_facts.end() ? &facts->second : nullptr;
                if (known != result.end()) {
                    if (known->facts == nullptr && found != nullptr && !documents.contains(known->uri)) {
                        known->facts = found;
                    }
                    continue;
                }
                const auto& header = headers.at(path);
                auto bound = definitions{};
                try {
                    bound = bound_definitions(header.translated, header.text);
                }
                catch (...) {
                    bound.clear();
                }
                result.push_back({.uri = uri_of(path), .path = path, .lines = header_lines_of(header.text),
                                  .translation = &header.translated, .facts = found,
                                  .unbound = "is not checked whole yet", .bound = std::move(bound),
                                  .categories = categories(header.text)});
            }
        }
        return result;
    }

    // The translation of `text`, that of the document at canonical `path`, or
    // of a header there for Clang, as lowered with `decided`. A header that it
    // includes is read from its document when it is open.
    auto translation_of(std::string text, const std::string& path, bool as_header, decisions decided) const
        -> translated_text {
        const auto input = translation_input{.source = text, .path = path,
                                             .header_guard = as_header ? lowered_header_guard(path) : std::string{},
                                             .decided = std::move(decided)};
        auto lowering = options;
        auto read = header_texts{};
        lowering.read_file = [&](const std::string& header) {
            const auto key = canonical_path(header);
            const auto [found, added] = read.try_emplace(key);
            if (added) found->second = key == path ? text : header_text(key);
            return found->second;
        };
        auto translated = translate_or_report(input, lowering);
        translated.options.read_file = nullptr;
        return {std::move(text), std::move(read), std::move(translated)};
    }

    // Whether `value` was translated from `text` and the headers as they are.
    auto is_current(const translated_text& value, const std::string& text) const -> bool {
        return value.text == text && std::ranges::all_of(value.read, [&](const auto& header) {
            return header.second == header_text(header.first);
        });
    }

    // The translation of the header at canonical `path` that a check of `value` starts from.
    auto header_of(const document& value, const std::string& path) const -> const translation_result& {
        const auto& cached = headers.at(path);
        const auto decided = value.decided_headers.find(path);
        return decided != value.decided_headers.end() && decided->second.text == cached.text &&
                decided->second.read == cached.read
            ? decided->second.translated : cached.translated;
    }

    // Translates the headers `value` includes for Clang, as the command line does.
    auto lower_headers(document& value) -> bool {
        value.lowered_headers.clear();
        value.files.clear();
        value.header_paths.clear();
        for (const auto& included : value.translation.headers) {
            const auto path = canonical_path(included);
            auto text = header_text(path);
            if (!text) return false;
            auto& cached = headers[path];
            if (cached.translated.lowered.main.text.empty() || !is_current(cached, *text)) {
                cached = translation_of(std::move(*text), path, true, {});
            }
            if (cached.translated.has_errors()) return false;
            const auto& translated = header_of(value, path);
            const auto absolute = std::filesystem::absolute(included).string();
            const auto file_index = static_cast<std::uint32_t>(value.lowered_headers.size() + 1);
            const auto& file = value.lowered_headers.emplace_back(as_unit_file(
                translated.lowered.main, absolute.substr(0, absolute.size() - 1), file_index));
            value.files.push_back({file.path, translated.cpp1});
            value.header_paths.push_back(path);
        }
        return true;
    }

    // Diagnostics Clang reported with no place in the translation.
    static auto placed(const clang_diagnostic& value, const std::string& path) -> diagnostic {
        const auto error = value.severity >= clang_severity::error;
        auto result = diagnostic{.code = error ? "compiler-error" : "compiler-warning",
                                 .severity = error ? diagnostic_severity::error : diagnostic_severity::warning,
                                 .message = value.message};
        if (!value.file.empty() && value.line > 0 && canonical_path(value.file) == path) {
            result.span.begin = result.span.end = {value.line, std::max<std::uint32_t>(value.column, 1)};
        }
        else if (!value.file.empty()) {
            result.message = value.file + ":" + std::to_string(value.line) + ":" + std::to_string(value.column) +
                             ": " + result.message;
        }
        return result;
    }

    static auto lowered_unit_of(const document& value) -> lowered_unit {
        const auto& lowered = value.translation.lowered;
        return {.main = lowered.main, .headers = value.lowered_headers, .runtime_headers = lowered.runtime_headers,
                .rules = lowered.rules};
    }

    // The translation of `dir/x.cpp2` is `dir/x.cpp`, which includes the headers beside it.
    static auto main_path(const document& value) -> std::string {
        return value.path.ends_with('2') ? value.path.substr(0, value.path.size() - 1)
            : value.path.empty()         ? (std::filesystem::current_path() / "untitled.cpp").string()
                                         : value.path + ".cpp";
    }

    // Checks `value` with Clang: every body when `whole`, else those of the
    // declarations its pending change touched, until `stop`. Returns the
    // URIs whose diagnostics it may change.
    auto check(const std::string& uri, document& value, bool whole, const std::function<bool()>& stop = {})
        -> std::vector<std::string> {
        if (!session) session = std::make_unique<clang_session>(session_options_of(options));
        if (!value.checker) value.checker = std::make_unique<document_checker>(*session);
        auto result = check_result{.lines = value.lines};
        // The document's translation and its headers', each as lowered with
        // the decisions of the current round.
        auto translations = std::vector<const translation_result*>{&value.translation};
        for (const auto& path : value.header_paths) translations.push_back(&header_of(value, path));
        auto unit = lowered_unit_of(value);
        auto files = value.files;
        auto redone = std::map<std::uint32_t, translated_text>{};
        const auto lower = [&](const decisions& decided) {
            for (std::uint32_t file = 0; file < translations.size(); ++file) {
                auto own = decided.of_file(file);
                if (own == translations[file]->decided) continue;
                const auto path = file == 0 ? value.path : value.header_paths[file - 1];
                if (own.empty()) translations[file] = file == 0 ? &value.translation : &headers.at(path).translated;
                else {
                    redone[file] = translation_of(file == 0 ? value.source : headers.at(path).text, path, file != 0,
                                                  std::move(own));
                    translations[file] = &redone[file].translated;
                }
                const auto& again = *translations[file];
                if (file == 0) unit.main = again.lowered.main;
                else {
                    unit.headers[file - 1] = as_unit_file(again.lowered.main, unit.headers[file - 1].path, file);
                    files[file - 1].text = again.cpp1;
                }
            }
        };
        auto typed = std::vector<std::vector<diagnostic>>(translations.size());
        // The typed checks of the document, and of its headers when every
        // body is parsed.
        const auto analyze = [&](const clang_facts& known) {
            // A check of some bodies keeps the headers' facts of the last whole check.
            auto header_lines = std::vector<std::vector<std::string>>{};
            if (whole) {
                for (const auto& path : value.header_paths) {
                    header_lines.push_back(header_lines_of(headers.at(path).text));
                }
            }
            auto lines = std::vector<const std::vector<std::string>*>{&value.lines};
            for (const auto& header : header_lines) lines.push_back(&header);
            auto [entries, classes] = read_facts(known, std::move(lines), value.path, value.header_paths);
            result.facts = std::move(entries.front());
            // A class that Cpp2 code does not declare keeps the last check's members.
            const auto* previous = value.checked ? &value.checked->members : nullptr;
            for (const auto& [key, found] : classes) {
                const auto& [type, foreign] = found;
                if (foreign && previous != nullptr && previous->contains(key)) result.members.emplace(key, previous->at(key));
                else result.members.emplace(key, std::make_shared<const member_list>(known.members(type)));
            }
            for (std::size_t file = 1; file < entries.size(); ++file) {
                result.header_facts[value.header_paths[file - 1]] = std::move(entries[file]);
            }
            typed = run_typed_checks(known, translations, whole ? translations.size() : 1);
        };
        const auto main = main_path(value);
        // No body at all is { 0, 0 }.
        auto bodies = whole ? line_extents{} : value.touched;
        if (!whole && bodies.empty()) bodies.emplace_back(0, 0);
        // A whole check decides afresh, as the command line does.
        auto first = decisions{};
        for (std::uint32_t file = 1; !whole && file < translations.size(); ++file) {
            first.add_file(file, *translations[file]->decided);
        }
        auto checked = decision_rounds(std::move(first), [&](const decisions& decided) {
            lower(decided);
            return value.checker->check(unit, main, files,
                                        {.bodies = bodies, .analyze = analyze, .decided = &decided, .stop = stop});
        });
        if (!checked) return {};
        auto& compiled = checked->compiled;
        result.diagnostics = with_typed(std::move(compiled.diagnostics), typed.front(), translations.front()->program);
        for (const auto& other : compiled.elsewhere) result.diagnostics.push_back(placed(other, value.path));
        std::stable_sort(result.diagnostics.begin(), result.diagnostics.end(), compare_by_source);
        compiled.headers.resize(value.header_paths.size());
        for (auto index = std::size_t{0}; index < value.header_paths.size(); ++index) {
            auto list = with_typed(std::move(compiled.headers[index]), typed[index + 1], translations[index + 1]->program);
            if (!list.empty()) result.headers[value.header_paths[index]] = std::move(list);
        }
        if (whole && !checked->decided.at_bound()) {
            value.decided_headers.clear();
            for (auto& [file, translated] : redone) {
                if (file == 0) continue;
                value.decided_headers[value.header_paths[file - 1]] = std::move(translated);
            }
            value.lowered_headers = std::move(unit.headers);
            value.files = std::move(files);
        }
        result.files = value.files;
        if (!whole && value.checked) result = merged(*value.checked, value.change, bodies, std::move(result));
        auto changed = std::vector<std::string>{uri};
        const auto add_headers = [&](const check_result& checked) {
            for (const auto& [path, list] : checked.headers) {
                if (auto header = uri_of(path); std::ranges::find(changed, header) == changed.end()) {
                    changed.push_back(std::move(header));
                }
            }
        };
        if (value.checked) add_headers(*value.checked);
        add_headers(result);
        value.clang_diagnostics = result.diagnostics;
        value.facts = result.facts;
        value.checked = std::move(result);
        value.checked_translation.reset();
        value.unchecked = false;
        value.partial = !whole;
        return changed;
    }
};

language_server::language_server() : language_server(translation_options{}) {}

language_server::language_server(translation_options options) : state_{std::make_unique<state>()} {
    state_->options = std::move(options);
}

language_server::language_server(language_server&&) noexcept = default;
auto language_server::operator=(language_server&&) noexcept -> language_server& = default;
language_server::~language_server() = default;

auto language_server::open_document(const document_request& request) -> document_symbols {
    auto symbols = translate_document(request);
    check_document(request.uri);
    recheck_document(request.uri);
    return symbols;
}

auto language_server::translate_document(const document_request& request) -> document_symbols {
    auto& documents = state_->documents;
    const auto written_path = uri_path(request.uri);
    const auto path = written_path.empty() ? std::string{} : canonical_path(written_path);
    auto [source, read, translated] = state_->translation_of(request.source, path, false, {});
    auto& document = documents[request.uri];
    if (document.checkable && document.checked && document.checked->lines == document.lines) {
        document.checked_translation = std::move(document.translation);
    }
    document.version = request.version;
    document.source = std::move(source);
    document.lines = split_lines(document.source);
    document.path = path;
    document.read = std::move(read);
    document.translation = std::move(translated);
    document.symbols = document_symbols{.version = request.version, .symbols = {}};
    // The names the source declares: not block scopes, function expressions,
    // or what a metafunction or the translator generates.
    for (const auto& value : document.translation.program.symbols) {
        if (value.id != invalid_symbol && !value.generated && !value.included &&
            !value.name.empty() &&
            !value.name.starts_with(generated_name_prefix)) {
            document.symbols.symbols.push_back({value.name, value.id, value.kind, value.span});
        }
    }
    // In source order, which a function expression's parameters, declared
    // after the declarations that enclose it, would not follow.
    std::ranges::stable_sort(document.symbols.symbols, {}, [](const auto& value) {
        return std::pair{value.span.begin.line, value.span.begin.column};
    });
    try {
        document.bound = bound_definitions(document.translation, request.source);
    }
    catch (...) {
        document.bound.clear();
    }
    document.checkable = !document.translation.has_errors() && state_->lower_headers(document);
    document.clang_diagnostics.clear();
    document.facts.clear();
    document.unchecked = document.checkable;
    if (!document.checkable) return document.symbols;
    // Clang's results that the change leaves in place stand until the check.
    const auto& checked = document.checked;
    const auto same_files = checked && std::ranges::equal(checked->files, document.files,
        [](const clang_file& a, const clang_file& b) { return a.path == b.path && a.text == b.text; });
    document.change = checked ? changed_lines(checked->lines, document.lines) : line_change{};
    // A large edit is checked whole, as other declarations refer into it.
    document.whole = !same_files || document.change.large;
    document.touched.clear();
    if (checked) {
        auto edited = line_extents{};
        if (!document.whole) {
            const auto& translation = document.translation;
            for (const auto& hunk : document.change.hunks) add_touched(translation.lowered.main, hunk, edited);
            const auto dependents = dependent_declarations(*checked, document.change, translation, edited);
            document.touched = edited;
            document.touched.insert(document.touched.end(), dependents.begin(), dependents.end());
            // After an edit of a declaration, which mostly leaves the
            // declarations' preamble out of date, a check of the bodies of more
            // than a quarter of the lines takes more than half as long as a
            // whole check, which is then made instead.
            const auto covered = std::ranges::count_if(std::views::iota(std::size_t{1}, document.lines.size() + 1),
                [&](std::size_t line) { return within(document.touched, static_cast<std::uint32_t>(line)); });
            if (!dependents.empty() && static_cast<std::size_t>(covered) * 4 > document.lines.size()) {
                document.whole = true;
                document.touched.clear();
            }
        }
        // The declarations that depend on the edit keep their results until the check.
        auto carried = merged(*checked, document.change, edited, {});
        document.clang_diagnostics = std::move(carried.diagnostics);
        document.facts = std::move(carried.facts);
    }
    // The same text with the same headers needs no check.
    if (!document.whole && document.change.hunks.empty()) {
        document.unchecked = false;
        document.clang_diagnostics = checked->diagnostics;
        document.facts = checked->facts;
    }
    return document.symbols;
}

auto language_server::check_document(const std::string& uri) -> std::vector<std::string> {
    const auto found = state_->documents.find(uri);
    if (found == state_->documents.end() || !found->second.unchecked) return {};
    return state_->check(uri, found->second, found->second.whole);
}

auto language_server::check_pending(const std::string& uri) const -> bool {
    const auto found = state_->documents.find(uri);
    return found != state_->documents.end() && found->second.unchecked;
}

auto language_server::recheck_document(const std::string& uri, const std::function<bool()>& stop)
    -> std::vector<std::string> {
    if (!recheck_pending(uri)) return {};
    return state_->check(uri, state_->documents.at(uri), true, stop);
}

auto language_server::prepare_document(const std::string& uri, std::function<void()> before) -> void {
    if (!prepare_pending(uri)) return;
    auto& value = state_->documents.at(uri);
    value.checker->prepare(state::lowered_unit_of(value), state::main_path(value), value.files, std::move(before));
}

auto language_server::preparing(const std::string& uri) const -> bool {
    const auto found = state_->documents.find(uri);
    return found != state_->documents.end() && found->second.checker && found->second.checker->preparing();
}

auto language_server::last_preamble(const std::string& uri) const -> check_preamble {
    const auto found = state_->documents.find(uri);
    return found != state_->documents.end() && found->second.checker ? found->second.checker->last_preamble()
                                                                      : check_preamble::none;
}

auto language_server::finish_preparing(const std::string& uri) -> void {
    const auto found = state_->documents.find(uri);
    if (found != state_->documents.end() && found->second.checker) found->second.checker->finish_preparing();
}

auto language_server::prepare_pending(const std::string& uri) const -> bool {
    const auto found = state_->documents.find(uri);
    return found != state_->documents.end() && found->second.checkable && !found->second.unchecked &&
           found->second.checker && found->second.checker->prepare_pending();
}

auto language_server::recheck_pending(const std::string& uri) const -> bool {
    const auto found = state_->documents.find(uri);
    return found != state_->documents.end() && found->second.checkable && !found->second.unchecked &&
           found->second.partial;
}

auto language_server::dependents(const std::string& uri) const -> std::vector<std::string> {
    auto result = std::vector<std::string>{};
    const auto& documents = state_->documents;
    const auto found = documents.find(uri);
    const auto file = uri_path(uri);
    const auto path = found != documents.end() ? found->second.path
        : file.empty() ? std::string{} : canonical_path(file);
    if (path.empty()) return result;
    for (const auto& [other, open] : documents) {
        if (other != uri && open.read.contains(path)) {
            result.push_back(other);
        }
    }
    return result;
}

auto language_server::document_text(const std::string& uri) const
    -> std::optional<std::pair<std::uint64_t, std::string>> {
    const auto found = state_->documents.find(uri);
    if (found == state_->documents.end()) return std::nullopt;
    return std::pair{found->second.version, found->second.source};
}

auto language_server::close_document(const std::string& uri) -> std::vector<std::string> {
    auto result = std::vector<std::string>{};
    const auto found = state_->documents.find(uri);
    if (found == state_->documents.end()) return result;
    auto paths = std::vector<std::string>{};
    if (found->second.checked) {
        for (const auto& [path, list] : found->second.checked->headers) paths.push_back(path);
    }
    state_->documents.erase(found);
    for (const auto& path : paths) result.push_back(state_->uri_of(path));
    return result;
}

auto language_server::symbols(const std::string& uri) const -> const document_symbols& {
    static const auto empty = document_symbols{};
    const auto found = state_->documents.find(uri);
    return found != state_->documents.end() ? found->second.symbols : empty;
}

auto language_server::diagnostics(const std::string& uri, std::uint64_t version) const
    -> std::vector<diagnostic> {
    auto result = std::vector<diagnostic>{};
    const auto found = state_->documents.find(uri);
    auto path = std::string{};
    if (found != state_->documents.end()) {
        if (found->second.version != version) return {};
        result = found->second.translation.diagnostics;
        result.insert(result.end(), found->second.clang_diagnostics.begin(), found->second.clang_diagnostics.end());
        path = found->second.path;
    }
    else if (const auto file = uri_path(uri); !file.empty()) {
        path = canonical_path(file);
    }
    // What Clang reported in it as a header of the open documents.
    if (!path.empty()) {
        for (const auto& [other, open] : state_->documents) {
            if (other == uri || !open.checked) continue;
            const auto header = open.checked->headers.find(path);
            if (header == open.checked->headers.end()) continue;
            for (const auto& value : header->second) {
                const auto same = [&](const diagnostic& known) {
                    return known.span == value.span && known.code == value.code && known.message == value.message;
                };
                if (std::ranges::none_of(result, same)) result.push_back(value);
            }
        }
    }
    std::stable_sort(result.begin(), result.end(), compare_by_source);
    return result;
}

auto language_server::goto_definition(const std::string& uri, std::uint64_t version,
                                      source_position position) const -> definition_response {
    const auto found = state_->documents.find(uri);
    if (found == state_->documents.end() || found->second.version != version) return {};
    const auto& document = found->second;
    auto definition = lsp::definition(document.lines, document.translation.program, document.bound,
                                      document.facts, position, state_->header_reader());
    // A definition in another file is in the first open document at its path, if one is.
    if (!definition.path.empty()) definition.uri = state_->uri_of(definition.path);
    return definition;
}

auto language_server::hover(const std::string& uri, std::uint64_t version, source_position position) const
    -> hover_response {
    const auto found = state_->documents.find(uri);
    if (found == state_->documents.end() || found->second.version != version) return {};
    const auto& facts = found->second.facts;
    const auto* entry = entry_at(facts, position);
    if (entry == nullptr) return {};
    // A function's name says what its call does.
    if (!entry->call && entry->target) {
        const auto call = std::ranges::find_if(facts, [&](const fact_entry& other) {
            return other.call && other.target && other.span.begin <= entry->span.begin &&
                   entry->span.end <= other.span.end && other.name == entry->name &&
                   target_key(*other.target, {}) == target_key(*entry->target, {});
        });
        if (call != facts.end()) return {true, entry->span, call->hover};
    }
    return {true, entry->span, entry->hover};
}

auto language_server::references(const std::string& uri, std::uint64_t version, source_position position,
                                 bool declaration) const -> std::vector<location_response> {
    auto result = std::vector<location_response>{};
    const auto found = state_->documents.find(uri);
    if (found == state_->documents.end() || found->second.version != version) return result;
    const auto* entry = entry_at(found->second.facts, position);
    if (entry == nullptr || !entry->target) return result;
    const auto self = [](const std::string& other, const state::document& open) {
        return open.path.empty() ? other : open.path;
    };
    const auto wanted = target_key(*entry->target, self(uri, found->second));
    for (const auto& [other, open] : state_->documents) {
        for (const auto& value : open.facts) {
            if (!value.target || (value.declares && !declaration) ||
                target_key(*value.target, self(other, open)) != wanted) {
                continue;
            }
            const auto same = [&](const location_response& known) {
                return known.uri == other && known.span == value.name;
            };
            if (std::ranges::none_of(result, same)) result.push_back({other, {}, value.name});
        }
    }
    if (declaration) {
        const auto definition = entry->declares ? definition_response{} : goto_definition(uri, version, position);
        if (definition.found) {
            const auto at = definition.uri.empty() ? uri : definition.uri;
            const auto overlaps = std::ranges::any_of(result, [&](const location_response& known) {
                return known.uri == at && known.span.begin <= definition.span.begin &&
                       definition.span.begin <= known.span.end;
            });
            if (!overlaps) result.push_back({at, definition.path, definition.span});
        }
    }
    std::ranges::sort(result, {}, [](const location_response& value) {
        return std::tuple{value.uri, value.span.begin, value.span.end};
    });
    return result;
}

auto language_server::prepare_rename(const std::string& uri, std::uint64_t version, source_position position) const
    -> rename_response {
    return state_->rename_at(uri, version, position, std::nullopt);
}

auto language_server::rename(const std::string& uri, std::uint64_t version, source_position position,
                             std::string_view new_name) const -> rename_response {
    return state_->rename_at(uri, version, position, new_name);
}

auto language_server::completion(const std::string& uri, std::uint64_t version, source_position position) const
    -> std::vector<completion_item> {
    const auto request = state_->completion_at(uri, version, position);
    return request ? complete(*request) : std::vector<completion_item>{};
}

auto language_server::signature_help(const std::string& uri, std::uint64_t version, source_position position) const
    -> signature_response {
    const auto request = state_->completion_at(uri, version, position);
    return request ? signatures(*request) : signature_response{};
}

auto language_server::set_workspace(std::string path) -> void {
    state_->workspace = std::move(path);
}

auto language_server::memory(const std::string& uri) const -> std::size_t {
    const auto found = state_->documents.find(uri);
    if (found == state_->documents.end()) return 0;
    const auto& document = found->second;
    auto bytes = document.checker ? document.checker->preamble_size() : std::size_t{0};
    const auto diagnostics = [](const std::vector<diagnostic>& values) {
        auto total = std::size_t{0};
        for (const auto& value : values) {
            total += sizeof(value) + value.code.size() + value.message.size();
            for (const auto& note : value.notes) total += sizeof(note) + note.message.size();
        }
        return total;
    };
    const auto facts = [](const std::vector<fact_entry>& values) {
        auto total = std::size_t{0};
        for (const auto& value : values) {
            total += sizeof(value) + value.hover.size();
            if (value.target) total += value.target->path.size() + value.target->name.size();
        }
        return total;
    };
    bytes += facts(document.facts) + diagnostics(document.clang_diagnostics);
    if (document.checked) {
        bytes += facts(document.checked->facts) + diagnostics(document.checked->diagnostics);
        for (const auto& line : document.checked->lines) bytes += sizeof(line) + line.size();
        for (const auto& [path, values] : document.checked->headers) bytes += diagnostics(values);
        for (const auto& [path, values] : document.checked->header_facts) bytes += facts(values);
        for (const auto& [key, members] : document.checked->members) {
            bytes += key.size();
            for (const auto& member : *members) bytes += sizeof(member) + member.name.size() + member.detail.size();
        }
    }
    // The lowered text a later check reads.
    const auto& lowered = document.translation.lowered.main;
    bytes += lowered.text.size() + lowered.map.size() * sizeof(lowered_range) +
             lowered.lines.size() * sizeof(line_mark);
    for (const auto& header : document.lowered_headers) {
        bytes += header.text.size() + header.map.size() * sizeof(lowered_range);
    }
    return bytes;
}
}
