#include <cppfrontier/expression.hpp>
#include <cppfrontier/pipeline.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <deque>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

#include "declaration_bindings.hpp"
#include "known_types.hpp"
#include "name_spelling.hpp"
#include "parser_context.hpp"
#include "passing_words.hpp"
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

// `tokens` with a contextual keyword that names a declaration, as `next` in
// `a::next` or `x.next`, taken as an identifier, joined to the name it
// qualifies.
static auto with_keyword_names(const token_list& tokens) -> token_list {
    const auto names = [&](std::size_t at) {
        const auto& value = tokens[at];
        return value.kind == token_kind::keyword && is_contextual_name(value) &&
            value.text != "this" && value.text != "that" && value.text != "true" &&
            value.text != "false" && value.text != "nullptr";
    };
    auto result = token_list{};
    result.reserve(tokens.size());
    for (std::size_t at = 0; at < tokens.size(); ++at) {
        auto value = tokens[at];
        if (value.kind == token_kind::identifier || value.kind == token_kind::keyword) {
            if (names(at) && at > 0 && tokens[at - 1].text == ".") {
                value.kind = token_kind::identifier;
            }
            while (value.kind == token_kind::identifier && at + 2 < tokens.size() &&
                   tokens[at + 1].text == "::" && names(at + 2)) {
                value.text += "::" + tokens[at + 2].text;
                value.span.end = tokens[at + 2].span.end;
                at += 2;
            }
        }
        result.push_back(std::move(value));
    }
    return result;
}

namespace {

// Looks up each identifier token of `section` in the scope model at its
// source position, and each of `texts` at its point, each text's names
// ending at its entry of `ends`. After `.`, a name is a member of the
// object's declared Cpp2 type, or for a call on an object that visibly has
// no such member, a function UFCS calls.
auto resolve_all(const ir_program& program, const scope_model& scopes,
                 const token_list& section, const source_text* source,
                 std::span<const located_text> texts, std::vector<std::size_t>& ends)
    -> std::vector<name_resolution> {
    auto resolved = std::vector<name_resolution>{};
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
        const function_expression::capture* capture = nullptr;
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
            return capture_info{{}, outside, found->second};
        }
        return capture_info{parsed.tokens[first].text, outside, found->second};
    };

    // The types of call receivers without a declared type, deduced when first needed.
    auto types = std::optional<known_types>{};
    auto receiver_types = std::deque<known_type>{};

    // The names in `tokens`, and in the interpolations of its string literals.
    // `outside` is where a capture's tokens are looked up, when they are a capture's.
    const auto resolve = [&](const auto& self, const token_list& written, name_origin origin,
                             std::optional<scope_point> outside = std::nullopt) -> void {
        const auto tokens = with_keyword_names(written);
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
            const auto capture = capture_of(unstarred, value);
            if (object >= 2 && tokens[object - 1].text == ".") {
                const auto dots = object >= 3 && tokens[object - 2].text == "." ? 2u : 1u;
                found = member_of(member_of, object - 1 - dots, unstarred, point);
            }
            else if (capture) {
                found = capture->name.empty() ? nullptr
                                              : scopes.lookup(capture->name, capture->outside);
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
        // The type a construction `T(...)` that ends at `object` constructs.
        const auto constructed = [&](std::size_t object, scope_point point) -> const scope_model::entry* {
            if (tokens[object].text != ")") return nullptr;
            auto depth = std::size_t{0};
            auto open = object;
            for (;; --open) {
                if (tokens[open].text == ")") ++depth;
                else if (tokens[open].text == "(" && --depth == 0) break;
                if (open == 0) return nullptr;
            }
            if (open == 0 || tokens[open - 1].kind != token_kind::identifier ||
                (open >= 2 && (tokens[open - 2].text == "." || tokens[open - 2].text == "::"))) {
                return nullptr;
            }
            const auto* found = scopes.lookup(tokens[open - 1].text, point);
            if (found != nullptr) found = scopes.resolve(*found);
            if (found != nullptr) found = scopes.aliased(*found);
            return found != nullptr && found->kind == scope_model::entry_kind::type ? found : nullptr;
        };
        const auto member_of_object = [&](const auto& self, std::size_t object,
                                          std::string_view name,
                                          scope_point point) -> const scope_model::entry* {
            if (const auto* type = constructed(object, point)) return scopes.member(*type, name);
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
            if (const auto* type = constructed(object, point)) {
                return type->bases.empty() && scopes.member(*type, name) == nullptr;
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

        // The receiver `x` of a call `x.f(args)` that ends at token `object`: a
        // literal, `this`, `that`, a name or a dereference `p*`, possibly in
        // parentheses, or a construction `T(...)`.
        const auto receiver_at = [&](const auto& self, std::size_t object,
                                     scope_point point) -> call_receiver {
            using form = call_receiver::form;
            const auto& value = tokens[object];
            if (object > 0 && tokens[object - 1].text == "::") return {};
            // A member `a.m` of an object of a type declared here, `this.m` and
            // `that.m` included.
            if (object > 0 && tokens[object - 1].text == ".") {
                const auto member = object_type(object, point, member_of_object);
                if (member.entry == nullptr || member.entry->kind != scope_model::entry_kind::object) {
                    return {};
                }
                const auto* type = member.type;
                while (type->kind == type_kind::constant && !type->children.empty()) {
                    type = &type->children.front();
                }
                return {form::object, member.entry, type};
            }
            if (value.kind == token_kind::integer_literal ||
                value.kind == token_kind::character_literal ||
                value.kind == token_kind::string_literal) {
                return {form::literal};
            }
            if (value.text == "this") return {form::this_object};
            if (value.text == "that") return {form::that_object};
            if (value.text == ")") {
                if (const auto* type = constructed(object, point)) {
                    return {form::constructed, type};
                }
                auto depth = std::size_t{0};
                auto open = object;
                for (;; --open) {
                    if (tokens[open].text == ")") ++depth;
                    else if (tokens[open].text == "(" && --depth == 0) break;
                    if (open == 0) return {};
                }
                // `(x)`, not a call; a contextual keyword such as `next` may name
                // a function.
                if (open > 0 && (tokens[open - 1].kind == token_kind::identifier ||
                                 (tokens[open - 1].kind == token_kind::keyword &&
                                  scopes.lookup(tokens[open - 1].text, point) != nullptr) ||
                                 tokens[open - 1].kind == token_kind::pointer_dereference ||
                                 tokens[open - 1].text == ")" || tokens[open - 1].text == "]" ||
                                 tokens[open - 1].text.ends_with('>'))) {
                    return {};
                }
                if (object == open + 2) return self(self, object - 1, point);
                // `((x))` or `(T(...))`: the parentheses hold one receiver.
                if (tokens[object - 1].text != ")") return {};
                auto inner_open = object - 1;
                for (depth = 0;; --inner_open) {
                    if (tokens[inner_open].text == ")") ++depth;
                    else if (tokens[inner_open].text == "(" && --depth == 0) break;
                }
                const auto inner = self(self, object - 1, point);
                const auto whole = inner_open == open + 1 ||
                    (inner_open == open + 2 && inner.kind == form::constructed);
                return whole && (inner.kind == form::object || inner.kind == form::constructed)
                    ? inner : call_receiver{};
            }
            if (value.kind != token_kind::identifier &&
                value.kind != token_kind::pointer_dereference) {
                return {};
            }
            const auto name = std::string_view{value.text};
            const auto stars = name.size() - std::min(name.find_last_not_of('*') + 1, name.size());
            const auto unstarred = name.substr(0, name.size() - stars);
            if (unstarred.find("::") != std::string_view::npos) return {};
            const auto capture = capture_of(unstarred, value);
            const auto* found = capture
                ? (capture->name.empty() ? nullptr : scopes.lookup(capture->name, capture->outside))
                : scopes.lookup(unstarred, point);
            if (found != nullptr) found = scopes.resolve(*found);
            using kind = scope_model::entry_kind;
            if (found == nullptr ||
                (found->kind != kind::object && found->kind != kind::parameter &&
                 found->kind != kind::statement_parameter &&
                 found->kind != kind::template_parameter)) {
                return {};
            }
            const auto unqualified = [](const type_id* type) {
                return type->kind == type_kind::constant && !type->children.empty()
                    ? &type->children.front() : type;
            };
            const auto* type = unqualified(&found->type);
            for (auto depth = std::size_t{0}; depth < stars; ++depth) {
                if (type->kind != type_kind::pointer || type->children.empty()) return {};
                type = unqualified(&type->children.front());
            }
            return {form::object, found, type};
        };
        // The receiver that ends at token `object`, of the type `known_types`
        // finds when it has no declared type: a name, `this`, a member `a.m`,
        // a subscript `a[i]` or a dereference `p*`.
        const auto receiver_of = [&](std::size_t object, scope_point point) -> call_receiver {
            using form = call_receiver::form;
            auto receiver = receiver_at(receiver_at, object, point);
            if (receiver.kind != form::other &&
                (receiver.kind != form::object || !receiver.type->is_wildcard())) {
                return receiver;
            }
            auto first = object;
            for (;;) {
                if (tokens[first].text == "]") {
                    for (auto depth = std::size_t{0};; --first) {
                        if (tokens[first].text == "]") ++depth;
                        else if (tokens[first].text == "[" && --depth == 0) break;
                        if (first == 0) return receiver;
                    }
                    if (first == 0) return receiver;
                    --first;
                    continue;
                }
                if (tokens[first].kind != token_kind::identifier &&
                    tokens[first].kind != token_kind::pointer_dereference &&
                    tokens[first].text != "this" && tokens[first].text != "that") {
                    return receiver;
                }
                if (first < 2 || tokens[first - 1].text != "." || tokens[first - 2].text == ".") break;
                first -= 2;
            }
            if (first > 0 && (tokens[first - 1].text == "." || tokens[first - 1].text == "::")) {
                return receiver;
            }
            auto text = std::string{};
            for (auto at = first; at <= object; ++at) text += tokens[at].text + " ";
            const auto parsed = parse_expression_text(text, program.grammar);
            const auto* root = &parsed.root;
            if (root->kind == expression_kind::sequence && root->children.size() == 1) {
                root = &root->children.front();
            }
            if (!types) types.emplace(program, scopes);
            auto known = types->type_of(parsed, *root, point);
            if (!known) return receiver;
            if (known->type.kind == type_kind::constant && !known->type.children.empty()) {
                known->type = type_id{known->type.children.front()};
            }
            const auto& type = receiver_types.emplace_back(std::move(*known));
            return {form::object, receiver.entry, &type.type, type.point};
        };
        // What the call whose name `f` is at `position`, after `x.`, calls,
        // or nothing when `f` is not called there.
        const auto call_at = [&](std::size_t position, scope_point point) -> member_call {
            const auto& name = tokens[position].text;
            // An identifier, not a qualified name or an operator function's name.
            const auto identifier = std::ranges::all_of(name, [](unsigned char value) {
                return std::isalnum(value) != 0 || value == '_';
            });
            if (!identifier || name == "operator" ||
                position + 1 >= tokens.size()) {
                return {};
            }
            auto open = position + 1;
            const auto templated = tokens[open].text == "<";
            if (templated) {
                auto depth = std::size_t{0};
                for (; open < tokens.size(); ++open) {
                    const std::string_view text = tokens[open].text;
                    if (text == ";" || text == "{" || text == "}") return {};
                    if (text.find_first_not_of('<') == std::string_view::npos) depth += text.size();
                    else if (text.find_first_not_of('>') == std::string_view::npos) {
                        if (text.size() > depth) return {};
                        depth -= text.size();
                        if (depth == 0) break;
                    }
                }
                ++open;
            }
            if (open >= tokens.size() || tokens[open].text != "(") return {};
            auto site = member_call_site{name, templated, receiver_of(position - 2, point)};
            // `f(x, args)`, parsed as `_(args)`.
            site.operands = [&, open] {
                auto text = std::string{"_("};
                auto depth = std::size_t{0};
                for (auto at = open; at < tokens.size(); ++at) {
                    if (tokens[at].text == "(") ++depth;
                    else if (tokens[at].text == ")" && --depth == 0) break;
                    if (at != open) text += tokens[at].text + " ";
                }
                const auto parsed = parse_expression_text(text + ")", program.grammar);
                const auto* call = &parsed.root;
                if (call->kind == expression_kind::sequence && !call->children.empty()) {
                    call = &call->children.front();
                }
                return call->kind == expression_kind::call ? ufcs_operands(parsed.tokens, *call)
                                                           : operand_count{.count = 1};
            };
            return decide_member_call(site, scopes, point);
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

        // Whether the template argument list that opens after the template
        // at `position` closes before a `::`, as that of `u` in `u<int>::f`.
        const auto qualifies = [&](std::size_t position) {
            if (position + 1 >= tokens.size() || tokens[position + 1].text != "<") return false;
            auto depth = std::size_t{0};
            for (auto close = position + 1; close < tokens.size(); ++close) {
                const std::string_view text = tokens[close].text;
                if (text.find_first_not_of('<') == std::string_view::npos) depth += text.size();
                else if (text.find_first_not_of('>') == std::string_view::npos) {
                    if (text.size() > depth) return false;
                    depth -= text.size();
                    if (depth == 0) return close + 1 < tokens.size() && tokens[close + 1].text == "::";
                }
                else if (text == ";" || text == "{" || text == "}") return false;
            }
            return false;
        };

        // A contextual keyword called as a function that lookup finds, as
        // `next(6)`, but not after an operand, as a loop's `next (i++)`.
        const auto called_keyword = [&](std::size_t position) {
            const auto& value = tokens[position];
            if (value.kind != token_kind::keyword || !is_declaration_name(value) ||
                position + 1 >= tokens.size() || tokens[position + 1].text != "(") {
                return false;
            }
            if (position > 0) {
                const auto& before = tokens[position - 1];
                if (before.kind != token_kind::punctuation && before.kind != token_kind::keyword) {
                    return false;
                }
                static constexpr auto operands = std::array<std::string_view, 7>{
                    ")", "]", "this", "that", "true", "false", "nullptr"};
                if (std::ranges::find(operands, before.text) != operands.end()) return false;
            }
            const auto* found = scopes.lookup(value.text, outside ? *outside : scopes.at(value.span.begin));
            return found != nullptr && (found->kind == scope_model::entry_kind::function ||
                                        found->kind == scope_model::entry_kind::object);
        };
        for (auto position = std::size_t{0}; position < tokens.size(); ++position) {
            const auto& value = tokens[position];
            const auto dereference = value.kind == token_kind::pointer_dereference;
            if ((value.kind != token_kind::identifier && !dereference && !called_keyword(position)) ||
                declarations.contains({value.span.begin.line, value.span.begin.column})) {
                continue;
            }
            // A metafunction's name, `value` of `@value`, names no declaration.
            if (position > 0 && tokens[position - 1].text == "@") continue;
            // A passing word before a parameter or argument, as `copy` in
            // `copy __identifier__copy: int`, names nothing.
            if (!value.escaped_identifier && position + 1 < tokens.size() &&
                tokens[position + 1].kind == token_kind::identifier &&
                is_passing_word(value.text)) {
                continue;
            }
            const auto name = std::string_view{value.text}.substr(0, value.text.size() - dereference);
            // A capture `x$` or `(x)$` names what `x` names where its
            // function expression appears.
            if (const auto capture = capture_of(name, value)) {
                const auto* found = capture->name.empty()
                    ? nullptr : scopes.lookup(capture->name, capture->outside);
                resolved.push_back({value.span, std::string{name}, found,
                                    found != nullptr ? scopes.resolve(*found) : nullptr,
                                    name_use::capture, origin, {}, capture->capture,
                                    capture->outside});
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
            // A qualifier finds only a namespace, a type or a template parameter.
            const auto lookup = [&](std::string_view qualified,
                                    bool qualifier = false) -> const scope_model::entry* {
                if (specialized) return *specialization_member(position, qualified, point);
                if (names_nothing) return nullptr;
                const auto spelled = after_scope ? "::" + std::string{qualified}
                                                 : std::string{qualified};
                return qualifier ? scopes.lookup_qualifier(spelled, point)
                                 : scopes.lookup(spelled, point);
            };
            // The `_` of a using-directive's `N::_` names no declaration.
            const auto* found = member ? member_of(position - 1 - dots, name, point)
                : name.ends_with(wildcard_suffix) ? nullptr : lookup(name);
            auto use = member ? name_use::member : name_use::name;
            if (!member && found != nullptr && found->is_template && qualifies(position)) {
                use = name_use::qualifier;
            }
            // A UFCS call `x.f(args)` without a member `f` calls the function
            // `f`, and one on an object whose members are not known may.
            if (found == nullptr && dots == 1 &&
                position + 1 < tokens.size() &&
                (tokens[position + 1].text == "(" || tokens[position + 1].text == "<")) {
                const auto lacks = lacks_member(position - 2, name, point);
                found = scopes.lookup(name, point);
                if (found != nullptr && found->kind != scope_model::entry_kind::function &&
                    found->kind != scope_model::entry_kind::object &&
                    found->kind != scope_model::entry_kind::parameter) {
                    found = nullptr;
                }
                if (found != nullptr) use = lacks ? name_use::ufcs : name_use::maybe_ufcs;
            }
            const auto call = dots == 1 && !dereference ? call_at(position, point) : member_call{};
            // The fallback of a UFCS call names no member function with `this`.
            if (found != nullptr && found->kind == scope_model::entry_kind::function &&
                     (use == name_use::ufcs || use == name_use::maybe_ufcs) &&
                     (call.kind == call_kind::member || call.hidden != nullptr)) {
                found = call.hidden != nullptr && call.hidden->cpp1 == nullptr ? call.hidden : nullptr;
                if (found == nullptr) use = name_use::member;
            }
            if (!call.trait_functions.empty() && (found == nullptr || use == name_use::ufcs || use == name_use::maybe_ufcs)) {
                found = call.trait_functions.front();
                use = name_use::maybe_ufcs;
            }
            const auto* target = found != nullptr ? scopes.resolve(*found) : nullptr;
            auto function_object = false;
            if ((call.kind == call_kind::ufcs || call.kind == call_kind::free) &&
                call.hidden == nullptr && call.trait_functions.empty() && name.find("::") == std::string_view::npos &&
                position + 1 < tokens.size() && tokens[position + 1].text == "(" &&
                !is_fundamental_type_keyword(name)) {
                const auto* callee = scopes.lookup(name, point);
                function_object = callee == nullptr ||
                    scopes.enclosing_namespace(callee->scope) == callee->scope;
            }
            resolved.push_back({value.span, std::string{name}, found, target, use, origin, call,
                                nullptr, {}, function_object});
            // Each qualifier, `a` and `a::b` in `a::b::c`, is looked up as the
            // name is; its reference, at its last component, follows the name's.
            const auto components = qualifier_spans(value, source);
            auto separator = name.find("::", name.starts_with("::") ? 2 : 0);
            for (const auto& span : components) {
                const auto qualifier_name = name.substr(0, separator);
                const auto* qualifier = lookup(qualifier_name, true);
                resolved.push_back({span, std::string{qualifier_name}, qualifier,
                                    qualifier != nullptr ? scopes.resolve(*qualifier) : nullptr,
                                    name_use::qualifier, origin, {}});
                separator = name.find("::", separator + 2);
            }
        }
        for (const auto& value : tokens) {
            if (value.kind != token_kind::string_literal) continue;
            for (const auto& part : parser_detail::interpolation_tokens(value)) {
                self(self, part, name_origin::interpolation, outside);
            }
        }
    };
    resolve(resolve, section, name_origin::token);
    // A capture is evaluated where its function expression appears; the
    // captures are source names, resolved with the section.
    for (const auto& [declaration, parent] : function_expressions) {
        if (!texts.empty()) break;
        const auto* expression = find_function_expression(program.function_expressions,
                                                          declaration->name);
        if (expression == nullptr) continue;
        for (const auto& capture : expression->captures) {
            resolve(resolve, parser_detail::source_tokens(capture.expression), name_origin::capture,
                    scopes.outside(declaration->symbol));
        }
    }
    for (const auto& text : texts) {
        const auto first = resolved.size();
        resolve(resolve, text.tokens, name_origin::token, text.point);
        for (auto index = first; index < resolved.size(); ++index) {
            if (!resolved[index].outside.valid()) resolved[index].outside = text.point;
        }
        ends.push_back(resolved.size());
    }
    return resolved;
}

}

auto resolve_names(const ir_program& program, const scope_model& scopes,
                   const token_list& section, const source_text* source)
    -> std::vector<name_resolution> {
    auto ends = std::vector<std::size_t>{};
    return resolve_all(program, scopes, section, source, {}, ends);
}

auto resolve_names_at(const ir_program& program, const scope_model& scopes,
                      std::span<const located_text> texts, std::vector<std::size_t>& ends)
    -> std::vector<name_resolution> {
    return resolve_all(program, scopes, {}, nullptr, texts, ends);
}

}
