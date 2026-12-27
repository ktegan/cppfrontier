#pragma once

// Which diagnostics to report after a syntax error, from which the parser
// recovers with a part of the program missing or misread.

#include <cppfrontier/diagnostic.hpp>
#include <cppfrontier/ir.hpp>
#include <cppfrontier/token.hpp>

#include <cstddef>
#include <optional>
#include <vector>

namespace cppfrontier {

// Whether `value` is of text that the lexer could not read.
[[nodiscard]] auto is_lexical_error(const diagnostic& value) -> bool;
// Whether `value`, found by the parse, is an error of it. A missing `is _` is
// checked after reflection.
[[nodiscard]] auto is_parse_error(const diagnostic& value) -> bool;

// Keeps, of the diagnostics of a parse, those from `first` on, the first error
// of each statement, from which its later ones follow.
auto keep_first_errors(const token_list& tokens, std::vector<diagnostic>& diagnostics, std::size_t first)
    -> void;

// What the errors of a parse leave unknown.
class parse_recovery final {
public:
    // `diagnostics` are those so far, from `first` on those of the parse of
    // `program`, whose tokens are `tokens`. `swallowed` are the tokens of the
    // declarations generated for function expressions that follow a `{` left open.
    parse_recovery(const ir_program& program, const token_list& tokens,
                   const std::vector<diagnostic>& diagnostics, std::size_t first,
                   const std::vector<source_span>& swallowed);

    // Whether an error may have dropped a declaration that others use.
    [[nodiscard]] auto dropped_declaration() const -> bool { return dropped_declaration_; }
    // Whether an error may be the cause of `value`, found after the parse:
    // metafunctions and the flow analyses see the declarations that recovery
    // left, so they report nothing on a declaration with an error, nor on any
    // after a declaration may have been dropped.
    [[nodiscard]] auto may_cause(const diagnostic& value) const -> bool;
    // Keeps only the errors that caused the others, where a lexical error or an
    // unmatched brace may have.
    auto keep_causes(std::vector<diagnostic>& diagnostics) const -> void;

private:
    std::size_t first_;
    // The declarations with an error.
    std::vector<source_span> recovered_;
    bool dropped_declaration_ = false;
    std::optional<diagnostic> first_error_;
};

}
