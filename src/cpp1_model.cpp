#include <cppfrontier/cpp1_model.hpp>
#include <cppfrontier/include_policy.hpp>
#include <cppfrontier/token.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cpp1_text.hpp"

namespace cppfrontier {

namespace {

using kind = cpp1_model::declaration_kind;

// A word, a `::`, a literal (`"`) or another punctuation character of a Cpp1
// code line.
struct cpp1_token final {
    std::string_view text;
    std::uint32_t line = 0;

    [[nodiscard]] auto is_word() const -> bool {
        return !text.empty() && (std::isalpha(static_cast<unsigned char>(text.front())) != 0 ||
                                 text.front() == '_');
    }
    [[nodiscard]] auto is(std::string_view value) const -> bool { return text == value; }
};

// Whether `value` may be the name a Cpp1 declaration declares.
auto declarable(const cpp1_token& value) -> bool {
    return value.is_word() && !is_cpp1_reserved_name(value.text) && value.text != "std";
}

// The declarations of one statement of Cpp1 code, or of the head of the
// braces that follow it, by the form of its words.
class statement_reader final {
public:
    statement_reader(cpp1_model& model, std::string space, std::vector<bool> inline_parts,
                     std::string scope, bool at_namespace_scope)
        : model_{model}, space_{std::move(space)}, inline_parts_{std::move(inline_parts)},
          scope_{std::move(scope)}, at_namespace_scope_{at_namespace_scope} {}

    // `tokens` ends before the `;`, or before the `{` that opens a body. For a
    // class or typedef head, the kind that the declarators after the body,
    // `} x;`, declare.
    auto read(std::vector<cpp1_token> tokens, bool opens_body) -> std::optional<kind> {
        if (tokens.empty()) return std::nullopt;
        tokens_ = std::move(tokens);
        opened_class_.reset();
        const auto count = model_.declarations.size();
        read_no_return();
        read_elaborated();
        auto at = std::size_t{0};
        while (at < tokens_.size() && tokens_[at].is("template")) {
            const auto end = skip_angles(at + 1);
            // An explicit instantiation, `template class X<int>;`.
            if (end == at + 1) return std::nullopt;
            at = end;
        }
        at = skip_attributes(at);
        if (at >= tokens_.size()) return std::nullopt;
        const auto& first = tokens_[at];
        // `typedef struct { ... } X;` names the class `X`, and `typedef enum
        // { ... } X;` the enumeration.
        if (first.is("typedef") && opens_body) {
            const auto& next = tokens_[std::min(at + 1, tokens_.size() - 1)];
            return next.is("struct") || next.is("class") || next.is("union") || next.is("enum") ? kind::type
                                                                                                : kind::alias;
        }
        if (first.is("using")) {
            const auto count = model_.declarations.size();
            read_using(at + 1);
            if (tokens_.front().is("template") && model_.declarations.size() == count + 1) {
                model_.declarations.back().alias_template = true;
            }
            return std::nullopt;
        }
        if (first.is("typedef")) {
            read_declarators(at + 1, kind::alias);
            return std::nullopt;
        }
        if (first.is("concept")) {
            add(at + 1, kind::concept_declaration);
            return std::nullopt;
        }
        // `namespace a = b;`.
        if (first.is("namespace")) {
            if (at + 2 < tokens_.size() && tokens_[at + 2].is("=")) add(at + 1, kind::namespace_node);
            return std::nullopt;
        }
        if (opens_body && is_class_head(at)) {
            if (!first.is("enum") && count < model_.declarations.size() &&
                model_.declarations[count].kind == kind::type) {
                opened_class_ = count;
            }
            return kind::object;
        }
        if (!at_namespace_scope_) return std::nullopt;
        for (const auto* word : {"struct", "class", "union", "enum", "static_assert", "friend",
                                 "return", "inline"}) {
            if (first.is(word) && (!first.is("inline") ||
                                   (at + 1 < tokens_.size() && tokens_[at + 1].is("namespace")))) {
                return std::nullopt;
            }
        }
        if (first.is("extern") && at + 1 < tokens_.size() && tokens_[at + 1].is("\"")) at += 2;
        // A deduction guide's `explicit` or `explicit(b)`.
        if (first.is("explicit")) {
            ++at;
            if (at < tokens_.size() && tokens_[at].is("(")) at = close_of(at) + 1;
        }
        read_function_or_object(at, opens_body);
        return std::nullopt;
    }

    // The class whose body the head last read opens.
    [[nodiscard]] auto opened_class() const -> std::optional<std::size_t> { return opened_class_; }

    // A statement of the body of the class `owner`, ending before its `;`
    // or before the `{` that opens a body: the name and writable parameters
    // of a member function, also an operator function `operator[]`, to
    // `owner.functions`.
    auto read_member(std::vector<cpp1_token> tokens, std::size_t owner) -> void {
        tokens_ = std::move(tokens);
        auto at = skip_attributes(0);
        while (at + 1 < tokens_.size() &&
               (tokens_[at].is("public") || tokens_[at].is("private") ||
                tokens_[at].is("protected")) && tokens_[at + 1].is(":")) {
            at = skip_attributes(at + 2);
        }
        if (at >= tokens_.size()) return;
        // An operator function, `T& operator=(const T&)`: one of a symbol,
        // `operator[]` or `operator*`, to `owner.functions` by that name.
        for (auto part = at; part < tokens_.size() && !tokens_[part].is("("); ++part) {
            if (!tokens_[part].is("operator")) continue;
            auto name = std::string{"operator"};
            auto open = part + 1;
            if (open + 1 < tokens_.size() && tokens_[open].is("(") && tokens_[open + 1].is(")")) {
                name += "()";
                open += 2;
            }
            for (; open < tokens_.size() && !tokens_[open].is("("); ++open) {
                if (tokens_[open].is_word()) return;
                name += tokens_[open].text;
            }
            if (open < tokens_.size() && name != "operator" && !tokens_[at].is("friend")) {
                model_.declarations[owner].functions.push_back({name, writable_parameters(open)});
            }
            return;
        }
        // Past the operand of a `decltype` at `part`, or `part`.
        const auto past_decltype = [&](std::size_t part) {
            return part + 1 < tokens_.size() && tokens_[part].is("decltype") &&
                    tokens_[part + 1].is("(")
                ? close_of(part + 1) : part;
        };
        // The end of the declarator from `begin` outside template arguments
        // and `decltype`: its initializer, size, bit-field width or
        // parameters, or a `,`.
        const auto declarator_end = [&](std::size_t begin) {
            auto angles = 0;
            for (auto part = begin; part < tokens_.size(); ++part) {
                part = past_decltype(part);
                if (part >= tokens_.size()) break;
                const auto& value = tokens_[part];
                if (value.is("<")) ++angles;
                else if (value.is(">")) angles = std::max(0, angles - 1);
                else if (angles == 0 && (value.is(",") || value.is("=") || value.is("{") ||
                                         value.is("[") || value.is(":") || value.is("("))) {
                    return part;
                }
            }
            return tokens_.size();
        };
        auto end = declarator_end(at);
        // A member function, unless a pointer or reference to one, `T (*f)(P)`:
        // its name and writable parameters to `owner.functions`.
        const auto function_pointer = end + 1 < tokens_.size() && tokens_[end].is("(") &&
            (tokens_[end + 1].is("*") || tokens_[end + 1].is("&"));
        if (end < tokens_.size() && tokens_[end].is("(") && !function_pointer) {
            for (const auto* word : {"using", "typedef", "friend", "template", "static_assert",
                                     "~", "concept"}) {
                if (tokens_[at].is(word)) return;
            }
            if (end > at && tokens_[end - 1].is_word()) {
                model_.declarations[owner].functions.push_back(
                    {std::string{tokens_[end - 1].text}, writable_parameters(end)});
            }
            return;
        }
    }

    // The declarators after a class or typedef body, `} x, *p;`.
    auto read_after_body(std::vector<cpp1_token> tokens, kind value) -> void {
        tokens_ = std::move(tokens);
        read_declarators(0, value);
    }

    // The namespace the head `namespace a::b` opens, relative to the
    // enclosing one, or nullopt when the head opens no namespace; empty for
    // an unnamed one. Its names are declarations.
    auto opened_namespace(const std::vector<cpp1_token>& tokens) -> std::optional<std::string> {
        auto at = std::size_t{0};
        if (at < tokens.size() && tokens[at].is("inline")) ++at;
        if (at >= tokens.size() || !tokens[at].is("namespace")) return std::nullopt;
        auto path = std::string{};
        for (++at; at < tokens.size(); ++at) {
            if (tokens[at].is("inline") || tokens[at].is("::")) continue;
            if (!tokens[at].is_word()) return std::nullopt;
            const auto parent = space_.empty() ? path : space_ + (path.empty() ? "" : "::" + path);
            if (tokens[at].text != "std") {
                model_.declarations.push_back({std::string{tokens[at].text},
                    kind::namespace_node, tokens[at].line, at_namespace_scope_, parent});
            }
            path += (path.empty() ? "" : "::") + std::string{tokens[at].text};
        }
        return path;
    }

    // Whether `head` opens an unscoped enumeration's body, whose enumerators
    // the enclosing scope declares: `enum E : int`, `typedef enum { ... } E`.
    static auto opens_unscoped_enum(const std::vector<cpp1_token>& head) -> bool {
        auto at = std::size_t{0};
        if (at < head.size() && head[at].is("typedef")) ++at;
        return at < head.size() && head[at].is("enum") &&
            (at + 1 == head.size() || (!head[at + 1].is("class") && !head[at + 1].is("struct"))) &&
            std::ranges::none_of(head, [](const auto& value) { return value.is("("); });
    }

private:
    cpp1_model& model_;
    std::string space_;
    std::vector<bool> inline_parts_;
    std::string scope_;
    bool at_namespace_scope_;
    std::vector<cpp1_token> tokens_;
    std::optional<std::size_t> opened_class_;

    auto add(std::size_t at, kind value) -> void {
        if (at >= tokens_.size() || !declarable(tokens_[at])) return;
        model_.declarations.push_back({std::string{tokens_[at].text}, value, tokens_[at].line,
                                       at_namespace_scope_, space_});
    }

    // Past a balanced `<...>` at `at`, or `at`.
    auto skip_angles(std::size_t at) const -> std::size_t {
        if (at >= tokens_.size() || !tokens_[at].is("<")) return at;
        auto depth = 0;
        for (; at < tokens_.size(); ++at) {
            if (tokens_[at].is("<")) ++depth;
            else if (tokens_[at].is(">") && --depth == 0) return at + 1;
        }
        return at;
    }

    // Past `[[...]]` and `alignas(...)` at `at`.
    auto skip_attributes(std::size_t at) const -> std::size_t {
        while (at + 1 < tokens_.size()) {
            if (tokens_[at].is("[") && tokens_[at + 1].is("[")) {
                auto end = at + 2;
                while (end + 1 < tokens_.size() && !(tokens_[end].is("]") && tokens_[end + 1].is("]"))) {
                    ++end;
                }
                at = end + 2;
            }
            else if (tokens_[at].is("alignas") && tokens_[at + 1].is("(")) {
                at = close_of(at + 1) + 1;
            }
            else {
                break;
            }
        }
        return at;
    }

    // The `)` or `]` matching the opener at `at`, or the end.
    auto close_of(std::size_t at) const -> std::size_t {
        auto depth = 0;
        for (; at < tokens_.size(); ++at) {
            if (tokens_[at].is("(") || tokens_[at].is("[")) ++depth;
            else if ((tokens_[at].is(")") || tokens_[at].is("]")) && --depth == 0) return at;
        }
        return at;
    }

    // `using X = ...`, `using a::X;`, `using enum E;`; `using namespace n;`
    // is a using-directive.
    auto read_using(std::size_t at) -> void {
        if (at >= tokens_.size()) return;
        if (tokens_[at].is("namespace")) {
            auto target = std::string{};
            for (auto part = at + 1; part < tokens_.size(); ++part) target += tokens_[part].text;
            if (!target.empty()) {
                model_.using_directives.push_back({tokens_[at].line, std::move(target),
                                                   at_namespace_scope_, space_, inline_parts_, scope_});
            }
            return;
        }
        if (at + 1 < tokens_.size() && tokens_[at + 1].is("=")) {
            add(at, kind::alias);
            return;
        }
        if (std::ranges::none_of(tokens_, [](const auto& value) { return value.is("="); })) {
            add(tokens_.size() - 1, kind::using_name);
            auto target = std::string{};
            for (auto part = at; part < tokens_.size(); ++part) {
                if (part > at && tokens_[part].is_word() && tokens_[part - 1].is_word()) target += ' ';
                target += tokens_[part].text;
            }
            model_.using_declarations.push_back({tokens_[at].line, std::move(target),
                                                 at_namespace_scope_, space_, inline_parts_, scope_});
        }
    }

    // The `,` at or after `at` outside brackets and template arguments, or the end.
    auto next_comma(std::size_t at) const -> std::size_t {
        auto depth = 0;
        auto angles = 0;
        for (; at < tokens_.size(); ++at) {
            const auto& value = tokens_[at];
            if (value.is("(") || value.is("[") || value.is("{")) ++depth;
            else if (value.is(")") || value.is("]") || value.is("}")) --depth;
            else if (depth == 0 && value.is("<")) ++angles;
            else if (depth == 0 && value.is(">")) angles = std::max(0, angles - 1);
            else if (depth == 0 && angles == 0 && value.is(",")) return at;
        }
        return at;
    }

    // Each declarator from `at`, separated by `,`, of `typedef T X, *P;` or
    // `} x, y[2];`: the last name before its `(`, `[`, `=` or `{`, or the
    // name of `(*X)(P)`; an object declarator `f(P)` declares a function,
    // and a type declarator other than a name, `*P`, an alias.
    auto read_declarators(std::size_t at, kind value) -> void {
        for (auto begin = at; begin < tokens_.size();) {
            const auto end = next_comma(begin);
            auto name = end;
            for (auto part = begin; part < end; ++part) {
                const auto& token = tokens_[part];
                if (token.is("(") && part + 1 < end &&
                    (tokens_[part + 1].is("*") || tokens_[part + 1].is("&"))) {
                    name = part + 1;
                    while (name < end && (tokens_[name].is("*") || tokens_[name].is("&"))) ++name;
                    break;
                }
                if (token.is("(") || token.is("[") || token.is("=") || token.is("{")) break;
                if (token.is_word()) name = part;
            }
            if (name < end) {
                auto declared = value;
                if (value == kind::object && name + 1 < end && tokens_[name + 1].is("(")) declared = kind::function;
                if (value == kind::type && end - begin != 1) declared = kind::alias;
                add(name, declared);
            }
            begin = end + 1;
        }
    }

    // Whether the head at `at` opens a class's or enumeration's body, after
    // which declarators may follow: `struct X : B`, not `struct X* f()`.
    auto is_class_head(std::size_t at) const -> bool {
        const auto& first = tokens_[at];
        if (!first.is("struct") && !first.is("class") && !first.is("union") &&
            !first.is("enum")) {
            return false;
        }
        auto angles = 0;
        for (auto part = at; part < tokens_.size(); ++part) {
            const auto& value = tokens_[part];
            if (value.is("<")) ++angles;
            else if (value.is(">")) angles = std::max(0, angles - 1);
            else if (value.is("(")) {
                if (angles == 0 && !tokens_[part - 1].is("alignas") &&
                    !tokens_[part - 1].is("__attribute__") && !tokens_[part - 1].is("__declspec")) {
                    return false;
                }
                part = close_of(part);
            }
        }
        return true;
    }

    // The indices of the parameters, opening at `open`, that are non-const
    // lvalue references: an `&` declarator, not `&&`, with no `const` after
    // the last `*` before it, outside brackets, `std::vector<int>& v` or
    // `const char*& p` but not `const std::string& s`.
    auto writable_parameters(std::size_t open) const -> std::vector<std::size_t> {
        auto result = std::vector<std::size_t>{};
        const auto close = close_of(open);
        auto index = std::size_t{0};
        auto constant = false;
        auto depth = 0;
        for (auto part = open + 1; part < close; ++part) {
            const auto& value = tokens_[part];
            if (value.is("<") || value.is("(") || value.is("[") || value.is("{")) ++depth;
            else if (value.is(">") || value.is(")") || value.is("]") || value.is("}")) --depth;
            if (depth != 0) continue;
            if (value.is(",")) {
                ++index;
                constant = false;
            }
            else if (value.is("=")) {
                // A default argument: skip to the next parameter.
                while (part + 1 < close && !(depth == 0 && tokens_[part + 1].is(","))) {
                    const auto& next = tokens_[++part];
                    if (next.is("<") || next.is("(") || next.is("[") || next.is("{")) ++depth;
                    else if (next.is(">") || next.is(")") || next.is("]") || next.is("}")) --depth;
                }
            }
            else if (value.is("const")) {
                constant = true;
            }
            else if (value.is("*")) {
                constant = false;
            }
            else if (value.is("&") && !constant && !tokens_[part - 1].is("&") &&
                     !(part + 1 < close && tokens_[part + 1].is("&")) &&
                     (result.empty() || result.back() != index)) {
                result.push_back(index);
            }
        }
        return result;
    }

    // Each `struct X`, `class X`, `union X` and `enum (class) X` outside a
    // template head that does not qualify `X`.
    auto read_elaborated() -> void {
        for (auto part = std::size_t{0}; part + 1 < tokens_.size(); ++part) {
            if (tokens_[part].is("template")) {
                part = skip_angles(part + 1);
                if (part >= tokens_.size()) return;
            }
            const auto& word = tokens_[part];
            if (!word.is("struct") && !word.is("class") && !word.is("union") && !word.is("enum")) {
                continue;
            }
            auto name = part + 1;
            if (word.is("enum") && name < tokens_.size() &&
                (tokens_[name].is("class") || tokens_[name].is("struct"))) {
                part = name++;
            }
            name = skip_attributes(name);
            if (name < tokens_.size() && (name + 1 == tokens_.size() || !tokens_[name + 1].is("::")) &&
                (name == 0 || !tokens_[name - 1].is("::"))) {
                const auto count = model_.declarations.size();
                add(name, kind::type);
                if (model_.declarations.size() > count) model_.declarations.back().enumeration = word.is("enum");
            }
        }
    }

    // A function `T f(...)` or object `T x = ...;`, `T x;`, `T x[n];` or
    // `T x{...}` at namespace scope, unqualified, after a word.
    auto read_function_or_object(std::size_t at, bool opens_body) -> void {
        auto angles = 0;
        for (auto part = at; part < tokens_.size(); ++part) {
            const auto& value = tokens_[part];
            if (value.is("<")) ++angles;
            else if (value.is(">")) angles = std::max(0, angles - 1);
            if (angles > 0) continue;
            if (value.is("(") || value.is("=") || value.is("[") || value.is(",")) {
                // `T (*x)(P), y;`, unless `T` is a macro.
                if (value.is("(") && part > at && tokens_[part - 1].is_word() &&
                    !model_.macros.contains(tokens_[part - 1].text) && part + 1 < tokens_.size() &&
                    (tokens_[part + 1].is("*") || tokens_[part + 1].is("&"))) {
                    return read_declarators(at, kind::object);
                }
                if (value.is("(")) read_guide(at, part);
                if (value.is("[") && part + 1 < tokens_.size() && tokens_[part + 1].is("[")) return;
                if (value.is("(")) {
                    const auto count = model_.declarations.size();
                    add_named(at, part, kind::function);
                    if (model_.declarations.size() > count) {
                        model_.declarations.back().writable = writable_parameters(part);
                    }
                    return;
                }
                add_named(at, part, kind::object);
                // `T x = 1, *y;`.
                const auto comma = next_comma(part);
                if (comma < tokens_.size()) read_declarators(comma + 1, kind::object);
                return;
            }
        }
        if (opens_body || tokens_.back().is_word()) add_named(at, tokens_.size(), kind::object);
    }

    // The name before `end`, after another word: what `T x` or `T f` declares.
    auto add_named(std::size_t at, std::size_t end, kind value) -> void {
        if (end <= at + 1) return;
        const auto& before = tokens_[end - 2];
        if (before.is("::") || !(before.is_word() || before.is("*") || before.is("&") ||
                                 before.is(">"))) {
            return;
        }
        if (std::none_of(tokens_.begin() + static_cast<std::ptrdiff_t>(at),
                         tokens_.begin() + static_cast<std::ptrdiff_t>(end - 1),
                         [](const auto& token) { return token.is_word(); })) {
            return;
        }
        add(end - 1, value);
    }

    // `box(T) -> box<T>`: a deduction guide for `box`.
    auto read_guide(std::size_t at, std::size_t open) -> void {
        if (open != at + 1 || !tokens_[at].is_word()) return;
        const auto close = close_of(open);
        if (close + 3 < tokens_.size() && tokens_[close + 1].is("-") && tokens_[close + 2].is(">") &&
            tokens_[close + 3].text == tokens_[at].text) {
            model_.deduction_guides.emplace(tokens_[at].text);
        }
    }

    // Whether the macro `name`, through the macros it names, holds `noreturn`.
    auto macro_holds_no_return(std::string_view name, std::set<std::string_view>& seen) const
        -> bool {
        const auto found = model_.macros.find(name);
        if (found == model_.macros.end() || !seen.insert(found->first).second) return false;
        return std::ranges::any_of(found->second.words, [&](const std::string& word) {
            return word == "noreturn" || macro_holds_no_return(word, seen);
        });
    }

    // `[[noreturn]] void f(...)`, also `__attribute__((noreturn))` or a macro
    // that holds `noreturn`: the name before the first `(` after the attribute.
    auto read_no_return() -> void {
        for (auto at = std::size_t{0}; at < tokens_.size(); ++at) {
            auto end = at;
            auto no_return = false;
            if (at + 1 < tokens_.size() && tokens_[at].is("[") && tokens_[at + 1].is("[")) {
                for (end = at + 2;
                     end + 1 < tokens_.size() && !(tokens_[end].is("]") && tokens_[end + 1].is("]"));
                     ++end) {
                    no_return = no_return || tokens_[end].is("noreturn");
                }
                ++end;
            }
            else if (at + 1 < tokens_.size() && tokens_[at].is("__attribute__") &&
                     tokens_[at + 1].is("(")) {
                end = close_of(at + 1);
                no_return = std::any_of(tokens_.begin() + static_cast<std::ptrdiff_t>(at),
                                        tokens_.begin() + static_cast<std::ptrdiff_t>(end),
                                        [](const auto& token) { return token.is("noreturn"); });
            }
            else if (tokens_[at].is_word()) {
                auto seen = std::set<std::string_view>{};
                no_return = macro_holds_no_return(tokens_[at].text, seen);
                if (at + 1 < tokens_.size() && tokens_[at + 1].is("(")) end = close_of(at + 1);
            }
            if (!no_return) continue;
            for (auto open = end + 1; open < tokens_.size(); ++open) {
                if (!tokens_[open].is("(")) continue;
                if (open > 0 && tokens_[open - 1].is_word()) {
                    model_.no_return_functions.emplace(tokens_[open - 1].text);
                }
                break;
            }
            return;
        }
    }
};

// The braces a Cpp1 statement opens: a namespace's, or another's, such as a
// class's, a function's or `extern "C"`'s, which hold no namespace members
// but an `extern "C"` block's.
struct brace_frame final {
    bool namespace_scope = false;
    std::string space;
    // Which namespaces of `space` are inline, and the innermost one that is not.
    std::vector<bool> inline_parts;
    std::string scope;
    // What the declarators after a class or typedef body declare.
    std::optional<kind> declarators;
    // An unscoped enumeration's body, whose enumerators are objects of the
    // enclosing scope.
    bool enumerators = false;
    // A `typedef enum { ... }` body, whose declarators name the enumeration.
    bool typedef_enumeration = false;
    // The declaration of the class whose body it is.
    std::optional<std::size_t> members_of;
};

// Reads the statements of the Cpp1 code lines.
class statement_scanner final {
public:
    explicit statement_scanner(cpp1_model& model) : model_{model} {}

    auto add(cpp1_token value) -> void {
        if (depth_ > 0) {
            if (value.is("(") || value.is("[") || value.is("{")) ++depth_;
            else if (value.is(")") || value.is("]") || value.is("}")) --depth_;
            tokens_.push_back(value);
            return;
        }
        if (value.is(";")) {
            if (const auto owner = members_of(); owner && !after_body_) {
                reader().read_member(tokens_, *owner);
            }
            if (after_body_) {
                const auto count = model_.declarations.size();
                reader().read_after_body(std::exchange(tokens_, {}), *after_body_);
                for (auto index = count; after_enumeration_ && index < model_.declarations.size(); ++index) {
                    model_.declarations[index].enumeration = true;
                }
            }
            else static_cast<void>(reader().read(std::exchange(tokens_, {}), false));
            end_statement();
            return;
        }
        // An initializer's braces are part of its statement.
        if (value.is("(") || value.is("[") || (value.is("{") && initializer_)) {
            ++depth_;
            tokens_.push_back(value);
            return;
        }
        if (value.is("{")) {
            auto head = std::exchange(tokens_, {});
            end_statement();
            if (const auto owner = members_of()) reader().read_member(head, *owner);
            auto inner = reader();
            auto frame = brace_frame{false, space(), inline_parts(), scope(), std::nullopt};
            if (const auto opened = inner.opened_namespace(head)) {
                frame = {at_namespace_scope(), opened->empty() ? space()
                             : space().empty() ? *opened : space() + "::" + *opened,
                         inline_parts(), scope()};
                auto path = space();
                auto is_inline = false;
                for (const auto& part : head) {
                    if (part.is("inline")) is_inline = true;
                    if (!part.is_word() || part.is("inline") || part.is("namespace")) continue;
                    path += (path.empty() ? "" : "::") + std::string{part.text};
                    frame.inline_parts.push_back(is_inline);
                    if (!is_inline) frame.scope = path;
                    is_inline = false;
                }
            }
            else if (head.size() == 2 && head[0].is("extern") && head[1].is("\"")) {
                frame.namespace_scope = at_namespace_scope();
            }
            else {
                frame.enumerators = statement_reader::opens_unscoped_enum(head);
                frame.typedef_enumeration = head.size() > 1 && head[0].is("typedef") && head[1].is("enum");
                frame.declarators = inner.read(std::move(head), true);
                frame.members_of = inner.opened_class();
            }
            frames_.push_back(std::move(frame));
            return;
        }
        if (value.is("}")) {
            auto body = std::exchange(tokens_, {});
            end_statement();
            if (!frames_.empty()) {
                const auto frame = std::move(frames_.back());
                frames_.pop_back();
                after_body_ = frame.declarators;
                after_enumeration_ = frame.typedef_enumeration;
                if (frame.enumerators) reader().read_after_body(std::move(body), kind::object);
            }
            return;
        }
        // Before an initializer, `<` and `>` are a template's brackets; an
        // `=` after a name or `]` outside them begins an initializer, unlike
        // that of a template argument's default or of `operator==`.
        if (value.is("<")) ++angles_;
        else if (value.is(">")) angles_ = std::max(0, angles_ - 1);
        else if (value.is("=") && angles_ == 0 && !tokens_.empty() &&
                 ((tokens_.back().is_word() && !tokens_.back().is("operator")) ||
                  tokens_.back().is("]"))) {
            initializer_ = true;
        }
        tokens_.push_back(value);
    }

    // At a line outside Cpp1 braces, a Cpp2 line or a conditional directive.
    auto reset_frames() -> void { frames_.clear(); }
    // Whether no statement, braces, parentheses or brackets are open.
    [[nodiscard]] auto closed() const -> bool {
        return frames_.empty() && tokens_.empty() && depth_ == 0 && !after_body_;
    }
    auto end_statement() -> void {
        tokens_.clear();
        depth_ = 0;
        angles_ = 0;
        initializer_ = false;
        after_body_.reset();
        after_enumeration_ = false;
    }
    // Each branch of an `#if` group begins with the braces open at the `#if`,
    // and the first one's are open after the `#endif`, as if it were taken.
    auto enter_group() -> void { groups_.push_back({frames_, std::nullopt}); }
    auto next_branch() -> void {
        if (groups_.empty()) return;
        auto& group = groups_.back();
        if (!group.after_first) group.after_first = frames_;
        frames_ = group.at_if;
    }
    auto leave_group() -> void {
        if (groups_.empty()) return;
        if (groups_.back().after_first) frames_ = *groups_.back().after_first;
        groups_.pop_back();
    }

private:
    struct group final {
        std::vector<brace_frame> at_if;
        std::optional<std::vector<brace_frame>> after_first;
    };
    cpp1_model& model_;
    std::vector<cpp1_token> tokens_;
    int depth_ = 0;
    int angles_ = 0;
    bool initializer_ = false;
    // The statement follows a class or typedef body, and declares these.
    std::optional<kind> after_body_;
    bool after_enumeration_ = false;
    std::vector<brace_frame> frames_;
    std::vector<group> groups_;

    auto at_namespace_scope() const -> bool {
        return std::ranges::all_of(frames_, &brace_frame::namespace_scope);
    }
    auto members_of() const -> std::optional<std::size_t> {
        return frames_.empty() ? std::nullopt : frames_.back().members_of;
    }
    auto space() const -> std::string { return frames_.empty() ? std::string{} : frames_.back().space; }
    auto scope() const -> std::string { return frames_.empty() ? std::string{} : frames_.back().scope; }
    auto inline_parts() const -> std::vector<bool> {
        return frames_.empty() ? std::vector<bool>{} : frames_.back().inline_parts;
    }
    auto reader() -> statement_reader {
        return statement_reader{model_, space(), inline_parts(), scope(), at_namespace_scope()};
    }
};

// The text of `line` with its comments blanked, and with its literals too,
// each but its first character, a quote.
struct blanked_line final {
    std::string code;
    std::string bare;
};

auto blank(std::string_view line, detail::line_scanner& scanner) -> blanked_line {
    auto result = blanked_line{std::string(line.size(), ' '), std::string(line.size(), ' ')};
    scanner.scan(line, [&](std::size_t begin, std::size_t end, detail::lexeme_kind found) {
        end = std::min(end, line.size());
        std::copy(line.begin() + static_cast<std::ptrdiff_t>(begin),
                  line.begin() + static_cast<std::ptrdiff_t>(end),
                  result.code.begin() + static_cast<std::ptrdiff_t>(begin));
        if (found == detail::lexeme_kind::none || found == detail::lexeme_kind::number) {
            std::copy(line.begin() + static_cast<std::ptrdiff_t>(begin),
                      line.begin() + static_cast<std::ptrdiff_t>(end),
                      result.bare.begin() + static_cast<std::ptrdiff_t>(begin));
        }
        else {
            result.bare[begin] = '"';
        }
    });
    return result;
}

// The tokens of `text`, a code line with blanked comments and literals.
template<class Add>
auto for_each_token(std::string_view text, std::uint32_t line, const Add& add) -> void {
    for (auto position = std::size_t{0}; position < text.size();) {
        const auto value = text[position];
        if (detail::is_identifier_continue(value)) {
            auto end = position;
            while (end < text.size() && detail::is_identifier_continue(text[end])) ++end;
            if (std::isdigit(static_cast<unsigned char>(value)) == 0) {
                add(cpp1_token{text.substr(position, end - position), line});
            }
            position = end;
        }
        else if (text.substr(position, 2) == "::") {
            add(cpp1_token{text.substr(position, 2), line});
            position += 2;
        }
        else {
            if (std::isspace(static_cast<unsigned char>(value)) == 0) {
                add(cpp1_token{text.substr(position, 1), line});
            }
            ++position;
        }
    }
}

}

auto cpp1_model::line_at(std::uint32_t number) const -> const line* {
    const auto found = std::ranges::lower_bound(lines, number, {}, &line::number);
    return found != lines.end() && found->number == number ? &*found : nullptr;
}

auto read_cpp1_model(const source_text& source) -> cpp1_model {
    auto model = cpp1_model{};
    const auto& lines = source.lines();
    // The blanked text of each Cpp1 line, directive and import.
    auto texts = std::vector<blanked_line>(lines.size());
    {
        auto scanner = detail::line_scanner{};
        for (std::size_t index = 0; index < lines.size(); ++index) {
            const auto& line = lines[index];
            if (line.category == source_category::cpp2) {
                scanner = {};
                continue;
            }
            // Comment lines and raw strings carry the scanner's state.
            texts[index] = blank(line.text, scanner);
        }
    }
    // The macros, by the words of each definition after the macro's name.
    for (std::size_t index = 0; index < lines.size(); ++index) {
        constexpr auto define = std::string_view{"define"};
        if (directive_name(source, index) != define) continue;
        auto text = std::string_view{texts[index].bare};
        const auto offset = text.find(define, lines[index].code_offset);
        if (offset == std::string_view::npos) continue;
        text.remove_prefix(offset + define.size());
        text.remove_prefix(std::min(text.size(), text.find_first_not_of(" \t")));
        auto end = std::size_t{0};
        while (end < text.size() && detail::is_identifier_continue(text[end])) ++end;
        if (end == 0) continue;
        auto& macro = model.macros[std::string{text.substr(0, end)}];
        // Where the definition begins in the first line.
        const auto begin = lines[index].text.size() - text.size() + end;
        for (auto line = index;; ++line) {
            const auto from = line == index ? begin : 0;
            const auto definition = std::string_view{texts[line].bare}.substr(from);
            detail::for_each_word(definition,
                                  [&](std::string_view word) { macro.words.emplace_back(word); });
            detail::for_each_operator_name(std::string_view{texts[line].code}.substr(from),
                [&](std::string name) { macro.operators.push_back(std::move(name)); });
            if (definition.find("##") != std::string_view::npos) macro.pastes = true;
            if (!continues_line(source, line + 1)) break;
        }
    }
    model.regions = find_directive_regions(source);
    auto region_lines = std::set<std::uint32_t>{};
    for (const auto& region : model.regions.regions) {
        region_lines.insert(region.line);
        region_lines.insert(region.closing);
    }
    auto statements = statement_scanner{model};
    for (std::size_t index = 0; index < lines.size(); ++index) {
        const auto& line = lines[index];
        const auto number = static_cast<std::uint32_t>(index + 1);
        if (line.category == source_category::cpp2) {
            statements.end_statement();
            statements.reset_frames();
            continue;
        }
        if (line.category != source_category::cpp1 &&
            line.category != source_category::preprocessor &&
            line.category != source_category::import) {
            continue;
        }
        auto value = cpp1_model::line{number, line.category, std::string{directive_name(source, index)},
                                      line.nested, false};
        value.opaque = line.category == source_category::import ||
            !(continues_line(source, index) ? include_header(line.text)
                                            : include_directive(source, index).header).empty();
        const auto add_operator = [&](std::string name) {
            auto& found = model.operators[std::move(name)];
            if (found.empty() || found.back() != number) found.push_back(number);
        };
        // Each word, and each word and operator name of the definitions of
        // the macros it names.
        auto expanded = std::set<std::string_view>{};
        auto pastes = false;
        const auto add = [&](const auto& self, std::string_view word) -> void {
            auto& found = model.words[std::string{word}];
            if (found.empty() || found.back() != number) found.push_back(number);
            const auto macro = model.macros.find(word);
            if (macro == model.macros.end() || !expanded.insert(macro->first).second) return;
            pastes = pastes || macro->second.pastes;
            for (const auto& name : macro->second.operators) add_operator(name);
            for (const auto& inner : macro->second.words) self(self, inner);
        };
        detail::for_each_word(texts[index].bare, [&](std::string_view word) {
            value.words.emplace_back(word);
            add(add, word);
        });
        detail::for_each_operator_name(texts[index].code, add_operator);
        if (pastes && line.category == source_category::cpp1) value.opaque = true;
        const auto& directive = value.directive;
        if (directive == "define" || directive == "undef" || directive.starts_with("include")) {
            auto& macro = model.macro_lines[number];
            if (!directive.starts_with("include")) {
                detail::for_each_word(texts[index].bare, [&](std::string_view word) {
                    if (macro.empty() && word != "define" && word != "undef") macro = word;
                });
            }
        }
        if (directive == "pragma" && !region_lines.contains(number)) model.pragmas.push_back(number);
        if (directive == "if" || directive == "ifdef" || directive == "ifndef") {
            statements.enter_group();
        }
        else if (directive == "else" || directive.starts_with("elif")) {
            statements.next_branch();
        }
        else if (directive == "endif") {
            statements.leave_group();
        }
        if (line.category == source_category::cpp1) {
            detail::for_each_operator_use(texts[index].bare, [&](std::string name) {
                auto& found = model.operator_uses[std::move(name)];
                if (found.empty() || found.back() != number) found.push_back(number);
            });
            if (!line.nested) statements.reset_frames();
            for_each_token(texts[index].bare, number,
                           [&](cpp1_token token) { statements.add(token); });
            value.closes_statements = statements.closed();
        }
        else if (directive.starts_with("include") || directive == "define" || directive == "undef") {
            value.closes_statements = !line.nested && statements.closed();
        }
        model.lines.push_back(std::move(value));
    }
    // A Cpp1 line that applies a pragma by the `_Pragma` operator, also
    // through a macro, is such a `#pragma` line too.
    for (const auto* word : {"_Pragma", "__pragma"}) {
        const auto found = model.words.find(word);
        if (found == model.words.end()) continue;
        for (const auto line : found->second) {
            if (lines[line - 1].category == source_category::cpp1) model.pragmas.push_back(line);
        }
    }
    std::ranges::sort(model.pragmas);
    return model;
}

}
