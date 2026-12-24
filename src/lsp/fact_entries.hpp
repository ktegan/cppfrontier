#pragma once

// What Clang bound the names, types and calls of a document to.

#include <cppfrontier/language_server.hpp>

#include "../clang/binder.hpp"
#include "line_change.hpp"

#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace cppfrontier::lsp {

// What a Cpp2 name or call that Clang bound declares or refers to.
struct fact_target final {
    // The canonical path of the file; empty for the document itself.
    std::string path;
    // Column 0 when only the line is known: the name's column on it.
    source_span span;
    // The declaration's own name, unqualified.
    std::string name;
};

// The type of a fact: in Cpp2, and the class whose objects values of it
// are, by `clang_facts::class_key`, if any.
struct fact_type final {
    std::string name;
    std::string class_key;
};

// A Cpp2 name, type or call that Clang bound, in the document.
struct fact_entry final {
    source_span span;
    // The name it spells: the last component of a qualified name, or the
    // callee's name in a call.
    source_span name;
    // A call, which a name inside it is more specific than.
    bool call = false;
    // The name of a declaration, which refers to nothing else.
    bool declares = false;
    // Whether the instantiations of a template's dependent name refer to
    // different declarations, of which `target` is the first's.
    bool several = false;
    // Whether its type is a class that Cpp2 code does not declare, whose
    // members are not known here, or is not known.
    bool foreign_type = false;
    std::optional<fact_target> target;
    std::string hover;
    // Its type, shared by the entries of a check with the type; null when
    // it is not known.
    std::shared_ptr<const fact_type> type;
    // The signature of a call's function, when it is known in the pattern.
    std::shared_ptr<const signature> called;
};

// The facts of the Cpp2 names, types and calls of a document, and of its
// lowered headers, that Clang bound.
struct document_facts final {
    // The entries of each file whose lines were given: the document's, then
    // each header's. A target in the file itself has an empty path.
    std::vector<std::vector<fact_entry>> entries;
    // The class of each document entry's type, by its key, and whether Cpp2
    // code does not declare it.
    std::map<std::string, std::pair<type_ref, bool>> classes;
};

// Reads the facts of the document at `document` and of the lowered headers at
// the canonical paths `headers`, whose lines are `lines`: the document's, then
// each header's.
[[nodiscard]] auto read_facts(const clang_facts& known, std::vector<const std::vector<std::string>*> lines,
                              std::string document, std::vector<std::string> headers) -> document_facts;

[[nodiscard]] auto moved(fact_entry value, const line_change& change) -> std::optional<fact_entry>;

// A key that each mention of one declaration shares, in every document.
[[nodiscard]] auto target_key(const fact_target& target, const std::string& document) -> std::string;

// The innermost entry at `position`: a name before a call around it.
[[nodiscard]] auto entry_at(const std::vector<fact_entry>& entries, source_position position) -> const fact_entry*;

// The signature of `name` with `parameters`, the first `skipped` of which the
// call's parentheses do not give.
[[nodiscard]] auto signature_with(const std::string& name, const std::vector<std::string>& parameters,
                                  const std::string& result, std::size_t skipped) -> signature;

}
