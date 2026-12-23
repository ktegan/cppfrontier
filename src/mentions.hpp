#pragma once

#include <cppfrontier/expression.hpp>
#include <cppfrontier/ir.hpp>

#include <algorithm>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "cpp1_expression_renderer.hpp"
#include "scope_model.hpp"

namespace cppfrontier {

// A single-token name.
inline auto is_single_name(const expression& node) -> bool {
    return node.kind == expression_kind::name && node.last == node.first + 1;
}

// The spelling of a name up to its first template argument list, as `N::f`
// for `N::f<T>` and `operator<` for `operator< <T>`; empty for another expression.
inline auto name_spelling(const expression_text& text, const expression& node) -> std::string {
    auto result = std::string{};
    if (node.kind != expression_kind::name) return result;
    for (auto index = node.first; index < node.last; ++index) {
        if (text.tokens[index].text == "<" &&
            (index == node.first || text.tokens[index - 1].text != "operator")) {
            break;
        }
        result += text.tokens[index].text;
    }
    return result;
}

// Whether `node` names a member: a single-token name, or an operator name such
// as `operator+=` or `operator()`.
inline auto is_member_name(const expression_text& text, const expression& node) -> bool {
    return is_single_name(node) ||
        (node.kind == expression_kind::name && text.tokens[node.first].text == "operator");
}

// The expression a text consists of, ignoring a trailing `;` and grouping
// parentheses `(x)`, or null. A pack expansion `(xs...)` is a list.
inline auto whole_expression(const expression_text& text) -> const expression* {
    const auto& tokens = text.tokens;
    const auto end = !tokens.empty() && tokens.back().text == ";" ? tokens.size() - 1
                                                                   : tokens.size();
    const auto& children = text.root.children;
    if (children.size() != 1 || children.front().first != 0 || children.front().last != end) {
        return nullptr;
    }
    return &ungrouped(tokens, children.front());
}

// The function expression that the default of a deduced parameter is, as in
// `f := :(x) = x;`, whose closure type the parameter's type defaults to, or
// empty.
inline auto closure_default(const parameter& value) -> std::string_view {
    if (value.default_value.empty() || !value.type.is_wildcard() || value.is_variadic ||
        value.passing == passing_style::out) {
        return {};
    }
    const auto& text = value.default_value.tree();
    const auto* whole = whole_expression(text);
    if (whole == nullptr || !is_single_name(*whole) ||
        !is_function_expression_name(text.tokens[whole->first].text)) {
        return {};
    }
    return text.tokens[whole->first].text;
}

// Whether child `index` of `node` is in a compile-time context, where a
// mention is not a use: a template argument, a part of a requires-expression,
// or an operand of `decltype`, `sizeof`, `sizeof...`, `alignof` or `noexcept`.
// `typeid` evaluates a polymorphic glvalue operand, so its operand is a use.
inline auto compile_time_child(const expression_text& text, const expression& node,
                               std::size_t index) -> bool {
    if (node.kind == expression_kind::name || node.kind == expression_kind::requires_expression) {
        return true;
    }
    if (node.kind != expression_kind::call || index == 0) return false;
    const auto& callee = node.children.front();
    const auto pack = callee.kind == expression_kind::postfix &&
        text.tokens[callee.op].text == "...";
    const auto& operator_name = pack ? callee.children.front() : callee;
    if (!is_single_name(operator_name)) return false;
    const auto& name = text.tokens[operator_name.first].text;
    return name == "sizeof" || (!pack && (name == "decltype" || name == "alignof" ||
                                          name == "noexcept"));
}

// The local that the name `name`, written at token `index` of `text`, names
// there when `text` itself declares it: a name that an inspect alternative or
// a for-comprehension binds, or a pattern test of a condition; null when it
// names another, or `text` does not know where it is written.
inline auto text_binding(const expression_text& text, std::size_t index, std::string_view name,
                         const scope_model& scopes) -> const scope_model::entry* {
    if (text.tokens.empty()) return nullptr;
    const auto* rewritten = text.rewritten_at(index);
    const auto at = rewritten != nullptr ? std::optional{rewritten->span.begin}
                                         : text.position_of(index);
    const auto first = text.position_of(0);
    const auto last = text.position_of(text.tokens.size() - 1);
    if (!at || !first || !last) return nullptr;
    const auto* found = scopes.lookup(name, scopes.at(*at));
    if (found == nullptr) return nullptr;
    const auto* declaring = found->declaring_statement;
    const auto tested = declaring != nullptr && found->declared_parameter == nullptr &&
        (declaring->is<statement::if_form>() || declaring->is<statement::loop_form>());
    const auto before = [](source_position left, source_position right) {
        return left.line < right.line || (left.line == right.line && left.column < right.column);
    };
    return (found->is_expression_binding || tested) && !before(found->span.begin, *first) &&
            !before(*last, found->span.begin)
        ? found : nullptr;
}

enum class mention_role : std::uint8_t {
    read,
    moved,     // `move name` as a whole argument
    assigned,  // `name = value`
    out,       // `out name` as a whole argument
};

// A name that an expression text mentions: the leading identifier of an
// unqualified name, or the function name of a UFCS call `x.f()`; other
// member names are not mentions. String interpolations are texts of their
// own, and with `expressions` the captures of a function expression are
// mentioned where it appears.
struct mention final {
    // The text holding the mention, and its token there.
    const expression_text* text = nullptr;
    std::size_t token = 0;
    // Token indices from the outermost text, as `last_use::path`.
    std::vector<std::size_t> path;
    mention_role role = mention_role::read;
    // In a compile-time context, where a mention is not a use.
    bool compile_time = false;
    // Inside a fold, the operand of a pack expansion `x...` or the guard or
    // value of a for-comprehension, where it may be evaluated more than once.
    bool expanded = false;
    // The function name of a UFCS call `x.f()`.
    bool function_name = false;
    // In the capture of a function expression, `x$`, which it initializes:
    // the capture's text.
    const parsed_expression* capture = nullptr;
    // A whole argument of `call`, as its child `argument`; the object of a
    // UFCS call is argument 0. A typed value `:T = x` and an assignment
    // `v = x` call a constructor or assignment, and an operator expression
    // `a + b`, `-a` or `a[i]` an operator function, with `a` as argument 0. With `spread`, the argument
    // is `name...`, which passes any number of arguments from there.
    const expression* call = nullptr;
    std::size_t argument = 0;
    bool spread = false;
    // In the subject of a pattern test that binds,
    // which its bindings refer to.
    bool subject = false;
    // The inspect expressions whose alternative's value holds the mention,
    // each with that alternative, outermost first.
    std::vector<std::pair<const expression*, const expression*>> alternatives;
    // The innermost inspect expression whose subject holds the mention.
    const expression* subject_of = nullptr;
    // The inspect expressions whose alternative's pattern or guard holds the
    // mention, outermost first.
    std::vector<const expression*> tests;
    // The call whose callee is this unqualified name, `f()`.
    const expression* callee_of = nullptr;
    // In the operand of a postfix `&`, `++` or `--`, which may refer into
    // it through a call or an `as` cast, as `o.value()&` does, or in an
    // assignment target; neither is moved.
    bool operand = false;
    // The call a member path `x.m` holding the mention is a whole argument
    // of, as its child `member_argument`.
    const expression* member_call = nullptr;
    std::size_t member_argument = 0;
    // That member path, the argument.
    const expression* member_path = nullptr;
    // In the operand of a postfix `&`, whose address may outlive the mention.
    bool addressed = false;

    [[nodiscard]] auto name() const -> const std::string& { return text->tokens[token].text; }
};

// Calls `visit` with each mention in `text`, in token order. A name that
// `text` binds (`text_binding`) is not a mention, except with `with_bindings`,
// after it is bound.
template<class Visit>
auto for_each_mention(const expression_text& text, const scope_model& scopes, const Visit& visit,
                      const std::vector<function_expression>* expressions = nullptr,
                      const std::vector<std::size_t>& prefix = {}, bool compile_time = false,
                      bool expanded = false, const parsed_expression* capture = nullptr,
                      bool with_bindings = false)
    -> void {
    const auto& tokens = text.tokens;
    struct context final {
        bool compile_time = false;
        bool expanded = false;
        mention_role role = mention_role::read;
        // The call this node is a whole argument of.
        const expression* call = nullptr;
        std::size_t argument = 0;
        bool spread = false;
        // The call this node is the callee of.
        const expression* callee_of = nullptr;
        // The call a member path holding this node is a whole argument of.
        const expression* member_call = nullptr;
        std::size_t member_argument = 0;
        const expression* member_path = nullptr;
    };
    // The pattern test subjects being walked.
    auto subjects = 0;
    // The operands of postfix `&`, `++` and `--` and the assignment targets being walked.
    auto operands = 0;
    // The operands of postfix `&` being walked.
    auto addresses = 0;
    // The inspect expressions being walked, and the alternative values.
    auto inspects = std::vector<const expression*>{};
    auto alternatives = std::vector<std::pair<const expression*, const expression*>>{};
    // The inspect expressions whose alternative's pattern or guard is being walked.
    auto tests = std::vector<const expression*>{};
    // The innermost inspect expression whose subject is being walked.
    const expression* subject_of = nullptr;
    const auto report = [&](std::size_t index, const context& where, bool function_name) {
        auto path = prefix;
        path.push_back(index);
        const auto& name = tokens[index].text;
        if (expressions != nullptr && is_function_expression_name(name)) {
            const auto* found = find_function_expression(*expressions, name);
            if (found == nullptr) return;
            for (const auto& capture : found->captures) {
                for_each_mention(capture.expression.tree(), scopes, visit, expressions, path,
                                 where.compile_time, where.expanded, &capture.expression);
            }
            return;
        }
        visit(mention{&text, index, std::move(path), where.role, where.compile_time,
                      where.expanded, function_name, capture, where.call, where.argument,
                      where.spread, subjects > 0, alternatives, subject_of, tests, where.callee_of,
                      operands > 0, where.member_call, where.member_argument,
                      where.member_path, addresses > 0});
    };
    const auto bound = [&](std::size_t index) {
        return !with_bindings && text_binding(text, index, tokens[index].text, scopes) != nullptr;
    };
    const auto walk = [&](const auto& self, const expression& node, const context& where) -> void {
        // A context that is not a whole argument, callee or assignment target.
        const auto plain = context{where.compile_time, where.expanded};
        const auto child = [&](std::size_t index) {
            return context{where.compile_time || compile_time_child(text, node, index),
                           where.expanded || node.kind == expression_kind::fold ||
                               (node.kind == expression_kind::postfix &&
                                tokens[node.op].text == "...") ||
                               (node.kind == expression_kind::comprehension && index > 0)};
        };
        switch (node.kind) {
        case expression_kind::name:
            if (tokens[node.first].kind == expression_token_kind::identifier &&
                (node.last == node.first + 1 || tokens[node.first + 1].text == "<") &&
                !bound(node.first)) {
                report(node.first, is_single_name(node) ? where : plain, false);
            }
            break;
        case expression_kind::literal:
            for (auto index = node.first; index < node.last; ++index) {
                if (tokens[index].kind != expression_token_kind::string) continue;
                const auto nested = interpolated_texts(text, index);
                auto path = prefix;
                path.push_back(index);
                for (auto ordinal = std::size_t{0}; ordinal < nested.size(); ++ordinal) {
                    path.push_back(ordinal);
                    for_each_mention(nested[ordinal], scopes, visit, expressions,
                                     path, where.compile_time, where.expanded);
                    path.pop_back();
                }
            }
            return;
        case expression_kind::member: {
            const auto& member = node.children[1];
            const auto ufcs = where.callee_of != nullptr && tokens[node.op].text == ".";
            auto object = child(0);
            if (ufcs) object.call = where.callee_of;
            else if (tokens[node.op].text == ".") {
                object.member_call = where.call != nullptr ? where.call : where.member_call;
                object.member_argument = where.call != nullptr ? where.argument
                                                               : where.member_argument;
                object.member_path = where.call != nullptr ? &node : where.member_path;
            }
            self(self, node.children[0], object);
            if (ufcs && tokens[where.callee_of->op].text == "(" && is_single_name(member)) {
                report(member.first, child(1), true);
            }
            for (const auto& argument : member.children) {
                self(self, argument, context{true, where.expanded});
            }
            return;
        }
        case expression_kind::call: {
            auto callee = child(0);
            callee.callee_of = &node;
            self(self, node.children[0], callee);
            // `std::addressof(x)` takes the address of `x`, as `x&` does.
            const auto& name = node.children[0];
            auto spelling = std::string{};
            for (auto index = name.first; name.kind == expression_kind::name && index < name.last;
                 ++index) {
                spelling += tokens[index].text;
            }
            const auto address = spelling == "std::addressof" || spelling == "::std::addressof";
            operands += address;
            addresses += address;
            for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
                auto argument = child(index);
                argument.call = &node;
                argument.argument = index;
                self(self, node.children[index], argument);
            }
            addresses -= address;
            operands -= address;
            return;
        }
        case expression_kind::subscript:
        case expression_kind::binary:
        case expression_kind::prefix: {
            // The operands an operator function takes, as its arguments: the
            // object and indices of `a[i]`, the first two terms of a chain
            // `a + b`, and the operand of one prefix operator `-a`.
            const auto prefix_operator = node.kind == expression_kind::prefix &&
                node.children.front().first == node.first + 1;
            for (auto index = std::size_t{0}; index < node.children.size(); ++index) {
                auto operand = child(index);
                if (node.kind == expression_kind::subscript ||
                    (node.kind == expression_kind::binary && index < 2) || prefix_operator) {
                    operand.call = &node;
                    operand.argument = index;
                }
                self(self, node.children[index], operand);
            }
            return;
        }
        case expression_kind::typed_value: {
            // `:T = x` and `:T = (x, y)` pass their values to a constructor of `T`.
            self(self, node.children[0], child(0));
            const auto& value = node.children[1];
            const auto list = value.kind == expression_kind::group && value.children.size() > 1;
            for (auto index = std::size_t{0}; index < (list ? value.children.size() : 1); ++index) {
                auto argument = child(1);
                argument.call = &node;
                argument.argument = index + 1;
                self(self, list ? value.children[index] : value, argument);
            }
            return;
        }
        case expression_kind::group:
            // `(x)` is grouping: a grouped whole argument is still that argument.
            if (node.children.size() == 1) {
                auto inner = where;
                inner.callee_of = nullptr;
                self(self, node.children.front(), inner);
                return;
            }
            break;
        case expression_kind::postfix:
            // A whole argument `xs...` passes each element as an argument.
            if (tokens[node.op].text == "..." && where.call != nullptr &&
                node.children.size() == 1) {
                auto inner = child(0);
                inner.call = where.call;
                inner.argument = where.argument;
                inner.spread = true;
                self(self, node.children.front(), inner);
                return;
            }
            // `x*` and `x~` pass `x` to an operator function, as `-x` does.
            if ((tokens[node.op].text == "*" || tokens[node.op].text == "~") &&
                node.children.size() == 1) {
                auto operand = child(0);
                operand.call = &node;
                operand.argument = 0;
                self(self, node.children.front(), operand);
                return;
            }
            if (tokens[node.op].text == "&" || tokens[node.op].text == "++" ||
                tokens[node.op].text == "--") {
                const auto address = tokens[node.op].text == "&";
                ++operands;
                addresses += address;
                self(self, node.children.front(), child(0));
                addresses -= address;
                --operands;
                return;
            }
            break;
        case expression_kind::argument: {
            const auto& op = tokens[node.op].text;
            // `move xs...` passes each element of `xs` so.
            const auto* operand = &node.children.front();
            const auto spread = operand->kind == expression_kind::postfix &&
                tokens[operand->op].text == "..." && operand->children.size() == 1;
            if (spread) operand = &operand->children.front();
            self(self, *operand, context{where.compile_time, where.expanded || spread,
                op == "move" ? mention_role::moved : op == "out" ? mention_role::out
                                                                 : mention_role::read});
            return;
        }
        case expression_kind::assignment: {
            // `v = x` passes `x` to a constructor or assignment of `v`'s type.
            const auto assigns = tokens[node.op].text == "=";
            ++operands;
            self(self, node.children[0], context{where.compile_time, where.expanded,
                assigns ? mention_role::assigned : mention_role::read});
            --operands;
            auto value = child(1);
            if (assigns) {
                value.call = &node;
                value.argument = 1;
            }
            self(self, node.children[1], value);
            return;
        }
        case expression_kind::comprehension:
            // The bound name is not a mention.
            self(self, node.children[0], child(0));
            for (auto index = std::size_t{2}; index < node.children.size(); ++index) {
                self(self, node.children[index], child(index));
            }
            return;
        case expression_kind::alternative: {
            // The names an inspect alternative binds
            // are not mentions.
            const auto parts = inspect_alternative_of(tokens, node);
            if (!inspects.empty()) tests.push_back(inspects.back());
            for (const auto* pattern : parts.patterns) self(self, *pattern, plain);
            if (parts.guard != nullptr) self(self, *parts.guard, plain);
            if (!inspects.empty()) tests.pop_back();
            if (!inspects.empty()) alternatives.emplace_back(inspects.back(), &node);
            self(self, *parts.value, plain);
            if (!inspects.empty()) alternatives.pop_back();
            return;
        }
        case expression_kind::pattern_test: {
            // The names a pattern test binds are not mentions.
            ++subjects;
            self(self, node.children[0], plain);
            --subjects;
            const auto parts = inspect_alternative_of(tokens, node.children[1]);
            for (const auto* pattern : parts.patterns) self(self, *pattern, plain);
            return;
        }
        default:
            break;
        }
        if (node.kind == expression_kind::inspect) inspects.push_back(&node);
        for (auto index = std::size_t{0}; index < node.children.size(); ++index) {
            const auto* saved = subject_of;
            if (node.kind == expression_kind::inspect && index == 0) subject_of = &node;
            self(self, node.children[index], child(index));
            subject_of = saved;
        }
        if (node.kind == expression_kind::inspect) inspects.pop_back();
    };
    walk(walk, text.root, context{compile_time, expanded});
}

// The subject of the pattern test in `text` that binds `name`, and whether it binds it by `as`, or null.
inline auto bound_subject(const expression_text& text, const expression& node,
                          std::string_view name) -> std::pair<const expression*, bool> {
    if (node.kind == expression_kind::pattern_test) {
        const auto parts = inspect_alternative_of(text.tokens, node.children[1]);
        if (parts.binding != nullptr && text.tokens[parts.binding->first].text == name) {
            return {&node.children[0], true};
        }
        if (parts.destructuring != nullptr &&
            std::any_of(parts.destructuring->children.begin(),
                        parts.destructuring->children.end(), [&](const expression& item) {
                            return text.tokens[item.first].text == name;
                        })) {
            return {&node.children[0], false};
        }
    }
    for (const auto& child : node.children) {
        if (const auto found = bound_subject(text, child, name); found.first != nullptr) {
            return found;
        }
    }
    return {nullptr, false};
}

// The condition of the `if` or `while` statement `value`, or null.
inline auto condition_of(const statement& value) -> const parsed_expression* {
    if (const auto* form = std::get_if<statement::if_form>(&value.form)) return &form->condition;
    if (const auto* form = std::get_if<statement::loop_form>(&value.form)) return &form->condition;
    return nullptr;
}

// The bindings of the condition `text` of the `if` or `while` statement `value`.
inline auto bindings_of(const statement& value, const parsed_expression& text) -> std::span<const statement::binding> {
    if (const auto* branch = std::get_if<statement::if_form>(&value.form); branch && &branch->condition == &text) {
        return branch->bindings;
    }
    if (const auto* loop = std::get_if<statement::loop_form>(&value.form);
        loop && &loop->condition == &text && value.kind == statement_kind::while_statement) {
        return loop->bindings;
    }
    return {};
}

// The names that an inspect alternative `parts` of `text` binds.
inline auto alternative_bindings(const expression_text& text, const inspect_alternative& parts,
                                 const scope_model& scopes) -> std::vector<const scope_model::entry*> {
    auto result = std::vector<const scope_model::entry*>{};
    const auto at = text.position_of(parts.value->first);
    if (!at) return result;
    const auto add = [&](const expression& name) {
        const auto* entry = scopes.lookup(text.tokens[name.first].text, scopes.at(*at));
        if (entry != nullptr && entry->is_expression_binding) result.push_back(entry);
    };
    if (parts.binding != nullptr) add(*parts.binding);
    if (parts.destructuring != nullptr) {
        for (const auto& name : parts.destructuring->children) add(name);
    }
    return result;
}

// The initializer `value as T` of the let-else declaration `value`, or null.
inline auto let_else_initializer(const statement& value) -> const parsed_expression* {
    if (const auto* form = std::get_if<statement::declaration_form>(&value.form);
        form && form->is_let_else && form->declaration) {
        return &form->declaration->initializer;
    }
    if (const auto* form = std::get_if<statement::destructuring_form>(&value.form);
        form && form->is_let_else) {
        return &form->initializer;
    }
    return nullptr;
}

// The group of a contract as an expression, as in `assert<group*>(c)`; empty
// for the default group and `unevaluated`.
inline auto contract_group_text(const contract_clause& clause) -> parsed_expression {
    if (clause.group.empty() || clause.group == "_" || clause.group == "default" ||
        clause.group == "unevaluated") {
        return {};
    }
    return parsed_expression{clause.group, false, false, clause.group_begin};
}

// Whether a precondition of `function` names `this`, a data member of a
// base, or calls a member function with `this`, its type's or a base's, at
// `point` in it; a constructor checks such a precondition after its bases.
inline auto precondition_names_object(const ir_declaration& function, const scope_model& scopes,
                                      scope_point point) -> bool {
    auto found = false;
    const auto* owner = scopes.enclosing_type(point);
    const auto scan = [&](const parsed_expression& text) {
        if (text.empty()) return;
        for_each_mention(text.tree(), scopes, [&](const mention& value) {
            if (found || value.compile_time) return;
            if (value.name() == "this") {
                found = true;
                return;
            }
            if (!value.function_name && value.callee_of == nullptr) {
                const auto* named = scopes.lookup(value.name(), point);
                found = named != nullptr && named->kind == scope_model::entry_kind::object &&
                    owner != nullptr &&
                    std::ranges::any_of(owner->bases, [&](const type_id& base) {
                        return scopes.base_member(base, named->name,
                                                  owner->point()) == named;
                    });
                return;
            }
            const auto& inner = value.text->tokens;
            const auto* called = scopes.lookup(value.name(), point);
            found = called != nullptr && called->kind == scope_model::entry_kind::function &&
                scopes.overload_has_this(*called) &&
                (value.callee_of != nullptr ||
                 (value.token >= 2 && inner[value.token - 2].text == "this"));
        });
    };
    for (const auto& contract : function.contracts) {
        if (contract.is_post || contract.group == "unevaluated") continue;
        scan(contract_group_text(contract));
        scan(contract.condition);
        scan(contract.message);
        for (const auto& flag : contract.flags) scan(flag);
    }
    return found;
}

// The text lowering renders for a single-expression body: `_ = value` discards `value`.
inline auto expression_body_text(const parsed_expression& body) -> parsed_expression {
    const auto& tokens = body.tree().tokens;
    if (tokens.size() > 2 && tokens[0].text == "_" && tokens[1].text == "=") {
        return parsed_expression{body.source().substr(body.source().find('=') + 1)};
    }
    return body;
}

// What an unqualified `name` at `point` names: as lookup finds it, but a data
// member or function of a base of the enclosing type, a template base
// included, where no lookup finds the name or finds it outside the type.
inline auto named_at(const scope_model& scopes, std::string_view name, scope_point point)
    -> const scope_model::entry* {
    const auto* found = scopes.lookup(name, point);
    const auto* type = scopes.enclosing_type(point);
    if (type == nullptr || type->bases.empty() ||
        (found != nullptr && found != scopes.lookup(name, type->point()))) {
        return found;
    }
    for (const auto& base : type->bases) {
        if (const auto* member = scopes.base_member(base, name, type->point())) {
            return member;
        }
    }
    return found;
}

}
