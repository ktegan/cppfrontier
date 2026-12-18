#include <cppfrontier/source.hpp>

#include <cppfrontier/expression.hpp>

#include "brackets.hpp"
#include "cpp1_text.hpp"

#include <algorithm>
#include <cctype>
#include <map>

namespace cppfrontier {

namespace {

auto match_line(std::string_view text, std::size_t& offset) -> std::string_view {
    const auto end = text.find('\n', offset);
    const auto found = end != std::string_view::npos;
    const auto line = text.substr(offset, (found ? end : text.size()) - offset);
    offset = found ? end + 1 : text.size();
    return line;
}

auto starts_with(std::string_view text, std::string_view prefix) -> bool {
    return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

auto starts_with_two(std::string_view text, char one, char two) -> bool {
    return text.size() >= 2 && text.front() == one && text[1] == two;
}

auto trimmed(std::string_view text) -> std::string_view {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r')) {
        text.remove_prefix(1);
    }
    return text;
}

// `(a, b) :=` or `(a, b):`, a destructuring declaration (experiment
// `destructuring`), which the parser rejects outside a function body.
auto begins_destructuring_declaration(std::string_view text) -> bool {
    if (!starts_with(text, "(")) return false;
    const auto tokens = parse_expression_text(text).tokens;
    return detail::destructuring_names_end(tokens, 0, [](const expression_token& value) {
        return value.kind == expression_token_kind::identifier;
    }).has_value();
}

auto is_identifier_character(char value) -> bool {
    return std::isalnum(static_cast<unsigned char>(value)) || value == '_';
}

// `using a::b;` or `using a::_;` on one line: a qualified name, which Cpp2
// and Cpp1 read alike, then `;`.
auto is_cpp2_using(std::string_view text) -> bool {
    text = trimmed(text.substr(6));
    if (starts_with(text, "::")) text = trimmed(text.substr(2));
    for (;;) {
        auto length = std::size_t{0};
        while (length < text.size() && is_identifier_character(text[length])) ++length;
        if (length == 0 || std::isdigit(static_cast<unsigned char>(text[0]))) return false;
        text = trimmed(text.substr(length));
        if (starts_with(text, ";")) return true;
        if (!starts_with(text, "::")) return false;
        text = trimmed(text.substr(2));
    }
}

// A `using` line is Cpp2 only in the form `using a::b;`; other forms, such
// as `using a = b;`, `using namespace n;` and `using enum E;`, are Cpp1.
auto begins_cpp2_declaration(std::string_view text, const experiment_set& experiments) -> bool {
    text = trimmed(text);
    if (experiments.enabled("destructuring") && begins_destructuring_declaration(text)) return true;
    // A `defer` statement or an `unsafe` block, which the parser rejects
    // outside a function body (experiments `defer`, `unsafe`).
    const auto word = text.substr(0, std::min(text.find_first_not_of(
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_"), text.size()));
    if (word == "defer" && experiments.enabled("defer")) return true;
    if (word == "unsafe" && experiments.enabled("unsafe")) {
        const auto rest = trimmed(text.substr(word.size()));
        if (rest.empty() || rest.starts_with('{')) return true;
    }
    if (starts_with(text, "using ")) return is_cpp2_using(text);
    // `@value S: type = { }`, a metafunction before a Cpp2 declaration, which
    // validation reports; `@` begins no Cpp1 line.
    if (text.starts_with('@')) {
        auto rest = text.substr(1);
        while (!rest.empty() && is_identifier_character(rest.front())) rest.remove_prefix(1);
        return rest.size() + 1 < text.size() && begins_cpp2_declaration(rest, experiments);
    }
    // An access or a Cpp1 specifier before a name and `:`, which the parser
    // diagnoses; no Cpp1 line outside brackets begins so.
    for (const auto* word : {"public ", "protected ", "private ", "const ", "volatile ",
                             "constexpr ", "consteval ", "constinit ", "virtual ", "override ",
                             "final ", "explicit ", "inline ", "extern ", "mutable ", "friend ",
                             "thread_local ", "register "}) {
        if (!starts_with(text, word)) continue;
        text.remove_prefix(text.find(' ') + 1);
        text = trimmed(text);
        break;
    }
    // A non-ASCII byte is read as part of the name, so `π: int = 1;` is a
    // Cpp2 declaration, whose lexer reports the character.
    const auto name_byte = [](char c) {
        return is_identifier_character(c) || static_cast<unsigned char>(c) >= 0x80;
    };
    if (text.empty() || !(name_byte(text.front()) &&
                          std::isdigit(static_cast<unsigned char>(text.front())) == 0)) {
        return false;
    }
    auto position = std::size_t{0};
    while (position < text.size() && name_byte(text[position])) ++position;
    // Cpp1 labels, which no Cpp2 declaration can be named.
    const auto name = text.substr(0, position);
    if (name == "public" || name == "protected" || name == "private" || name == "default") {
        return false;
    }
    // Skips spaces, tabs and block comments that end on the line.
    const auto skip_blanks = [&] {
        for (;;) {
            while (position < text.size() && (text[position] == ' ' || text[position] == '\t')) {
                ++position;
            }
            if (text.substr(position, 2) != "/*") return;
            const auto close = text.find("*/", position + 2);
            if (close == std::string_view::npos) return;
            position = close + 2;
        }
    };
    if (name == "operator") {
        skip_blanks();
        const auto symbol = position;
        while (position < text.size() &&
               std::string_view{"=!<>+-*/%^&|~()[], \t"}.find(text[position]) != std::string_view::npos &&
               text.substr(position, 2) != "/*") {
            ++position;
        }
        // `operator T:` is a Cpp2-style conversion function, and `operator "" _x:` a
        // literal operator, which the parser diagnoses.
        if (position == symbol) {
            const auto is_name = [&](char c) {
                return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == ' ' ||
                    c == '\t';
            };
            while (position < text.size() && (text[position] == ' ' || text[position] == '\t')) {
                ++position;
            }
            if (text.substr(position, 2) == "\"\"") position += 2;
            while (position < text.size() &&
                   (is_name(text[position]) || text.substr(position, 2) == "::")) {
                position += text[position] == ':' ? 2 : 1;
            }
            // `operator new[]`
            if (text.substr(position, 2) == "[]") position += 2;
        }
    }
    // `a::b: namespace = { }` or `a::f: () = { }`, a qualified name declared
    // as Cpp2, which the parser diagnoses; no Cpp1 line outside brackets
    // begins with a qualified name and a `:`, other than one continuing a line
    // that ends in `?`.
    while (name != "operator" && text.substr(position, 2) == "::" && position + 2 < text.size() &&
           (std::isalpha(static_cast<unsigned char>(text[position + 2])) || text[position + 2] == '_')) {
        position += 2;
        while (position < text.size() && is_identifier_character(text[position])) ++position;
    }
    skip_blanks();
    // `xs...: int`, a pack, which the parser diagnoses outside parameters; no
    // Cpp1 line outside brackets begins with a name, `...` and a `:`.
    if (name != "operator" && text.substr(position, 3) == "...") {
        position += 3;
        skip_blanks();
    }
    if (position >= text.size() || text[position] != ':' ||
        (position + 1 < text.size() && text[position + 1] == ':')) {
        return false;
    }
    // `enum : int { A };` and `struct : B { } b;`, an unnamed Cpp1 enum or
    // class with a base, where a Cpp2 declaration of that name has `=`
    // before its `{`.
    if (name == "enum" || name == "struct" || name == "class" || name == "union") {
        const auto mark = text.find_first_of("{=;", position + 1);
        if (mark != std::string_view::npos && text[mark] == '{') return false;
    }
    // `module :private;`, which begins a private module fragment.
    if (name == "module") {
        const auto rest = trimmed(text.substr(position + 1));
        if (rest.starts_with("private") &&
            (rest.size() == 7 || !is_identifier_character(rest[7]))) {
            return false;
        }
    }
    return true;
}

// The name of the directive on a line that begins with `#`.
auto directive_name(std::string_view line) -> std::string_view {
    line = trimmed(line.substr(1));
    auto length = std::size_t{0};
    while (length < line.size() && is_identifier_character(line[length])) ++length;
    return line.substr(0, length);
}

// A backslash at the end of a Cpp1 line splices the next line onto it.
auto ends_with_splice(std::string_view line) -> bool {
    const auto end = line.find_last_not_of(" \t\r");
    return end != std::string_view::npos && line[end] == '\\';
}

struct scanned_line final {
    // Change in the depth of `{`, `(` and `[`, its lowest point in the line,
    // and the change in the depth of `{` alone.
    int depth_delta = 0;
    int lowest_depth = 0;
    int brace_delta = 0;
    char last_code = '\0';
    std::size_t first_code = std::string_view::npos;

    [[nodiscard]] auto has_code() const noexcept -> bool {
        return first_code != std::string_view::npos;
    }
};

// The brackets of a Cpp2 declaration: whether its outermost `{` begins an
// initializer such as a body, not a requires-expression of a `requires`
// clause, which is a `{` that does not follow `=`.
struct declaration_braces final {
    int depth = 0;
    char previous = '\0';
    bool requires_clause = false;
    bool initializer = false;
};

auto scan_line(std::string_view line, detail::line_scanner& state,
               declaration_braces* braces = nullptr) -> scanned_line {
    auto result = scanned_line{};
    state.scan(line, [&](std::size_t begin, std::size_t end, detail::lexeme_kind kind) {
        if (!result.has_code()) result.first_code = begin;
        const auto character = line[begin];
        if (braces != nullptr) {
            if (kind == detail::lexeme_kind::none) {
                if (character == '{' && braces->depth == 0) {
                    braces->initializer = !braces->requires_clause || braces->previous == '=';
                }
                const auto word = std::string_view{"requires"};
                if (braces->depth == 0 && line.substr(begin).starts_with(word) &&
                    (begin == 0 || !detail::is_identifier_continue(line[begin - 1])) &&
                    (begin + word.size() == line.size() ||
                     !detail::is_identifier_continue(line[begin + word.size()]))) {
                    braces->requires_clause = true;
                }
                if (character == '{' || character == '(' || character == '[') ++braces->depth;
                else if (character == '}' || character == ')' || character == ']') --braces->depth;
            }
            braces->previous = kind == detail::lexeme_kind::none ? character : '"';
        }
        if (kind == detail::lexeme_kind::number) result.last_code = line[end - 1];
        else if (kind == detail::lexeme_kind::character) result.last_code = '\'';
        else if (kind != detail::lexeme_kind::none) result.last_code = '"';
        else result.last_code = character;
        if (kind != detail::lexeme_kind::none) return;
        if (character == '{' || character == '(' || character == '[') ++result.depth_delta;
        else if (character == '}' || character == ')' || character == ']') {
            result.lowest_depth = std::min(result.lowest_depth, --result.depth_delta);
        }
        if (character == '{') ++result.brace_delta;
        else if (character == '}') --result.brace_delta;
    });
    return result;
}

// `text` without a leading UTF-8 byte order mark, and with each line break, a
// CRLF or a CR that no LF follows, read as an LF, as Cpp1 reads one in a raw
// string literal.
auto normalized(std::string text) -> std::string {
    if (text.starts_with("\xEF\xBB\xBF")) text.erase(0, 3);
    auto kept = std::size_t{0};
    for (auto offset = std::size_t{0}; offset < text.size(); ++offset) {
        if (text[offset] != '\r') text[kept++] = text[offset];
        else if (offset + 1 == text.size() || text[offset + 1] != '\n') text[kept++] = '\n';
    }
    text.resize(kept);
    return text;
}

} // namespace

auto categorize_lines(std::string_view text, const experiment_set& experiments)
    -> std::vector<source_line> {
    auto lines = std::vector<source_line>{};
    lines.reserve(32);
    auto offset = std::size_t{0};
    auto state = detail::line_scanner{};
    auto in_cpp2 = false;
    // A stray `)` or `]` does not close the braces of a Cpp2 declaration.
    auto cpp2_depth = 0;
    auto cpp2_braces = 0;
    // The last code character of the Cpp2 declaration's lines.
    auto cpp2_last_code = '\0';
    // The brackets a `;` that ended the last Cpp2 declaration left open.
    auto open_after_semicolon = 0;
    auto cpp1_depth = 0;
    auto spliced = false;
    // A block comment that a Cpp2 line opened is still open.
    auto cpp2_comment = false;
    // A block comment that a line holding Cpp1 code opened is still open.
    auto cpp1_comment = false;
    // The line that opened the block comment still open.
    auto comment_line = std::size_t{0};
    // A block comment that a directive or an import opened is still open, so
    // the next line continues it.
    auto directive_comment = false;
    // The last Cpp1 code line ends with an operator, so the next continues it.
    auto cpp1_continues = false;
    auto braces = declaration_braces{};
    // One entry per open `#if`: whether its `#elif` or `#else` has been seen,
    // the Cpp1 depth at the `#if`, where each branch begins, and at the end
    // of its first branch, where the `#endif` leaves it, as if it were taken.
    struct conditional final {
        bool later = false;
        int depth_at_if = 0;
        int depth_after_first = 0;
    };
    auto later_branches = std::vector<conditional>{};

    while (offset < text.size()) {
        const auto line = match_line(text, offset);
        const auto view = trimmed(line);
        const auto raw_string_at_line_start = !state.raw_terminator.empty();
        const auto comment_at_line_start = state.in_block_comment;
        // A line that begins with `)`, `]` or `,`, which no declaration
        // begins with, continues the declaration that a `;` ended with a `(`
        // or `[` open, as after a function expression's body in an argument.
        if (!in_cpp2 && open_after_semicolon > 0 && !raw_string_at_line_start &&
            !comment_at_line_start && !view.empty() &&
            std::string_view{"),]"}.find(view.front()) != std::string_view::npos) {
            in_cpp2 = true;
            cpp2_depth = open_after_semicolon;
        }
        // A line outside a Cpp2 declaration may begin one.
        auto line_braces = in_cpp2 ? braces : declaration_braces{};
        const auto scanned = scan_line(line, state, &line_braces);
        if (scanned.has_code()) open_after_semicolon = 0;
        const auto code = scanned.has_code() ? line.substr(scanned.first_code) : view;
        auto category = source_category::cpp1;

        const auto spliced_from_previous =
            (spliced && !raw_string_at_line_start) || directive_comment;
        // A directive after a line that ends in `;` outside the declaration's
        // braces follows it, though a `(` or `[` is left open in it.
        if (in_cpp2 && cpp2_braces == 0 && cpp2_last_code == ';' && !raw_string_at_line_start &&
            !spliced && !cpp2_comment && scanned.has_code() && code.front() == '#') {
            in_cpp2 = false;
            cpp2_depth = 0;
        }
        if (raw_string_at_line_start) {
            category = source_category::raw_string;
        }
        else if (spliced_from_previous) {
            category = lines.back().category;
        }
        else if (cpp2_comment) {
            category = source_category::cpp2;
            in_cpp2 = in_cpp2 || scanned.has_code();
        }
        else if (view.empty()) {
            category = source_category::empty;
        }
        else if (!scanned.has_code()) {
            category = source_category::comment;
        }
        else if (starts_with_two(view, '/', '/')) {
            category = source_category::comment;
        }
        // Inside a Cpp2 declaration, a directive or an import is Cpp2 text. A
        // block comment may come before it, as in `/* ... */ #include <x>`.
        else if (!in_cpp2 && (starts_with(code, "#import") || starts_with(code, "import "))) {
            category = source_category::import;
        }
        else if (!in_cpp2 && code.front() == '#') {
            category = source_category::preprocessor;
            const auto directive = directive_name(code);
            if (directive == "if" || directive == "ifdef" || directive == "ifndef") {
                later_branches.push_back({false, cpp1_depth, 0});
            }
            else if (!later_branches.empty() && (directive == "else" || directive.starts_with("elif"))) {
                auto& branch = later_branches.back();
                if (!branch.later) branch.depth_after_first = cpp1_depth;
                branch.later = true;
                cpp1_depth = branch.depth_at_if;
            }
            else if (!later_branches.empty() && directive == "endif") {
                if (later_branches.back().later) cpp1_depth = later_branches.back().depth_after_first;
                later_branches.pop_back();
            }
        }
        else {
            // Cpp2 is not nested inside Cpp1 braces, parentheses or brackets,
            // and does not begin inside a comment that a Cpp1 code line opened.
            if (!in_cpp2 && cpp1_depth == 0 && !cpp1_comment && !cpp1_continues &&
                begins_cpp2_declaration(line.substr(scanned.first_code), experiments)) {
                in_cpp2 = true;
                // The comment lines before it are Cpp2 text, from the `/*` it closes.
                if (comment_at_line_start) {
                    for (auto index = comment_line; index < lines.size(); ++index) {
                        lines[index].category = source_category::cpp2;
                    }
                }
            }
            category = in_cpp2 ? source_category::cpp2 : source_category::cpp1;
        }
        const auto in_later_branch = std::any_of(later_branches.begin(), later_branches.end(),
            [](const conditional& value) { return value.later; });
        const auto nested = category == source_category::cpp1 && cpp1_depth != 0;
        if (category == source_category::cpp1) {
            // A closer that matches no opener leaves the depth at 0.
            cpp1_depth += scanned.depth_delta - std::min(0, cpp1_depth + scanned.lowest_depth);
        }
        cpp2_comment = category == source_category::cpp2 && state.in_block_comment;
        directive_comment = state.in_block_comment &&
            (category == source_category::preprocessor || category == source_category::import);
        if (state.in_block_comment && !comment_at_line_start) comment_line = lines.size();
        cpp1_comment = state.in_block_comment && !cpp2_comment &&
            (comment_at_line_start ? cpp1_comment : category != source_category::comment);
        if (category == source_category::cpp1 && scanned.has_code()) {
            cpp1_continues = std::string_view{"?:=,+-*/%&|^<>!~"}.find(scanned.last_code) !=
                std::string_view::npos;
        }
        else if (category != source_category::empty && category != source_category::comment) {
            cpp1_continues = false;
        }
        spliced = (category == source_category::preprocessor ||
                   category == source_category::cpp1 ||
                   (category == source_category::comment && !in_cpp2)) &&
            ends_with_splice(line);

        if (in_cpp2) {
            braces = line_braces;
            cpp2_depth += scanned.depth_delta;
            cpp2_braces += scanned.brace_delta;
            if (scanned.has_code()) cpp2_last_code = scanned.last_code;
            // A `;` outside its braces ends it, as does a `}` that closes its
            // body or no `{` of it, though a `(` or `[` is left open in it; a
            // `}` that closes a requires-expression does not.
            if (cpp2_braces < 0 ||
                (cpp2_braces == 0 &&
                 (scanned.last_code == ';' ||
                  (scanned.last_code == '}' && braces.initializer)))) {
                if (cpp2_braces == 0 && scanned.last_code == ';') open_after_semicolon = cpp2_depth;
                in_cpp2 = false;
                cpp2_depth = 0;
                cpp2_braces = 0;
            }
        }
        lines.push_back({std::string{line}, category, in_later_branch, spliced_from_previous,
                         static_cast<std::uint32_t>(scanned.has_code() ? scanned.first_code : 0),
                         nested});
    }

    if (text.empty()) lines.push_back({});
    return lines;
}

source_text::source_text(std::string text, const experiment_set& experiments)
    : text_{normalized(std::move(text))}, lines_{categorize_lines(text_, experiments)}, line_starts_{0} {
    for (auto offset = text_.find('\n'); offset != std::string::npos;
         offset = text_.find('\n', offset + 1)) {
        line_starts_.push_back(offset + 1);
    }
    for (auto index = std::size_t{0}; index < lines_.size();) {
        if (lines_[index].category != source_category::cpp2) {
            ++index;
            continue;
        }
        const auto begin = index;
        auto end = index + 1;
        auto state = detail::line_scanner{};
        auto cpp2_depth = 0;
        auto cpp2_braces = 0;
        auto last_code = '\0';
        auto scan = [&](std::size_t line) {
            const auto scanned = scan_line(lines_[line].text, state);
            cpp2_depth += scanned.depth_delta;
            cpp2_braces += scanned.brace_delta;
            if (scanned.last_code != '\0') last_code = scanned.last_code;
        };
        scan(begin);
        while (end < lines_.size()) {
            if (lines_[end].category == source_category::cpp2) {
                scan(end);
                ++end;
                continue;
            }
            if (lines_[end].category == source_category::raw_string &&
                (lines_[end - 1].category == source_category::cpp2 ||
                 lines_[end - 1].category == source_category::raw_string)) {
                scan(end);
                ++end;
                continue;
            }
            auto next = end;
            auto saw_comment = false;
            while (next < lines_.size() &&
                   (lines_[next].category == source_category::empty ||
                    lines_[next].category == source_category::comment)) {
                saw_comment = saw_comment || lines_[next].category == source_category::comment;
                ++next;
            }
            // A declaration left open takes the comments that end the file,
            // where an unterminated block comment may have hidden its close.
            if (next == lines_.size() && (cpp2_depth > 0 || cpp2_braces > 0)) {
                end = next;
                break;
            }
            if (next == lines_.size() || lines_[next].category != source_category::cpp2) break;
            const auto ends_declaration = last_code == ';' || last_code == '}';
            for (auto current = end; current < next; ++current) scan(current);
            // A comment line ends the section only between complete declarations.
            if (saw_comment && cpp2_depth <= 0 && cpp2_braces <= 0 && ends_declaration) break;
            end = next;
        }
        sections_.push_back({static_cast<std::uint32_t>(begin + 1), static_cast<std::uint32_t>(end + 1)});
        index = end;
    }
}

source_text source_text::from_bytes(std::string text, const experiment_set& experiments) {
    return source_text{std::move(text), experiments};
}

auto source_text::data() const noexcept -> const std::string& {
    return text_;
}

auto source_text::lines() const noexcept -> const std::vector<source_line>& {
    return lines_;
}

auto source_text::line_starts() const noexcept -> const std::vector<std::size_t>& {
    return line_starts_;
}

auto source_text::text_between(source_position begin, source_position end) const -> std::string {
    if (begin.line == 0 || end.line == 0 || begin.line > lines_.size() || end.line > lines_.size()) {
        return {};
    }
    if (end.line < begin.line || (end.line == begin.line && end.column < begin.column)) return {};
    const auto begin_column = begin.column == 0 ? 1u : begin.column;
    const auto end_column = end.column == 0 ? 1u : end.column;
    if (begin.line == end.line) {
        const auto& line = lines_[begin.line - 1].text;
        const auto left = std::min<std::size_t>(begin_column - 1, line.size());
        const auto right = std::min<std::size_t>(end_column - 1, line.size());
        return line.substr(left, right - left);
    }
    auto result = std::string{};
    for (auto line = begin.line; line <= end.line; ++line) {
        const auto& value = lines_[line - 1].text;
        const auto left = line == begin.line ? std::min<std::size_t>(begin_column - 1, value.size()) : 0;
        const auto right = line == end.line ? std::min<std::size_t>(end_column - 1, value.size()) : value.size();
        if (line != begin.line) result += '\n';
        result.append(value, left, right - left);
    }
    return result;
}

auto source_text::has_cpp2() const noexcept -> bool {
    return !sections_.empty();
}

auto source_text::cpp2_sections() const -> std::vector<section_range> {
    return sections_;
}

auto category_name(source_category category) noexcept -> std::string_view {
    switch (category) {
    case source_category::empty: return "empty";
    case source_category::comment: return "comment";
    case source_category::import: return "import";
    case source_category::preprocessor: return "preprocessor";
    case source_category::cpp1: return "cpp1";
    case source_category::cpp2: return "cpp2";
    case source_category::raw_string: return "raw_string";
    }
    return "cpp1";
}

auto continues_line(const source_text& source, std::size_t index) -> bool {
    return index < source.lines().size() && source.lines()[index].spliced;
}

auto directive_text(const source_text& source, std::size_t index) -> std::string_view {
    const auto& line = source.lines()[index];
    if (line.category != source_category::preprocessor || continues_line(source, index)) return {};
    return std::string_view{line.text}.substr(line.code_offset);
}

auto directive_name(const source_text& source, std::size_t index) -> std::string_view {
    const auto text = directive_text(source, index);
    return text.empty() ? text : directive_name(text);
}

namespace {

// A `#pragma` line's leading words, `GCC diagnostic ignored` or `pack`, and
// whether it pushes or pops: `GCC diagnostic push`, `GCC visibility
// push(hidden)`, `GCC push_options` or `pack(push, 1)` pushes kind `GCC
// diagnostic`, `GCC visibility`, `GCC` or `pack`.
struct pragma_form final {
    std::vector<std::string_view> words;
    int change = 0;
};

auto read_pragma(std::string_view text) -> pragma_form {
    text = trimmed(text.substr(1)).substr(6);
    auto result = pragma_form{};
    const auto word = [&] {
        text = trimmed(text);
        auto length = std::size_t{0};
        while (length < text.size() && is_identifier_character(text[length])) ++length;
        const auto value = text.substr(0, length);
        text.remove_prefix(length);
        return value;
    };
    for (auto next = word(); !next.empty(); next = word()) result.words.push_back(next);
    const auto change = [](std::string_view name) {
        return name == "push" || name == "push_options" ? 1
            : name == "pop" || name == "pop_options" ? -1 : 0;
    };
    if (!result.words.empty() && change(result.words.back()) != 0) {
        result.change = change(result.words.back());
        result.words.pop_back();
    }
    else if (text.starts_with('(')) {
        text.remove_prefix(1);
        result.change = change(word());
    }
    return result;
}

}

auto directive_regions::opening(std::size_t region) const -> std::vector<std::uint32_t> {
    auto result = std::vector<std::uint32_t>{};
    for (; region != directive_region::none; region = regions[region].previous) {
        result.push_back(regions[region].line);
    }
    std::ranges::reverse(result);
    return result;
}

auto directive_regions::excludes(std::uint32_t line, std::uint32_t other) const -> bool {
    if (line == 0 || other == 0 || line > line_chains.size() || other > line_chains.size()) {
        return false;
    }
    const auto& left = chains[line_chains[line - 1]];
    const auto& right = chains[line_chains[other - 1]];
    const auto [first, second] = std::ranges::mismatch(left, right);
    if (first == left.end() || second == right.end()) return false;
    const auto& one = regions[*first];
    const auto& two = regions[*second];
    return one.branch && two.branch && one.closing != 0 && one.closing == two.closing;
}

auto find_directive_regions(const source_text& source) -> directive_regions {
    const auto& lines = source.lines();
    const auto directive = [&](std::size_t index) { return directive_name(source, index); };
    const auto opens = [](std::string_view name) {
        return name == "if" || name == "ifdef" || name == "ifndef";
    };
    const auto branches = [](std::string_view name) {
        return name == "else" || name.starts_with("elif");
    };
    // The pops that close each push of the same kind, nested in the
    // conditional branches and other pushes.
    auto pops = std::map<std::size_t, std::size_t>{};
    {
        // Each open `#if` (an empty kind) and push, by line.
        auto open = std::vector<std::pair<std::size_t, std::vector<std::string_view>>>{};
        const auto drop_pushes = [&] {
            while (!open.empty() && !open.back().second.empty()) open.pop_back();
        };
        for (std::size_t index = 0; index < lines.size(); ++index) {
            const auto name = directive(index);
            if (opens(name)) open.push_back({index, {}});
            else if (branches(name)) drop_pushes();
            else if (name == "endif") {
                drop_pushes();
                if (!open.empty()) open.pop_back();
            }
            else if (name == "pragma") {
                auto form = read_pragma(directive_text(source, index));
                if (form.change > 0 && !form.words.empty()) {
                    open.push_back({index, form.words});
                }
                else if (form.change < 0) {
                    auto match = open.rbegin();
                    while (match != open.rend() && !match->second.empty() &&
                           match->second != form.words) {
                        ++match;
                    }
                    if (match != open.rend() && !match->second.empty()) {
                        pops.emplace(match->first, index);
                        open.erase(std::prev(match.base()), open.end());
                    }
                }
            }
        }
    }
    auto result = directive_regions{};
    auto interned = std::map<std::vector<std::size_t>, std::size_t>{};
    auto chain = std::vector<std::size_t>{};
    const auto chain_id = [&] {
        const auto [found, added] = interned.emplace(chain, result.chains.size());
        if (added) result.chains.push_back(chain);
        return found->second;
    };
    // Each open group's regions, and each open push's kind.
    struct open_region final {
        std::vector<std::size_t> group;
        std::vector<std::string_view> kind;
    };
    auto open = std::vector<open_region>{};
    auto current = chain_id();
    const auto enter = [&](directive_region region) {
        chain.push_back(result.regions.size());
        result.regions.push_back(std::move(region));
    };
    for (std::size_t index = 0; index < lines.size(); ++index) {
        result.line_chains.push_back(current);
        const auto line = static_cast<std::uint32_t>(index + 1);
        const auto name = directive(index);
        if (opens(name)) {
            enter({line, directive_region::none, 0, 0, true});
            open.push_back({{chain.back()}, {}});
        }
        else if (branches(name) && !open.empty() && open.back().kind.empty()) {
            const auto before = chain.back();
            result.regions[before].end = line;
            chain.pop_back();
            enter({line, before, 0, 0, true});
            open.back().group.push_back(chain.back());
        }
        else if (name == "endif" && !open.empty() && open.back().kind.empty()) {
            for (const auto region : open.back().group) result.regions[region].closing = line;
            result.regions[chain.back()].end = line;
            chain.pop_back();
            open.pop_back();
        }
        else if (name == "pragma") {
            if (const auto pop = pops.find(index); pop != pops.end()) {
                const auto closing = static_cast<std::uint32_t>(pop->second + 1);
                enter({line, directive_region::none, closing, closing});
                open.push_back({{}, read_pragma(directive_text(source, index)).words});
            }
            else if (!open.empty() && !open.back().kind.empty()) {
                const auto form = read_pragma(directive_text(source, index));
                if (form.change < 0) {
                    if (result.regions[chain.back()].closing == line) {
                        chain.pop_back();
                        open.pop_back();
                    }
                }
                else if (form.words.size() >= open.back().kind.size() &&
                         std::equal(open.back().kind.begin(), open.back().kind.end(),
                                    form.words.begin())) {
                    auto region = result.regions[chain.back()];
                    region.line = line;
                    region.previous = chain.back();
                    chain.pop_back();
                    enter(std::move(region));
                }
            }
        }
        if (!name.empty()) current = chain_id();
    }
    for (const auto region : chain) {
        if (result.regions[region].end == 0) {
            result.regions[region].end = static_cast<std::uint32_t>(lines.size() + 1);
        }
    }
    return result;
}

// The leading lines end at the first code line, or before a conditional
// branch or `#pragma` push region still open there, so that what follows
// them is not conditional, unless no code follows its end, as for a header
// guard.
auto code_begin_index(const source_text& source) -> std::size_t {
    const auto& lines = source.lines();
    const auto is_code = [&](std::size_t index) {
        return lines[index].category == source_category::cpp1 ||
            lines[index].category == source_category::cpp2 ||
            lines[index].category == source_category::raw_string;
    };
    auto first = std::size_t{0};
    while (first < lines.size() && !is_code(first)) ++first;
    // A first code line that begins inside a block comment that comment lines
    // open begins with them, so that they are copied with it. A directive
    // before it is copied from its `#`.
    auto scanner = detail::line_scanner{};
    auto opened = first;
    for (auto index = std::size_t{0}; index < first; ++index) {
        const auto before = scanner.in_block_comment;
        static_cast<void>(scan_line(lines[index].text, scanner));
        if (!before && scanner.in_block_comment) opened = index;
    }
    if (first < lines.size() && scanner.in_block_comment &&
        lines[opened].category == source_category::comment) {
        first = opened;
    }
    if (first >= lines.size()) return first;
    auto last_code = lines.size();
    while (!is_code(last_code - 1)) --last_code;
    const auto regions = find_directive_regions(source);
    for (const auto region : regions.chains[regions.line_chains[first]]) {
        const auto& value = regions.regions[region];
        if (value.end < last_code) return regions.opening(region).front() - 1;
    }
    return first;
}
}
