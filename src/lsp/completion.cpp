#include "completion.hpp"
#include "../cpp1_text.hpp"

#include <cppfrontier/pipeline.hpp>
#include <cppfrontier/token.hpp>

#include "../name_spelling.hpp"
#include "../parser_context.hpp"
#include "../passing_words.hpp"
#include "../scope_model.hpp"
#include "definitions.hpp"
#include "source_words.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <iterator>
#include <optional>
#include <ranges>
#include <string_view>
#include <utility>

namespace cppfrontier::lsp {

namespace {

// The column where the expression that ends at 0-based `end` of `line`
// begins: names joined by `.` and `::`, calls and subscripts, a pointer's
// `*` and a capture's `$`.
auto expression_start(std::string_view line, std::size_t end) -> std::size_t {
    auto at = end;
    while (at > 0) {
        const auto last = line[at - 1];
        if (word_character(last) || last == '$' || last == '*') {
            --at;
            continue;
        }
        if (last == ')' || last == ']') {
            const auto open = last == ')' ? '(' : '[';
            auto depth = 0;
            auto index = at;
            while (index > 0) {
                --index;
                if (line[index] == last) ++depth;
                else if (line[index] == open && --depth == 0) break;
            }
            if (depth != 0) break;
            at = index;
            continue;
        }
        if (last == '.' && at >= 2 && line[at - 2] != '.') {
            --at;
            continue;
        }
        if (last == ':' && at >= 2 && line[at - 2] == ':') {
            at -= 2;
            continue;
        }
        break;
    }
    // Not a `*` that multiplies, nor a leading `.`.
    while (at < end && (line[at] == '*' || line[at] == '.' || line[at] == '$')) ++at;
    return at;
}

// A written type without `const`, `&` and template arguments: `std::vector`
// for `const std::vector<int>&`.
auto type_name(std::string_view type) -> std::string {
    auto text = std::string{type};
    for (const auto word : {const_qualifier, std::string_view{" const"}}) {
        for (auto at = text.find(word); at != std::string::npos; at = text.find(word)) text.erase(at, word.size());
    }
    while (!text.empty() && (text.back() == '&' || text.back() == ' ')) text.pop_back();
    if (const auto open = text.find('<'); open != std::string::npos) text.erase(open);
    return text;
}

// Also without its namespaces, by which UFCS completion compares types:
// `string` for `const std::string&`.
auto plain_type_name(std::string_view type) -> std::string {
    return std::string{detail::simple_name(type_name(type))};
}

auto passing_text(const parameter& value) -> std::string {
    return std::string{passing_word(value.passing)} + " ";
}

auto result_text(const ir_declaration& function) -> std::string {
    return function.type.text != "void" ? function.type.text : std::string{};
}

// A Cpp2 function's `(passing type, ...) -> result`, without `this`, as
// completion shows it.
auto signature_of(const ir_declaration& function) -> std::string {
    auto text = std::string{"("};
    for (const auto& value : function.parameters) {
        if (value.name == "this") continue;
        if (text.size() > 1) text += ", ";
        text += passing_text(value) + (value.type.text.empty() ? std::string{"_"} : value.type.text);
    }
    text += ")";
    if (const auto result = result_text(function); !result.empty()) text += " -> " + result;
    return text;
}

// A name found at a position, and the function it is, for signature help.
struct named_item final {
    completion_item item;
    const class_member* member = nullptr;
    const ir_declaration* function = nullptr;
};

// The signature of `value`, called as `name`; `ufcs` when its first
// parameter is the object of the call.
auto signature_of(const named_item& value, const std::string& name, bool ufcs) -> signature {
    if (value.member != nullptr) return signature_with(name, value.member->parameters, value.member->result, 0);
    auto parameters = std::vector<std::string>{};
    for (const auto& parameter : value.function->parameters) {
        if (parameter.name == "this") continue;
        parameters.push_back(passing_text(parameter) + parameter.name + (parameter.is_variadic ? "..." : "") +
                             (parameter.type.text.empty() ? std::string{} : ": " + parameter.type.text));
    }
    return signature_with(name, parameters, result_text(*value.function), ufcs ? 1 : 0);
}

// A call open at a position: its callee's name, or a declaration's type
// `T` in `x: T = (`, and the arguments before the position.
struct open_call final {
    token name;
    // The end of the callee, with its template arguments.
    source_position end;
    std::size_t argument = 0;
};

// The innermost call open at `position` in `source`, read from its tokens,
// since the text need not parse.
auto open_call_at(const source_text& source, source_position position) -> std::optional<open_call> {
    const auto sections = source.cpp2_sections();
    const auto section = std::ranges::find_if(sections, [&](const auto& value) {
        return value.begin_line <= position.line && position.line < value.end_line_exclusive;
    });
    if (section == sections.end()) return std::nullopt;
    auto tokens = tokenize(source, section->begin_line, position.line + 1);
    while (!tokens.empty() && !(tokens.back().span.begin < position)) tokens.pop_back();
    const auto closes = parser_detail::template_argument_closes(tokens);
    struct bracket final {
        std::size_t open = 0;
        std::size_t commas = 0;
    };
    auto open = std::vector<bracket>{};
    for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
        const auto& text = tokens[index].text;
        if (tokens[index].kind != token_kind::punctuation) continue;
        if (text == "<" && closes[index] && *closes[index] < tokens.size()) index = *closes[index];
        else if (detail::is_open_bracket(text)) open.push_back({index});
        else if (detail::is_close_bracket(text)) {
            // A bracket left open ends with the one it is in.
            const auto matching = std::ranges::find_if(open.rbegin(), open.rend(), [&](const bracket& value) {
                return detail::closes(tokens[value.open].text, text);
            });
            if (matching != open.rend()) open.erase(std::prev(matching.base()), open.end());
        }
        else if (text == "," && !open.empty()) ++open.back().commas;
        else if (text == ";") {
            while (!open.empty() && tokens[open.back().open].text != "{") open.pop_back();
        }
    }
    // The name before `end`, past its template arguments.
    const auto name_before = [&](std::size_t end) -> std::optional<std::size_t> {
        if (end == 0) return std::nullopt;
        const auto list = std::ranges::find(closes, std::optional{end - 1});
        if (list != closes.end()) end = static_cast<std::size_t>(list - closes.begin());
        if (end == 0 || !is_cpp2_name(tokens[end - 1])) return std::nullopt;
        return end - 1;
    };
    for (; !open.empty() && tokens[open.back().open].text != "{"; open.pop_back()) {
        const auto [at, commas] = open.back();
        if (tokens[at].text != "(" || at == 0) continue;
        const auto constructs = tokens[at - 1].text == "=";
        const auto end = constructs ? at - 1 : at;
        const auto name = name_before(end);
        if (!name) continue;
        if (constructs) {
            // The type of a declaration: `x: const N::T<U> = (`.
            auto begin = *name;
            while (begin > 1 && tokens[begin - 1].text == "::" && is_cpp2_name(tokens[begin - 2])) begin -= 2;
            if (begin > 0 && tokens[begin - 1].text == "const") --begin;
            if (begin == 0 || tokens[begin - 1].text != ":") continue;
        }
        return open_call{tokens[*name], tokens[end - 1].span.end, commas};
    }
    return std::nullopt;
}

// Whether `name` is one a program does not write: reserved, or the translator's.
auto hidden_name(std::string_view name) -> bool {
    return name.empty() || name.find("__") != std::string_view::npos ||
           (name.size() > 1 && name[0] == '_' && std::isupper(static_cast<unsigned char>(name[1])) != 0) ||
           (name.size() > 1 && name[0] == '_' && std::isdigit(static_cast<unsigned char>(name[1])) != 0) ||
           name.starts_with("operator");
}

// The word being written on a line, and what it asks for.
struct written_word final {
    std::string_view line;
    // The line before the word, and the word up to the position.
    std::string_view before;
    std::string_view prefix;
    // Whether only the functions that the whole word names are asked for,
    // each overload, and the constructors of a type it names.
    bool calls = false;
};

// The names found, each once.
class found_names final {
public:
    explicit found_names(const written_word& word) : word_{word} {}

    auto add(std::string_view label, completion_item::kind of, std::string detail, char rank,
             const class_member* member = nullptr, const ir_declaration* function = nullptr) -> void {
        if (word_.calls ? member == nullptr && function == nullptr
                        : !label.starts_with(word_.prefix) || hidden_name(label)) {
            return;
        }
        if (std::ranges::any_of(items, [&](const named_item& value) {
                return word_.calls ? value.member == member && value.function == function : value.item.label == label;
            })) {
            return;
        }
        items.push_back({{std::string{label}, of, std::move(detail), rank + std::string{label}}, member, function});
    }

    std::vector<named_item> items;

private:
    const written_word& word_;
};

// Finds the names in the last check's text, facts and program, at the place
// of the word in it.
class name_search final {
    using kind = scope_model::entry_kind;

public:
    name_search(const completion_request& request, const written_word& word, found_names& found)
        : checked_{*request.checked}, program_{request.translation->program}, scopes_{program_}, word_{word},
          found_{found} {
        const auto [line, at_end] = line_before(changed_lines(checked_.lines, request.lines), request.position.line);
        const auto text = line_at(checked_.lines, line);
        const auto end = static_cast<std::uint32_t>(text.size() + 1);
        line_ = line;
        unchanged_ = !at_end && text == word.line;
        point_ = scopes_.at(source_position{std::max<std::uint32_t>(line, 1),
            at_end ? end : std::min(static_cast<std::uint32_t>(word.before.size() + 1), end)});
    }

    auto run() -> void {
        if (word_.before.ends_with('.') && !word_.before.ends_with("..")) add_of_object();
        else if (word_.before.ends_with("::")) add_qualified();
        else if (word_.calls) {
            for (const auto* value : scopes_.lookup_overloads(word_.prefix, point_)) add_entry(*value, '0');
        }
        else add_visible();
    }

private:
    // An object whose members are asked for: its type as written, the key of
    // its class, the type declared here, and whether private members count.
    struct object_type final {
        std::string name;
        std::string class_key;
        const scope_model::entry* declared = nullptr;
        bool all = false;
    };

    // After `object.`: the members of its type, and the functions in scope
    // that UFCS calls on it, whose first parameter's type is written as the
    // object's, or is deduced.
    auto add_of_object() -> void {
        const auto dot = word_.before.size() - 1;
        const auto start = expression_start(word_.line, dot);
        const auto object = word_.line.substr(start, dot - start);
        if (object.empty()) return;
        // The last check's fact on an unchanged line, else its names looked up.
        auto type = unchanged_ ? type_by_fact(start, dot) : object_type{};
        if (type.name.empty()) type = type_by_lookup(object);
        if (type.name.empty()) return;
        if (type.declared == nullptr) type.declared = type_entry(type.name);
        // A member of the type the code is in may be private.
        if (const auto* enclosing = scopes_.enclosing_type(point_);
            enclosing != nullptr && enclosing == type.declared) {
            type.all = true;
        }
        add_class(type.class_key, type.declared, type.all, false);
        const auto wanted = plain_type_name(type.name);
        auto candidates = scopes_.visible(point_);
        // And those of the type's namespaces, which argument-dependent lookup finds.
        if (type.declared != nullptr) {
            std::ranges::copy(scopes_.visible({type.declared->scope, scope_point::none}),
                              std::back_inserter(candidates));
        }
        for (const auto* value : candidates) {
            if (value->kind != kind::function || value->has_this ||
                scopes_.kind_of(value->scope) == scope_model::scope_kind::type) {
                continue;
            }
            const auto* declaration = declaration_of(*value);
            if (declaration == nullptr || declaration->parameters.empty()) continue;
            const auto written = plain_type_name(declaration->parameters.front().type.text);
            const auto generic = written.empty() || written == "_" || written == "auto" ||
                std::ranges::any_of(value->template_parameters, [&](const template_parameter& parameter) {
                    return parameter.name == written;
                });
            if (generic || written == wanted) add_entry(*value, '1');
        }
    }

    // The type of the outermost fact that ends at the `.` at 0-based `dot`
    // and begins at `start` or after it.
    [[nodiscard]] auto type_by_fact(std::size_t start, std::size_t dot) const -> object_type {
        const auto end = source_position{line_, static_cast<std::uint32_t>(dot + 1)};
        const fact_entry* outer = nullptr;
        for (const auto& fact : checked_.facts) {
            if (fact.span.end == end && fact.span.begin.line == line_ && fact.span.begin.column >= start + 1 &&
                fact.type && (outer == nullptr || fact.span.begin < outer->span.begin)) {
                outer = &fact;
            }
        }
        return outer != nullptr ? object_type{outer->type->name, outer->type->class_key} : object_type{};
    }

    // The type of `object`, names joined by `.`, or an empty name.
    [[nodiscard]] auto type_by_lookup(std::string_view object) const -> object_type {
        auto result = object_type{};
        auto first = true;
        for (const auto part : std::views::split(object, '.')) {
            const auto name = std::string_view{part.begin(), part.end()};
            if (name.empty() || !std::ranges::all_of(name, word_character)) return {};
            if (first && name == "this") {
                const auto* type = scopes_.enclosing_type(point_);
                if (type == nullptr) return {};
                result = {type->name, class_of_type(*type), type, true};
            }
            else {
                const auto* value = first ? scopes_.lookup(name, point_)
                    : result.declared != nullptr ? scopes_.member(*result.declared, std::string{name}) : nullptr;
                if (value == nullptr || (value->kind != kind::object && value->kind != kind::parameter &&
                                         value->kind != kind::statement_parameter)) {
                    return {};
                }
                const auto* fact = declared_fact(*value);
                result = fact != nullptr && fact->type ? object_type{fact->type->name, fact->type->class_key}
                                                       : object_type{value->type.text, {}};
                result.declared = type_entry(result.name);
            }
            first = false;
        }
        return result;
    }

    // After `qualifier::`: the members of the namespace or type.
    auto add_qualified() -> void {
        const auto end = word_.before.size() - 2;
        const auto start = expression_start(word_.line, end);
        const auto qualifier = word_.line.substr(start, end - start);
        if (qualifier.empty()) {
            // `::name`: the global namespace's names.
            for (const auto* value : scopes_.visible(point_)) {
                if (value->scope == 0) add_entry(*value, '0');
            }
            return;
        }
        const auto* owner = scopes_.lookup_qualifier(qualifier, point_);
        if (owner == nullptr) return;
        if (owner->kind == kind::type) {
            const auto key = class_of_type(*owner);
            if (!key.empty() && checked_.members.contains(key)) {
                add_class(key, nullptr, scopes_.enclosing_type(point_) == owner, true);
                return;
            }
        }
        for (const auto* member : scopes_.members_of(*owner)) {
            if (member->kind != kind::template_parameter) add_entry(*member, '0');
        }
    }

    // The names in scope, innermost first, then the keywords.
    auto add_visible() -> void {
        constexpr auto scope_ranks = std::size_t{10};
        constexpr auto last_scope_rank = std::size_t{8};
        constexpr auto keyword_rank = '9';
        const auto visible = scopes_.visible(point_);
        for (std::size_t index = 0; index < visible.size(); ++index) {
            const auto rank = std::min(index * scope_ranks / visible.size(), last_scope_rank);
            add_entry(*visible[index], static_cast<char>('0' + rank));
        }
        for (const auto keyword : cpp2_keywords()) found_.add(keyword, completion_item::kind::keyword, {}, keyword_rank);
        for (const auto keyword : cpp2_contextual_words) found_.add(keyword, completion_item::kind::keyword, {}, keyword_rank);
    }

    auto add_entry(const scope_model::entry& value, char rank) -> void {
        if (value.name == "this" || value.name == "that") return;
        if (!word_.calls) {
            found_.add(value.name, item_kind(value), detail_of(value), rank);
            return;
        }
        if (value.name != word_.prefix) return;
        if (value.kind == kind::type) add_constructors(value);
        else if (value.kind == kind::function) {
            found_.add(word_.prefix, completion_item::kind::function, {}, rank, nullptr, declaration_of(value));
        }
    }

    // The constructors of the type `value`: those it declares, else those
    // that Clang has, as a metafunction's.
    auto add_constructors(const scope_model::entry& value) -> void {
        const auto* resolved = scopes_.resolve(value);
        const auto* type = resolved != nullptr ? scopes_.aliased(*resolved) : nullptr;
        if (type == nullptr) return;
        const auto all = scopes_.enclosing_type(point_) == type;
        for (const auto* member : scopes_.declared(type->inner, "operator=")) {
            const auto* declaration = declaration_of(*member);
            if (declaration == nullptr || declaration->parameters.empty() ||
                declaration->parameters.front().passing != passing_style::out) {
                continue;
            }
            found_.add(word_.prefix, completion_item::kind::method, {}, '0', nullptr, declaration);
        }
        const auto members = checked_.members.find(class_of_type(*type));
        if (!found_.items.empty() || members == checked_.members.end()) return;
        for (const auto& member : *members->second) {
            if (member.of != class_member::kind::constructor || (!all && !member.is_public)) continue;
            found_.add(word_.prefix, completion_item::kind::method, {}, '0', &member);
        }
    }

    // The members of the class `key`, when they are known, else those of
    // `fallback`, a type declared here; with `all`, also the private ones, and
    // with `statics`, only those that need no object.
    auto add_class(const std::string& key, const scope_model::entry* fallback, bool all, bool statics) -> void {
        if (const auto members = checked_.members.find(key); !key.empty() && members != checked_.members.end()) {
            for (const auto& member : *members->second) {
                if (member.of == class_member::kind::constructor || (word_.calls && member.name != word_.prefix)) {
                    continue;
                }
                if ((!all && !member.is_public) ||
                    (statics && !member.is_static && member.of != class_member::kind::type)) {
                    continue;
                }
                const auto of = member.of == class_member::kind::function ? completion_item::kind::method
                    : member.of == class_member::kind::type             ? completion_item::kind::type
                                                                        : completion_item::kind::field;
                found_.add(member.name, of, member.detail, '0',
                           member.of == class_member::kind::function ? &member : nullptr);
            }
            return;
        }
        if (fallback == nullptr) return;
        for (const auto* member : scopes_.members_of(*fallback)) add_entry(*member, '0');
    }

    [[nodiscard]] auto item_kind(const scope_model::entry& value) const -> completion_item::kind {
        switch (value.kind) {
        case kind::function: return value.has_this ? completion_item::kind::method : completion_item::kind::function;
        case kind::type:
        case kind::concept_declaration: return completion_item::kind::type;
        case kind::namespace_node: return completion_item::kind::namespace_name;
        case kind::template_parameter:
            return value.type.empty() ? completion_item::kind::type_parameter : completion_item::kind::variable;
        case kind::object:
            return scopes_.kind_of(value.scope) == scope_model::scope_kind::type ? completion_item::kind::field
                                                                                  : completion_item::kind::variable;
        default: return completion_item::kind::variable;
        }
    }

    [[nodiscard]] auto detail_of(const scope_model::entry& value) const -> std::string {
        if (value.kind == kind::function) {
            const auto* declaration = declaration_of(value);
            return declaration != nullptr ? signature_of(*declaration) : std::string{};
        }
        if (value.kind != kind::object && value.kind != kind::parameter &&
            value.kind != kind::statement_parameter) {
            return {};
        }
        if (const auto* fact = declared_fact(value); fact != nullptr && fact->type) return fact->type->name;
        return value.type.text;
    }

    [[nodiscard]] auto declaration_of(const scope_model::entry& value) const -> const ir_declaration* {
        return find_declaration(value.included ? program_.included : program_.declarations, value.symbol);
    }

    // The fact of the declaration of `value`: its type.
    [[nodiscard]] auto declared_fact(const scope_model::entry& value) const -> const fact_entry* {
        if (value.included) return nullptr;
        const auto place = name_place(checked_.lines, value.span.begin, value.name);
        const auto fact = std::ranges::find_if(checked_.facts, [&](const fact_entry& entry) {
            return entry.declares && entry.name.begin == place;
        });
        return fact != checked_.facts.end() ? &*fact : nullptr;
    }

    // The type declared here that a type written `type` names at the word.
    [[nodiscard]] auto type_entry(std::string_view type) const -> const scope_model::entry* {
        const auto* value = scopes_.lookup(type_name(type), point_);
        return value != nullptr && value->kind == kind::type ? value : nullptr;
    }

    // The class of a fact entry for a type declared here: a written use's.
    [[nodiscard]] auto class_of_type(const scope_model::entry& value) const -> std::string {
        const auto place = name_place(checked_.lines, value.span.begin, value.name);
        for (const auto& fact : checked_.facts) {
            if (fact.type && !fact.type->class_key.empty() && fact.target && fact.target->path.empty() &&
                name_place(checked_.lines, fact.target->span.begin, value.name) == place) {
                return fact.type->class_key;
            }
        }
        return {};
    }

    const check_result& checked_;
    const ir_program& program_;
    scope_model scopes_;
    const written_word& word_;
    found_names& found_;
    // The word's line in the checked text, whether it is the same there, and
    // the place of the word.
    std::uint32_t line_ = 0;
    bool unchanged_ = false;
    scope_point point_;
};

// The names that may complete the word before the position; with `calls`,
// the functions that the whole word names (`written_word::calls`).
auto names_at(const completion_request& request, bool calls) -> std::vector<named_item> {
    const auto position = request.position;
    const auto line = line_at(request.lines, position.line);
    const auto cursor = std::min<std::size_t>(position.column == 0 ? 0 : position.column - 1, line.size());
    auto begin = cursor;
    while (begin > 0 && word_character(line[begin - 1])) --begin;
    const auto word = written_word{line, line.substr(0, begin), line.substr(begin, cursor - begin), calls};
    // Not in a comment or a string, nor on a Cpp1 line.
    const auto categories = source_text::from_bytes(request.source, request.experiments).lines();
    if (position.line == 0 || position.line > categories.size() ||
        categories[position.line - 1].category != source_category::cpp2 ||
        cpp1_use(line, begin) != word_use::cpp1 || word.before.find("/*") != std::string_view::npos) {
        return {};
    }
    // A declaration's `:`, after which a type is not asked for yet.
    if (!calls && word.before.ends_with(':') && !word.before.ends_with("::")) return {};
    auto found = found_names{word};
    if (word.before.ends_with('@')) {
        for (const auto name : metafunction_names(request.experiments)) {
            found.add(name, completion_item::kind::metafunction, "metafunction", '0');
        }
    }
    else if (request.checked != nullptr && request.translation != nullptr) {
        name_search{request, word, found}.run();
    }
    return std::move(found.items);
}

// The constructors of a type that Cpp2 code does not declare, as a fact of
// the document spells it, for the call `call` of `name`.
auto foreign_constructors(const completion_request& request, const open_call& call, const std::string& name)
    -> std::vector<signature> {
    const auto& checked = *request.checked;
    const auto name_end = call.name.span.end;
    if (call.end.line != name_end.line) return {};
    const auto line = line_at(request.lines, name_end.line);
    const auto begin = expression_start(line, name_end.column - 1 - name.size());
    const auto type = line.substr(begin, call.end.column - 1 - begin);
    const auto fact = std::ranges::find_if(checked.facts, [&](const fact_entry& value) {
        return value.type && value.type->name == type && checked.members.contains(value.type->class_key);
    });
    auto result = std::vector<signature>{};
    if (fact == checked.facts.end()) return result;
    for (const auto& member : *checked.members.at(fact->type->class_key)) {
        if (member.of != class_member::kind::constructor || !member.is_public) continue;
        result.push_back(signature_with(name, member.parameters, {}, 0));
    }
    return result;
}

// The function that the call named in the last check, when the text before
// its arguments is as it was.
auto last_called(const completion_request& request, const open_call& call, const std::string& name)
    -> std::vector<signature> {
    const auto& checked = *request.checked;
    const auto name_end = call.name.span.end;
    const auto [line, at_end] = line_before(changed_lines(checked.lines, request.lines), name_end.line);
    const auto until = name_end.column - 1;
    if (at_end || line_at(checked.lines, line).substr(0, until) !=
                      line_at(request.lines, name_end.line).substr(0, until)) {
        return {};
    }
    const auto at = source_position{line, static_cast<std::uint32_t>(until - name.size() + 1)};
    const auto fact = std::ranges::find_if(checked.facts, [&](const fact_entry& value) {
        return value.called && value.name.begin == at;
    });
    return fact != checked.facts.end() ? std::vector{*fact->called} : std::vector<signature>{};
}

}

auto complete(const completion_request& request) -> std::vector<completion_item> {
    auto result = std::vector<completion_item>{};
    for (auto& value : names_at(request, false)) result.push_back(std::move(value.item));
    return result;
}

auto signatures(const completion_request& request) -> signature_response {
    auto result = signature_response{};
    if (request.checked == nullptr) return result;
    const auto call = open_call_at(source_text::from_bytes(request.source, request.experiments), request.position);
    if (!call) return result;
    result.argument = call->argument;
    const auto name = unqualified(call->name.text);
    auto at_name = request;
    at_name.position = call->name.span.end;
    for (const auto& value : names_at(at_name, true)) {
        result.signatures.push_back(signature_of(value, name, value.item.sort.starts_with('1')));
    }
    if (result.signatures.empty()) result.signatures = foreign_constructors(request, *call, name);
    if (result.signatures.empty()) result.signatures = last_called(request, *call, name);
    const auto takes = std::ranges::find_if(result.signatures, [&](const signature& value) {
        return value.variadic || result.argument < value.parameters.size();
    });
    if (takes != result.signatures.end()) {
        result.active = static_cast<std::size_t>(takes - result.signatures.begin());
    }
    return result;
}

}
