#include <cppfrontier/expression.hpp>
#include <cppfrontier/pipeline.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

#include "parser_context.hpp"
#include "scope_model.hpp"

namespace cppfrontier {

namespace {

// The type a declared type names for member lookup: `T` in `const T` or `T<int>`.
auto named_type(const type_id& declared) -> std::string {
    const auto* type = &declared;
    while (type->kind == type_kind::constant) type = &type->children.front();
    if (type->kind != type_kind::name) return {};
    auto result = std::string{type->is_global ? "::" : ""};
    for (const auto& component : type->components) {
        if (&component != &type->components.front()) result += "::";
        result += component.identifier;
    }
    return result;
}

}

// The span of each component of the qualified name `value` but the last, as
// `a` and `b` in `a::b::c`, which spaces, comments and escaped names
// may separate; none when they are not found.
auto qualifier_spans(const token& value, const source_text* source) -> std::vector<source_span> {
    auto components = std::size_t{0};
    for (auto at = value.text.find("::"); at != std::string::npos; at = value.text.find("::", at + 2)) {
        ++components;
    }
    if (value.text.starts_with("::")) --components;
    if (components == 0) return {};
    const auto text = source != nullptr ? source->text_between(value.span.begin, value.span.end)
        : value.span.begin.line == value.span.end.line &&
              value.span.end.column - value.span.begin.column == value.text.size()
        ? value.text : std::string{};
    auto result = std::vector<source_span>{};
    auto position = value.span.begin;
    const auto advance = [&](std::size_t& at) {
        if (text[at] == '\n') position = {position.line + 1, 1};
        else ++position.column;
        ++at;
    };
    for (auto at = std::size_t{0}; at < text.size();) {
        if (text.compare(at, 2, "//") == 0) {
            while (at < text.size() && text[at] != '\n') advance(at);
        }
        else if (text.compare(at, 2, "/*") == 0) {
            while (at < text.size() && text.compare(at, 2, "*/") != 0) advance(at);
            if (at < text.size()) { advance(at); advance(at); }
        }
        else if (std::isalnum(static_cast<unsigned char>(text[at])) != 0 || text[at] == '_') {
            const auto begin = position;
            while (at < text.size() &&
                   (std::isalnum(static_cast<unsigned char>(text[at])) != 0 || text[at] == '_')) {
                advance(at);
            }
            result.push_back({begin, position});
        }
        else {
            advance(at);
        }
    }
    if (result.size() != components + 1) return {};
    result.pop_back();
    return result;
}

// Looks up each identifier token in the scope model at its source position.
// After `.`, a name is a member of the object's declared Cpp2 type, or for a
// call on an object that visibly has no such member, a function UFCS calls.
auto resolve_symbols(const ir_program& program, const scope_model& scopes,
                     const token_list& section, const source_text* source)
    -> std::vector<symbol_reference> {
    auto references = std::vector<symbol_reference>{};
    auto declarations = std::set<std::pair<std::uint32_t, std::uint32_t>>{};
    for (const auto& value : program.symbols) {
        if (value.id != invalid_symbol && !value.name.empty()) {
            declarations.emplace(value.span.begin.line, value.span.begin.column);
        }
    }
    const auto key = [](source_position position) {
        return std::pair{position.line, position.column};
    };
    const auto contains = [&](const ir_declaration& declaration, const source_span& span) {
        return key(declaration.span.begin) <= key(span.begin) &&
            key(span.end) <= key(declaration.span.end);
    };
    // The function expressions in source order, each with the innermost one
    // enclosing it, if any.
    constexpr auto none = std::size_t(-1);
    struct located final {
        const ir_declaration* declaration;
        std::size_t parent;
    };
    auto function_expressions = std::vector<located>{};
    for (const auto& declaration : program.declarations) {
        if (is_function_expression_name(declaration.name)) {
            function_expressions.push_back({&declaration, none});
        }
    }
    std::ranges::stable_sort(function_expressions, [&](const auto& left, const auto& right) {
        return key(left.declaration->span.begin) != key(right.declaration->span.begin)
            ? key(left.declaration->span.begin) < key(right.declaration->span.begin)
            : key(right.declaration->span.end) < key(left.declaration->span.end);
    });
    {
        auto open = std::vector<std::size_t>{};
        for (auto index = std::size_t{0}; index < function_expressions.size(); ++index) {
            auto& current = function_expressions[index];
            while (!open.empty() &&
                   !contains(*function_expressions[open.back()].declaration, current.declaration->span)) {
                open.pop_back();
            }
            if (!open.empty()) current.parent = open.back();
            open.push_back(index);
        }
    }
    // The first capture of each name, of each function expression found.
    auto capture_names = std::unordered_map<const function_expression*,
        std::unordered_map<std::string_view, const function_expression::capture*>>{};
    // A capture `x$` reads as its name `_N` in the innermost function expression
    // containing it: the name of the captured expression, `x` or one in
    // grouping parentheses `(x)`, empty for a longer expression, such as `p*$` or
    // `v.size()$`, and where that expression appears.
    struct capture_info final {
        std::string_view name;
        scope_point outside;
    };
    const auto capture_of = [&](std::string_view name,
                                const token& value) -> std::optional<capture_info> {
        if (name.size() < 2 || name.front() != '_' ||
            name.find_first_not_of("0123456789", 1) != std::string_view::npos) {
            return std::nullopt;
        }
        // The last function expression beginning at or before `value`, then
        // the ones enclosing it.
        auto at = std::upper_bound(function_expressions.begin(), function_expressions.end(),
            key(value.span.begin), [&](const auto& position, const auto& candidate) {
                return position < key(candidate.declaration->span.begin);
            });
        if (at == function_expressions.begin()) return std::nullopt;
        const ir_declaration* innermost = nullptr;
        for (auto index = static_cast<std::size_t>(at - function_expressions.begin()) - 1;
             index != none; index = function_expressions[index].parent) {
            if (contains(*function_expressions[index].declaration, value.span)) {
                innermost = function_expressions[index].declaration;
                break;
            }
        }
        if (innermost == nullptr) return std::nullopt;
        const auto* expression = find_function_expression(program.function_expressions,
                                                          innermost->name);
        if (expression == nullptr) return std::nullopt;
        auto [names, added] = capture_names.try_emplace(expression);
        if (added) {
            for (const auto& capture : expression->captures) {
                names->second.try_emplace(capture.name, &capture);
            }
        }
        const auto found = names->second.find(name);
        if (found == names->second.end()) return std::nullopt;
        const auto& parsed = found->second->expression.tree();
        auto first = std::size_t{0};
        auto last = parsed.tokens.size();
        while (last - first > 2 && parsed.tokens[first].text == "(" &&
               parsed.tokens[last - 1].text == ")") {
            ++first;
            --last;
        }
        const auto outside = scopes.outside(innermost->symbol);
        if (last - first != 1 || parsed.tokens[first].kind != expression_token_kind::identifier) {
            return capture_info{{}, outside};
        }
        return capture_info{parsed.tokens[first].text, outside};
    };
    // What a capture `x$` or `(x)$` names: what `x` names where its function
    // expression appears.
    const auto captured = [&](std::string_view name,
                              const token& value) -> const scope_model::entry* {
        const auto capture = capture_of(name, value);
        return capture && !capture->name.empty() ? scopes.lookup(capture->name, capture->outside)
                                                 : nullptr;
    };

    // The names in `tokens`, and in the interpolations of its string literals.
    // `outside` is where a capture's tokens are looked up, when they are a capture's.
    const auto resolve = [&](const auto& self, const token_list& tokens,
                             std::optional<scope_point> outside = std::nullopt) -> void {
        // The object at `object`, a name or a dereference `p*`, possibly a
        // member `a.name` or `a..name` of another, which `member_of` finds,
        // and its declared type, the pointee's for a dereference.
        struct object_info final {
            const scope_model::entry* entry = nullptr;
            const type_id* type = nullptr;
        };
        const auto object_type = [&](std::size_t object, scope_point point,
                                     const auto& member_of) -> object_info {
            const auto& value = tokens[object];
            if (value.kind != token_kind::identifier &&
                value.kind != token_kind::pointer_dereference) {
                return {};
            }
            const auto name = std::string_view{value.text};
            const auto stars = name.size() - std::min(name.find_last_not_of('*') + 1, name.size());
            const auto unstarred = name.substr(0, name.size() - stars);
            const auto* found = static_cast<const scope_model::entry*>(nullptr);
            if (object > 0 && tokens[object - 1].text == "::") return {};
            if (object >= 2 && tokens[object - 1].text == ".") {
                const auto dots = object >= 3 && tokens[object - 2].text == "." ? 2u : 1u;
                found = member_of(member_of, object - 1 - dots, unstarred, point);
            }
            else {
                found = scopes.lookup(unstarred, point);
            }
            if (found == nullptr) return {};
            const auto* type = &found->type;
            for (auto depth = std::size_t{0}; depth < stars; ++depth) {
                while (type->kind == type_kind::constant) type = &type->children.front();
                if (type->kind != type_kind::pointer) return {};
                type = &type->children.front();
            }
            return {found, type};
        };
        // The Cpp2 type that the object's declared type names, where the object is declared.
        const auto named_entry = [&](const object_info& object) -> const scope_model::entry* {
            const auto type_name = named_type(*object.type);
            if (type_name.empty()) return nullptr;
            const auto* type = scopes.lookup(type_name, {object.entry->scope, object.entry->ordinal});
            if (type == nullptr) return nullptr;
            type = scopes.resolve(*type);
            return type->kind == scope_model::entry_kind::type ? type : nullptr;
        };
        const auto member_of_object = [&](const auto& self, std::size_t object,
                                          std::string_view name,
                                          scope_point point) -> const scope_model::entry* {
            const auto capture = capture_of(tokens[object].text, tokens[object]);
            const auto object_name = capture ? capture->name : std::string_view{tokens[object].text};
            if (object_name == "this" || object_name == "that") {
                const auto* type = scopes.enclosing_type(capture ? capture->outside : point);
                return type == nullptr ? nullptr : scopes.member(*type, name);
            }
            const auto declared = object_type(object, point, self);
            const auto* type = declared.entry != nullptr ? named_entry(declared) : nullptr;
            return type != nullptr ? scopes.member(*type, name) : nullptr;
        };
        const auto member_of = [&](std::size_t object, std::string_view name, scope_point point) {
            return member_of_object(member_of_object, object, name, point);
        };
        // Whether the object before the `.` at `object + 1` visibly has no member
        // `name`: a literal, an object of fundamental type, or one of a type
        // declared here without bases, or `this` or `that` in one, without such a member.
        const auto lacks_member = [&](std::size_t object, std::string_view name,
                                      scope_point point) {
            if (object > 0 && (tokens[object - 1].text == "." || tokens[object - 1].text == "::")) {
                return false;
            }
            const auto& value = tokens[object];
            if (value.kind == token_kind::integer_literal ||
                value.kind == token_kind::character_literal) {
                return true;
            }
            if (value.text == "this" || value.text == "that") {
                const auto* type = scopes.enclosing_type(point);
                return type != nullptr && type->bases.empty() && scopes.member(*type, name) == nullptr;
            }
            const auto declared = object_type(object, point, member_of_object);
            if (declared.entry == nullptr) return false;
            if (declared.type->kind == type_kind::fundamental) return true;
            const auto* type = named_entry(declared);
            return type != nullptr && type->alias.empty() &&
                type->bases.empty() && scopes.member(*type, name) == nullptr;
        };

        // The member `name`, which may be qualified, of the template whose
        // argument list closes before the `::` at `position - 1`, as `f` in
        // `M::u<int>::f` (null when it is not found there), or nothing when no
        // template argument list closes there.
        const auto specialization_member = [&](std::size_t position, std::string_view name,
                                               scope_point point)
            -> std::optional<const scope_model::entry*> {
            auto depth = std::size_t{0};
            auto open = position - 1;
            do {
                const std::string_view text = tokens[--open].text;
                if (text.find_first_not_of('>') == std::string_view::npos) depth += text.size();
                else if (text.find_first_not_of('<') == std::string_view::npos) {
                    if (text.size() > depth) return std::nullopt;
                    depth -= text.size();
                }
            } while (depth != 0 && open != 0);
            if (depth != 0 || open == 0 || tokens[open - 1].kind != token_kind::identifier) {
                return std::nullopt;
            }
            const auto* found = scopes.lookup(tokens[open - 1].text, point);
            for (std::size_t begin = 0; found != nullptr && begin < name.size();) {
                const auto end = std::min(name.find("::", begin), name.size());
                found = scopes.member(*scopes.resolve(*found), name.substr(begin, end - begin));
                begin = end + 2;
            }
            return found;
        };

        for (auto position = std::size_t{0}; position < tokens.size(); ++position) {
            const auto& value = tokens[position];
            const auto dereference = value.kind == token_kind::pointer_dereference;
            if ((value.kind != token_kind::identifier && !dereference) ||
                declarations.contains({value.span.begin.line, value.span.begin.column})) {
                continue;
            }
            // A passing word before a parameter or argument, as `copy` in
            // `copy __identifier__copy: int`, names nothing.
            static constexpr auto passing_words = std::array<std::string_view, 8>{
                "in", "copy", "inout", "out", "move", "forward", "in_ref", "forward_ref"};
            if (!value.escaped_identifier && position + 1 < tokens.size() &&
                tokens[position + 1].kind == token_kind::identifier &&
                std::ranges::find(passing_words, value.text) != passing_words.end()) {
                continue;
            }
            const auto name = std::string_view{value.text}.substr(0, value.text.size() - dereference);
            if (const auto* found = captured(name, value)) {
                if (const auto* resolved = scopes.resolve(*found); resolved->symbol != invalid_symbol) {
                    references.push_back({resolved->symbol, value.span});
                }
                continue;
            }
            const auto point = outside ? *outside : scopes.at(value.span.begin);
            // `x.name`, or `x..name`, whose two dots are two tokens.
            const auto dots = position >= 2 && tokens[position - 1].text == "."
                ? (position >= 3 && tokens[position - 2].text == "." ? 2u : 1u) : 0u;
            const auto member = dots != 0;
            const auto specialized = !member && position >= 2 &&
                    tokens[position - 1].text == "::" &&
                    tokens[position - 2].text.find_first_not_of('>') == std::string::npos
                ? specialization_member(position, name, point)
                : std::nullopt;
            // After a `::` that follows no template argument list, a name is at
            // file scope, as `x` in `::x`, unless the `::` follows `decltype(...)`.
            const auto after_scope = !member && !specialized && position >= 1 &&
                tokens[position - 1].text == "::";
            const auto names_nothing = after_scope && position >= 2 && tokens[position - 2].text == ")";
            const auto lookup = [&](std::string_view qualified) -> const scope_model::entry* {
                if (specialized) return *specialization_member(position, qualified, point);
                if (names_nothing) return nullptr;
                if (after_scope) return scopes.lookup("::" + std::string{qualified}, point);
                return scopes.lookup(qualified, point);
            };
            const auto* found = member ? member_of(position - 1 - dots, name, point) : lookup(name);
            // A UFCS call `x.f(args)` without a member `f` calls the function `f`.
            if (found == nullptr && dots == 1 &&
                position + 1 < tokens.size() &&
                (tokens[position + 1].text == "(" || tokens[position + 1].text == "<") &&
                lacks_member(position - 2, name, point)) {
                found = scopes.lookup(name, point);
                if (found != nullptr && found->kind != scope_model::entry_kind::function &&
                    found->kind != scope_model::entry_kind::object &&
                    found->kind != scope_model::entry_kind::parameter) {
                    found = nullptr;
                }
            }
            if (found != nullptr) found = scopes.resolve(*found);
            if (found != nullptr && found->symbol != invalid_symbol) {
                references.push_back({found->symbol, value.span});
            }
            // Each qualifier, `a` and `a::b` in `a::b::c`, is looked up as the
            // name is; its reference, at its last component, follows the name's.
            const auto components = qualifier_spans(value, source);
            auto separator = name.find("::", name.starts_with("::") ? 2 : 0);
            for (const auto& span : components) {
                const auto* qualifier = lookup(name.substr(0, separator));
                if (qualifier != nullptr) qualifier = scopes.resolve(*qualifier);
                if (qualifier != nullptr && qualifier->symbol != invalid_symbol) {
                    references.push_back({qualifier->symbol, span});
                }
                separator = name.find("::", separator + 2);
            }
        }
        for (const auto& value : tokens) {
            if (value.kind != token_kind::string_literal) continue;
            for (const auto& part : parser_detail::interpolation_tokens(value)) self(self, part, outside);
        }
    };
    resolve(resolve, section);
    // A capture is evaluated where its function expression appears.
    for (const auto& [declaration, parent] : function_expressions) {
        const auto* expression = find_function_expression(program.function_expressions,
                                                          declaration->name);
        if (expression == nullptr) continue;
        for (const auto& capture : expression->captures) {
            resolve(resolve, parser_detail::source_tokens(capture.expression),
                    scopes.outside(declaration->symbol));
        }
    }
    return references;
}

}
