#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <cppfrontier/ir.hpp>
#include <cppfrontier/options.hpp>

namespace cppfrontier {

struct document_symbol final {
    std::string name;
    symbol_id id = invalid_symbol;
    declaration_kind kind = declaration_kind::object;
    source_span span;
};

struct document_symbols final {
    std::uint64_t version = 0;
    std::vector<document_symbol> symbols;
};

struct definition_response final {
    bool found = false;
    source_span span;
    // A definition in an included header: the header's canonical path, and
    // its URI, that of the open document at that path or else a `file:` URI.
    std::string path;
    std::string uri;
};

struct hover_response final {
    bool found = false;
    // The name or call the text is about.
    source_span span;
    // Cpp2 text: what the name declares or refers to, with its type, or the
    // function a call calls; then the type in each instantiation that differs.
    std::string text;
};

// A place in an open document or in a file.
struct location_response final {
    std::string uri;
    // The file's canonical path, for one that is not open.
    std::string path;
    source_span span;
};

// What a rename renames, or why it cannot.
struct rename_response final {
    // Why the name cannot be renamed; empty when it can.
    std::string error;
    // The name at the position, and its text.
    source_span span;
    std::string name;
    // Each name to replace.
    std::vector<location_response> edits;
    // What the user should know of a rename, as that it renames one overload.
    std::string note;
};

// A name that completion offers.
struct completion_item final {
    enum class kind : std::uint8_t {
        variable, field, function, method, type, type_parameter, namespace_name, keyword, metafunction
    };
    std::string label;
    kind of = kind::variable;
    // Its type, or a function's signature, in Cpp2.
    std::string detail;
    // Orders the items: members before UFCS functions, inner names before outer.
    std::string sort;
};

// A function that a call may name.
struct signature final {
    // `name: (in x: int, copy y: T) -> int`.
    std::string label;
    // The range [begin, end) in `label` of each parameter that an argument in
    // the call's parentheses gives: not the first of a UFCS call `x.f()`.
    std::vector<std::pair<std::size_t, std::size_t>> parameters;
    // Whether the last one is a pack.
    bool variadic = false;
};

struct signature_response final {
    std::vector<signature> signatures;
    // The first signature that takes the arguments written, else 0.
    std::size_t active = 0;
    // The argument the position is in.
    std::size_t argument = 0;
};

struct document_request final {
    std::string uri;
    std::uint64_t version = 0;
    std::string source;
};

// What a check of a document parsed after: nothing precompiled, the
// precompiled leading directives, or the declarations, as precompiled or
// precompiled with lines that an edit since moved.
enum class check_preamble : std::uint8_t { none, directives, declarations, moved_declarations };

// The path of a `file:` URI, percent-decoded, or empty for another URI.
[[nodiscard]] auto uri_path(std::string_view uri) -> std::string;

class language_server final {
public:
    language_server();
    // Documents are translated with `options`, such as its experiments and
    // include directories. A document whose URI is a `file:` URI is at its
    // path, and a header it includes that is open is read from its text.
    explicit language_server(translation_options options);
    language_server(language_server&&) noexcept;
    auto operator=(language_server&&) noexcept -> language_server&;
    ~language_server();

    // Translates a document and checks it with Clang.
    auto open_document(const document_request& request) -> document_symbols;
    // Translates a document. Until `check_document`, its diagnostics are the
    // translator's, with Clang's from its last check outside the
    // declarations that changed since.
    auto translate_document(const document_request& request) -> document_symbols;
    // Checks a translated document with Clang, which binds the facts that
    // hover, definitions and references read. After a check, only the
    // function bodies of the declarations that changed are parsed; the rest
    // keeps what the last check found, until `recheck_document`. Returns the
    // URIs whose diagnostics may have changed: the document's, and those of
    // the headers where Clang reported diagnostics.
    auto check_document(const std::string& uri) -> std::vector<std::string>;
    // Whether the latest translation of `uri` is not checked yet.
    [[nodiscard]] auto check_pending(const std::string& uri) const -> bool;
    // Checks every function body of a document whose last check parsed only
    // some, as `check_document` does. Once `stop` is true, which it asks
    // between top-level declarations, the check ends and changes nothing.
    auto recheck_document(const std::string& uri, const std::function<bool()>& stop = {})
        -> std::vector<std::string>;
    [[nodiscard]] auto recheck_pending(const std::string& uri) const -> bool;
    // Starts building the precompiled preamble of a checked document's
    // declarations on a thread of its own, which a check after an edit
    // reuses but does not build or wait for. `before`, if given, runs first
    // on that thread, as a test holds the build with it.
    auto prepare_document(const std::string& uri, std::function<void()> before = {}) -> void;
    [[nodiscard]] auto prepare_pending(const std::string& uri) const -> bool;
    // Whether a document's preamble is being built, or is built and not yet
    // kept, which its next check does, or `finish_preparing` once the build
    // ends.
    [[nodiscard]] auto preparing(const std::string& uri) const -> bool;
    auto finish_preparing(const std::string& uri) -> void;
    [[nodiscard]] auto last_preamble(const std::string& uri) const -> check_preamble;
    // The open documents, other than `uri`, whose translation read the
    // document or file `uri` as an included header, or looked for one at its
    // path, which a change to it changes.
    [[nodiscard]] auto dependents(const std::string& uri) const -> std::vector<std::string>;
    // The version and text of an open document.
    [[nodiscard]] auto document_text(const std::string& uri) const
        -> std::optional<std::pair<std::uint64_t, std::string>>;
    // Returns the URIs of the headers whose diagnostics the document gave.
    auto close_document(const std::string& uri) -> std::vector<std::string>;
    [[nodiscard]] auto symbols(const std::string& uri) const -> const document_symbols&;
    // The translator's diagnostics and Clang's, with those Clang reported in
    // the document as a header of another open document. For a URI that is
    // not open, the version is not compared.
    [[nodiscard]] auto diagnostics(const std::string& uri, std::uint64_t version) const
        -> std::vector<diagnostic>;
    [[nodiscard]] auto goto_definition(const std::string& uri, std::uint64_t version,
                                       source_position position) const -> definition_response;
    [[nodiscard]] auto hover(const std::string& uri, std::uint64_t version,
                             source_position position) const -> hover_response;
    // The names in the open documents that refer to what the name at
    // `position` declares or refers to, and with `declaration` its declaration.
    [[nodiscard]] auto references(const std::string& uri, std::uint64_t version,
                                  source_position position, bool declaration) const
        -> std::vector<location_response>;
    // What renaming the name at `position` renames: each name that refers to
    // what it declares or refers to, in the open documents and in the `.h2`
    // headers that they include; or why it cannot be renamed, as when what
    // its references are is not all known.
    [[nodiscard]] auto prepare_rename(const std::string& uri, std::uint64_t version,
                                      source_position position) const -> rename_response;
    // Likewise, to `new_name`, which must not be able to change what a name
    // refers to.
    [[nodiscard]] auto rename(const std::string& uri, std::uint64_t version, source_position position,
                              std::string_view new_name) const -> rename_response;
    // The names that may complete the word before `position`: after `.`,
    // the members of the object's type and the functions callable on it by
    // UFCS; after `::`, the members of the namespace or type; after `@`, the
    // metafunctions; else the names in scope and the keywords. Names and
    // types come from the last check, at the place of `position` in its text.
    [[nodiscard]] auto completion(const std::string& uri, std::uint64_t version,
                                  source_position position) const -> std::vector<completion_item>;
    // The functions that the innermost call open at `position` may name: the
    // overloads its callee names, or the constructors of `T` in `T(` and
    // `x: T = (`. They come from the last check, as for `completion`.
    [[nodiscard]] auto signature_help(const std::string& uri, std::uint64_t version,
                                      source_position position) const -> signature_response;
    // The workspace folder, whose `.cpp2` and `.h2` files may include a header.
    auto set_workspace(std::string path) -> void;
    // The bytes of Clang state a document holds: its preamble, and the
    // facts and diagnostics of its last check.
    [[nodiscard]] auto memory(const std::string& uri) const -> std::size_t;

private:
    struct state;
    std::unique_ptr<state> state_;
};
}
