#include <cppfrontier/pipeline.hpp>
#include "check/check.hpp"
#include "check/typed_detail.hpp"
#include "facts.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "generated_members.hpp"
#include "ir_walk.hpp"
#include "lowering.hpp"
#include "mentions.hpp"
#include "scope_model.hpp"

namespace cppfrontier {
namespace {

using scope_entry = scope_model::entry;

// The part `p*` of a raw pointer `p`; that of another type is `*`.
constexpr auto raw_pointee = std::string_view{"*raw"};

// The object `x` of `x&*`, which names it as `x` does, or null.
auto address_dereferenced(const std::vector<expression_token>& tokens, const expression& node)
    -> const expression* {
    if (node.kind != expression_kind::postfix || node.children.size() != 1 ||
        tokens[node.op].text != "*") {
        return nullptr;
    }
    const auto& address = node.children.front();
    return address.kind == expression_kind::postfix && address.children.size() == 1 &&
            tokens[address.op].text == "&"
        ? &address.children.front() : nullptr;
}

// What an argument accesses: a local or parameter (`object`), or the enclosing
// type through `this` (`object` is the type), with `parts` the members named
// by `x.a.b` or `this.a.b`, outermost first, or empty for all of it.
struct access_path final {
    const scope_entry* object = nullptr;
    std::vector<std::string> parts;
    // For a name that refers to some element of a range or subscript path,
    // the access of that whole path.
    std::vector<access_path> within;
    // The other objects that the access may be in instead, as a call's
    // result that may refer into any of several operands.
    std::vector<access_path> alternatives;
    // Only assumed of a call's result, of a call that runs no body known here (`result_origin`).
    bool assumed = false;

    // Whether one access is the other or contains it. Distinct members of one
    // element are disjoint, and an element overlaps any part of its container.
    // A literal subscript `[0]` is a part (`element_index`): the same one is
    // the same element, another is another. A dereference `p*` is a part of
    // `p`, which may own it, except the pointee of a raw pointer, which does
    // not overlap the pointer itself. `shown`: other than by assumed accesses.
    [[nodiscard]] auto overlaps(const access_path& other, bool shown = false) const -> bool {
        return (!(shown && (assumed || other.assumed)) && overlaps_one(other)) ||
            std::ranges::any_of(alternatives, [&](const access_path& each) { return each.overlaps(other, shown); }) ||
            std::ranges::any_of(other.alternatives, [&](const access_path& each) { return overlaps(each, shown); });
    }

    auto assume() -> void {
        assumed = true;
        for (auto& each : alternatives) each.assume();
    }

    [[nodiscard]] auto overlaps_one(const access_path& other) const -> bool {
        if (object == nullptr || other.object == nullptr) return false;
        if (object == other.object) {
            const auto common = std::min(parts.size(), other.parts.size());
            for (auto index = std::size_t{0}; index < common; ++index) {
                if (parts[index] != other.parts[index]) return false;
            }
            const auto& longer = parts.size() > common ? parts : other.parts;
            return longer.size() == common || longer[common] != raw_pointee;
        }
        return (!within.empty() && within.front().overlaps(other)) ||
            (!other.within.empty() && overlaps(other.within.front()));
    }
};

// A mention in an argument: the object it accesses, at a token of the
// outermost text.
using argument_mention = std::pair<access_path, std::size_t>;

// The parts of each path `x.a.b`, `x[0].a` or `p*.a` of a text at `point`,
// by the token of `x`, without a member function it calls: members,
// literal subscripts `[0]` (`element_index`) and dereferences `*`.
using member_paths = std::unordered_map<std::size_t, std::vector<std::string>>;

// Whether a parameter so passed lets the callee change the argument, or move from it.
auto exclusive(passing value) -> bool {
    return value == passing::inout || value == passing::out || value == passing::move;
}

// The node of the name `name` written at `begin`.
auto name_node(source_position begin, std::string_view name) -> cpp2_ref {
    return {0, {begin, {begin.line, begin.column + static_cast<std::uint32_t>(name.size())}}, node_kind::name};
}

// An argument of one call: the receiver of a member or UFCS call counts as the
// first argument.
struct call_argument final {
    const expression* node = nullptr;
    // The object the argument binds as a whole, when it is a name or a member
    // or subscript path rooted at one.
    access_path binds;
    // Every object a name mentioned anywhere in the argument accesses.
    std::vector<argument_mention> mentions;
    // The argument as written, when it binds a call's result within the
    // object, as `items.front()` does `items`.
    std::string element;
};

// Rejects a call that passes an object `inout`, `out` or `move` to a function
// declared in the translated file or an included `.h2` header while another
// argument of the same call mentions the same object or a part of it. Cpp2
// does not mark `inout` at the call site, so the passing comes from the
// function the compiler calls, in each instantiation; a call whose callee is
// unknown is not checked.
class exclusivity_checker final {
public:
    explicit exclusivity_checker(const check_input& input)
        : input_{input}, program_{input.program}, tokens_{input.tokens}, scopes_{input.scopes},
          facts_{*input.types} {
        ir_detail::visit_declarations(program_.declarations, [&](const ir_declaration& value) {
            if (!is_function_expression_name(value.name)) declarations_.push_back(&value);
        });
    }

    auto check() -> std::vector<diagnostic> {
        auto result = std::vector<diagnostic>{};
        // A generated member may share its source member's body, which is checked once.
        auto checked = std::set<const function_body*>{};
        ir_detail::visit_declarations(program_.declarations,
            [&](const ir_declaration& declaration) {
                const auto body = declaration.function_statements &&
                    checked.insert(declaration.function_statements.get()).second;
                const auto entity = entity_of(declaration);
                const auto instantiated = entity && facts_.contexts(*entity).size() > 1;
                const auto run = [&](context_id context) {
                    context_ = context;
                    instantiated_ = instantiated;
                    member_calls_.clear();
                    check(declaration, body);
                    return std::exchange(diagnostics_, {});
                };
                const auto found = entity ? for_each_instantiation(facts_, *entity, run)
                                          : run(pattern_context);
                result.insert(result.end(), found.begin(), found.end());
            });
        return result;
    }

private:
    const check_input& input_;
    const ir_program& program_;
    const token_list& tokens_;
    const scope_model& scopes_;
    const facts& facts_;
    // The declarations other than function expressions.
    std::vector<const ir_declaration*> declarations_;
    // The context the facts are read in.
    context_id context_ = pattern_context;
    // Whether the code is checked in instantiations too, of which a context
    // that does not know a fact leaves it to the one that does.
    bool instantiated_ = false;
    // For each text, by its place, since an interpolated one is a temporary, the
    // tokens that begin the callee of a call of a member function on the implicit
    // `this`, in this context.
    mutable std::map<cpp2_ref, std::set<std::size_t>> member_calls_;
    std::vector<diagnostic> diagnostics_;
    // The loop of each range parameter seen.
    std::unordered_map<const parameter*, const statement*> loops_;
    // The names whose initializers access_at is following.
    mutable std::vector<const scope_entry*> following_;
    // The captures of the function expression being checked, each an object
    // of its own.
    std::map<std::string, scope_entry, std::less<>> captures_;

    // The declaration whose contexts the code of `declaration` is bound in:
    // a function expression's is the innermost declaration it is written in.
    [[nodiscard]] auto entity_of(const ir_declaration& declaration) const -> std::optional<cpp2_ref> {
        if (!is_function_expression_name(declaration.name)) return declaration_node(declaration);
        const auto contains = [](source_span outer, source_span inner) {
            return outer.begin <= inner.begin && inner.end <= outer.end;
        };
        const ir_declaration* found = nullptr;
        for (const auto* value : declarations_) {
            if (value->span.begin.column >= generated_column || !contains(value->span, declaration.span)) continue;
            if (found == nullptr || contains(found->span, value->span)) found = value;
        }
        return found != nullptr ? declaration_node(*found) : std::nullopt;
    }

    // The type of `node` in this context, or null.
    [[nodiscard]] auto type_at(const std::optional<cpp2_ref>& node) const -> const type_info* {
        const auto type = node ? facts_.type_of(*node, context_) : std::nullopt;
        return type ? &facts_.type(*type) : nullptr;
    }

    // The function that `call` calls in this context: the operator function
    // of an operator `a + b`, `a += b` or `a[i]`, of which a chain `a + b + c`
    // calls it with the first two, or the constructor of `:T = (a, b)`.
    [[nodiscard]] auto callee_at(const expression_text& text, const expression& call) const
        -> std::optional<callee_info> {
        const auto node = call.kind == expression_kind::binary || call.kind == expression_kind::assignment
            ? expression_node(text, call.children[0].last, call.children[0].last + 1, node_kind::operator_)
            : expression_node(text, call);
        return node ? facts_.callee(*node, context_) : std::nullopt;
    }

    // `callee` when the check covers it: a function declared in a file of
    // the unit, the translated file or an included `.h2` header, not a library's.
    [[nodiscard]] auto checked(std::optional<callee_info> callee) const -> std::optional<callee_info> {
        return callee && unit_declaration_of(input_, callee->function) ? callee : std::nullopt;
    }

    // The constructor that the declaration of `nodes`, the first that the
    // facts know, calls with its list.
    [[nodiscard]] auto constructor_of(const std::vector<cpp2_ref>& nodes) const -> std::optional<callee_info> {
        for (const auto& node : nodes) {
            if (auto callee = facts_.callee(node, context_)) return checked(std::move(callee));
        }
        return std::nullopt;
    }

    // Whether token `index` of `text` begins the callee name of a call of a
    // member function on the implicit `this`.
    [[nodiscard]] auto calls_member(const expression_text& text, std::size_t index) const -> bool {
        const auto place = expression_node(text, text.root);
        if (!place) return false;
        auto found = member_calls_.find(*place);
        if (found == member_calls_.end()) {
            auto tokens = std::set<std::size_t>{};
            const auto visit = [&](const auto& self, const expression& node) -> void {
                if (node.kind == expression_kind::call && !node.children.empty() &&
                    node.children.front().kind == expression_kind::name) {
                    const auto callee = callee_at(text, node);
                    if (callee && callee->object) tokens.insert(node.children.front().first);
                }
                for (const auto& child : node.children) self(self, child);
            };
            visit(visit, text.root);
            found = member_calls_.emplace(*place, std::move(tokens)).first;
        }
        return found->second.contains(index);
    }

    // The parts of each path `x.a.b`, `x[0].a` or `p*.a` of a text, by the
    // token of `x`, without a member function it calls: members,
    // literal subscripts `[0]` (`element_index`) and dereferences `*`, of which that of
    // a raw pointer is `raw_pointee`, as is that of an unknown type in
    // instantiated code.
    [[nodiscard]] auto paths_of(const expression_text& text) const -> member_paths {
        auto result = member_paths{};
        const auto& tokens = text.tokens;
        const auto part = [&](const expression& node) -> std::optional<std::string> {
            if (node.kind == expression_kind::member && tokens[node.op].text == "." &&
                node.children.size() == 2 && is_single_name(node.children[1])) {
                return tokens[node.children[1].first].text;
            }
            if (node.kind == expression_kind::postfix && node.children.size() == 1 &&
                tokens[node.op].text == "*") {
                const auto* type = type_at(expression_node(text, node.children[0]));
                const auto raw = type != nullptr ? type->pointer : instantiated_;
                return std::string{raw ? raw_pointee : "*"};
            }
            if (node.kind == expression_kind::subscript) {
                const auto callee = callee_at(text, node);
                if (auto index = element_index(text, node, callee ? &*callee : nullptr); !index.empty()) return index;
            }
            return std::nullopt;
        };
        const auto visit = [&](const auto& self, const expression& node, bool callee) -> void {
            if (node.kind == expression_kind::member || node.kind == expression_kind::subscript ||
                node.kind == expression_kind::postfix) {
                auto names = std::vector<std::string>{};
                const auto* object = &node;
                while (true) {
                    if (const auto* same = address_dereferenced(tokens, *object)) {
                        object = same;
                        continue;
                    }
                    auto name = part(*object);
                    if (!name) break;
                    names.insert(names.begin(), std::move(*name));
                    object = &object->children[0];
                }
                if (object != &node && is_single_name(*object)) {
                    if (callee && !names.empty()) names.pop_back();
                    result[object->first] = std::move(names);
                    return;
                }
            }
            for (auto index = std::size_t{0}; index < node.children.size(); ++index) {
                self(self, node.children[index], node.kind == expression_kind::call && index == 0);
            }
        };
        visit(visit, text.root, false);
        return result;
    }

    auto check(const ir_declaration& declaration, bool body) -> void {
        captures_ = {};
        if (const auto* expression = is_function_expression_name(declaration.name)
                ? find_function_expression(program_.function_expressions,
                                           declaration.name) : nullptr) {
            for (const auto& capture : expression->captures) {
                captures_.emplace(capture.name,
                                  scope_entry{.name = capture.expression.source() + "$"});
            }
        }
        // A default argument is evaluated in each call that omits it.
        if (!declaration.is_generated && declaration.kind == declaration_kind::function) {
            const auto inside = scopes_.inside(declaration.symbol);
            for (const auto& parameter : declaration.parameters) {
                if (parameter.default_value.empty()) continue;
                check(parameter.default_value, inside, declaration.span);
            }
            // A contract sees the named return values, which the body declares first.
            auto contracts = inside;
            if (declaration.function_statements) {
                for (const auto& value : declaration.function_statements->statements) {
                    const auto* form = std::get_if<statement::declaration_form>(&value->form);
                    if (form == nullptr || !form->declaration || !form->declaration->is_named_return) {
                        break;
                    }
                    contracts = scopes_.at(*value);
                }
            }
            for (const auto& contract : declaration.contracts) {
                if (contract.group == "unevaluated") continue;
                check(contract.condition, contracts, declaration.span);
                check(contract.message, contracts, declaration.span);
                for (const auto& capture : contract.captures) {
                    check(capture.expression, contracts, declaration.span);
                }
            }
        }
        if (declaration.function_statements) {
            if (body) {
                ir_detail::visit_statements(declaration.function_statements->statements,
                    [&](const statement& value) { check(value); });
            }
        }
        else if (!declaration.is_generated && !declaration.body.empty() &&
                 (declaration.kind == declaration_kind::object ||
                  declaration.kind == declaration_kind::function)) {
            auto declared = std::vector<cpp2_ref>{};
            if (declaration.kind == declaration_kind::object) {
                declared.push_back(name_node(declaration.span.begin, declaration.name));
                if (const auto node = declaration_node(declaration)) declared.push_back(*node);
            }
            check(declaration.body, scopes_.inside(declaration.symbol), declaration.span, declared);
        }
    }

    auto check(const statement& value) -> void {
        const auto point = scopes_.at(value);
        const auto check_text = [&](const parsed_expression& text, scope_point at,
                                    std::vector<cpp2_ref> declared = {}) {
            check(text, at, value.span, declared);
        };
        std::visit([&](const auto& form) {
            using form_type = std::remove_cvref_t<decltype(form)>;
            if constexpr (std::is_same_v<form_type, statement::expression_form>) {
                check_text(form.text, point);
            }
            else if constexpr (std::is_same_v<form_type, statement::declaration_form>) {
                if (!form.declaration) {
                    check_text(form.text, point);
                }
                else if (form.declaration->kind == declaration_kind::object &&
                         !form.declaration->is_alias && !form.declaration->initializer.empty()) {
                    const auto& declared = *form.declaration;
                    check_text(declared.initializer, point, {name_node(value.span.begin, declared.name)});
                }
            }
            else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
                check_text(form.initializer, point);
            }
            else if constexpr (std::is_same_v<form_type, statement::block_form>) {
                for (const auto& parameter : form.parameters) {
                    auto declared = std::vector<cpp2_ref>{};
                    if (constructs_from_list(parameter)) {
                        declared.push_back(name_node(parameter.value.name_span.begin, parameter.value.name));
                    }
                    check_text(parameter.initializer, scopes_.at(parameter), declared);
                }
            }
            else if constexpr (std::is_same_v<form_type, statement::if_form>) {
                check_text(form.condition, point);
            }
            else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
                if (form.range_parameter) loops_.emplace(&*form.range_parameter, &value);
                check_text(form.condition, point);
                check_text(form.next, point);
            }
            else if constexpr (std::is_same_v<form_type, statement::contract_form>) {
                check_text(form.condition, point);
                check_text(form.message, point);
            }
        }, value.form);
    }

    // `span` is the statement or declaration that holds `source`, which
    // initializes the object that `declared` names, if any, from a list.
    auto check(const parsed_expression& source, scope_point point, source_span span,
               const std::vector<cpp2_ref>& declared = {}) -> void {
        if (!point.valid()) return;
        const auto& text = source.tree();
        // The mentions that are uses, including those in captures and string
        // interpolations, in token order.
        auto paths = std::unordered_map<const expression_text*, member_paths>{};
        paths.emplace(&text, paths_of(text));
        auto mentions = std::vector<argument_mention>{};
        for_each_mention(text, scopes_, [&](const mention& value) {
            if (value.compile_time || value.function_name || !is_identifier(*value.text, value.token)) {
                return;
            }
            auto found = paths.find(value.text);
            if (found == paths.end()) {
                found = paths.emplace(value.text, paths_of(*value.text)).first;
            }
            const auto access = access_at(*value.text, value.token, point, found->second);
            if (access.object != nullptr) mentions.emplace_back(access, value.path.front());
        }, &program_.function_expressions);
        // A qualified name is a use outside a compile-time context and a member name.
        const auto qualified = [&](const auto& self, const expression& node) -> void {
            if (const auto name = qualified_name(text, node); !name.empty()) {
                const auto access = access_of(name, point, {}, calls_member(text, node.first));
                if (access.object != nullptr) mentions.emplace_back(access, node.first);
                return;
            }
            for (auto index = std::size_t{0}; index < node.children.size(); ++index) {
                if (compile_time_child(text, node, index) ||
                    (node.kind == expression_kind::member && index == 1)) {
                    continue;
                }
                self(self, node.children[index]);
            }
        };
        qualified(qualified, text.root);
        inspect_bindings(text, text.root, point, paths.at(&text), mentions);
        std::stable_sort(mentions.begin(), mentions.end(),
            [](const auto& a, const auto& b) { return a.second < b.second; });
        const auto visit = [&](const auto& self, const expression& node) -> void {
            if (node.kind == expression_kind::call || node.kind == expression_kind::typed_value ||
                node.kind == expression_kind::subscript ||
                (node.kind == expression_kind::binary && node.children.size() > 1) ||
                (node.kind == expression_kind::assignment && text.tokens[node.op].text != "=")) {
                check_call(source, node, mentions, paths.at(&text), point, span);
            }
            for (const auto& child : node.children) self(self, child);
        };
        visit(visit, text.root);
        // `v: T = (a, b)` calls a constructor of `T`.
        const auto* whole = !declared.empty() ? whole_expression(text) : nullptr;
        if (whole != nullptr && whole->kind == expression_kind::group &&
            whole->children.size() > 1) {
            if (const auto constructor = constructor_of(declared)) {
                check_list(source, *whole, *constructor, mentions, paths.at(&text), point, span);
            }
        }
        // A capture is evaluated where its function expression appears.
        for (const auto& value : text.tokens) {
            if (value.kind != expression_token_kind::identifier) continue;
            const auto* expression = find_function_expression(program_.function_expressions,
                                                              value.text);
            if (expression == nullptr) continue;
            for (const auto& capture : expression->captures) check(capture.expression, point, span);
        }
    }

    // The subjects of the inspects whose alternatives bind each name
    //, which the name refers into.
    using bound_subjects = std::unordered_map<const scope_model::entry*, access_path>;

    // Adds the uses of the names that the alternatives of each inspect in
    // `node` bind, which refer into its subject, as uses of the subject.
    // `subjects` holds those of enclosing alternatives, so a nested inspect
    // of one has the enclosing subject.
    auto inspect_bindings(const expression_text& text, const expression& node, scope_point point,
                          const member_paths& paths, std::vector<argument_mention>& mentions,
                          bound_subjects subjects = {}) const -> void {
        if (node.kind == expression_kind::inspect && node.children.size() > 2) {
            const auto subject = subject_object(text, node.children[0], point, paths, subjects);
            for (auto index = std::size_t{2}; index < node.children.size(); ++index) {
                const auto& alternative = node.children[index];
                if (alternative.kind != expression_kind::alternative) continue;
                const auto parts = inspect_alternative_of(text.tokens, alternative);
                for (const auto* pattern : parts.patterns) {
                    inspect_bindings(text, *pattern, point, paths, mentions, subjects);
                }
                auto inner = subjects;
                auto own = std::vector<const scope_model::entry*>{};
                const auto bind = [&](const expression& name) {
                    const auto& spelled = text.tokens[name.first].text;
                    if (const auto* found = text_binding(text, name.first, spelled, scopes_)) {
                        inner.insert_or_assign(found, subject);
                        own.push_back(found);
                    }
                };
                if (parts.binding != nullptr) bind(*parts.binding);
                if (parts.destructuring != nullptr) {
                    for (const auto& item : parts.destructuring->children) bind(item);
                }
                for (const auto* used : {parts.guard, parts.value}) {
                    if (used == nullptr) continue;
                    if (subject.object != nullptr && !own.empty()) {
                        uses_of(text, *used, own, subject, mentions);
                    }
                    inspect_bindings(text, *used, point, paths, mentions, inner);
                }
            }
            inspect_bindings(text, node.children[0], point, paths, mentions, subjects);
            return;
        }
        for (const auto& child : node.children) {
            inspect_bindings(text, child, point, paths, mentions, subjects);
        }
    }

    // The object an inspect's subject refers into: that of an enclosing
    // alternative's subject for a name it binds, `m` or `m.x`, else its own.
    [[nodiscard]] auto subject_object(const expression_text& text, const expression& node,
                                      scope_point point, const member_paths& paths,
                                      const bound_subjects& subjects) const -> access_path {
        const auto* root = &node;
        while ((root->kind == expression_kind::member || root->kind == expression_kind::subscript ||
                root->kind == expression_kind::group) && !root->children.empty()) {
            root = &root->children.front();
        }
        if (single_name(text, *root)) {
            const auto* bound = text_binding(text, root->first, text.tokens[root->first].text,
                                             scopes_);
            if (const auto found = subjects.find(bound); found != subjects.end()) {
                return found->second;
            }
        }
        return bound_object(text, node, point, paths);
    }

    // Adds each use in `node` of one of the bindings `bound` as a use of
    // `subject`, except in a compile-time context or as a member name.
    auto uses_of(const expression_text& text, const expression& node,
                 const std::vector<const scope_model::entry*>& bound,
                 const access_path& subject, std::vector<argument_mention>& mentions) const
        -> void {
        if (node.kind == expression_kind::name && node.last == node.first + 1 &&
            std::ranges::find(bound, text_binding(text, node.first, text.tokens[node.first].text,
                                                  scopes_)) != bound.end()) {
            mentions.emplace_back(subject, node.first);
            return;
        }
        for (auto index = std::size_t{0}; index < node.children.size(); ++index) {
            if (compile_time_child(text, node, index) ||
                (node.kind == expression_kind::member && index == 1)) {
                continue;
            }
            uses_of(text, node.children[index], bound, subject, mentions);
        }
    }

    [[nodiscard]] static auto token_text(const expression_text& text, std::size_t index)
        -> std::string_view {
        return index < text.tokens.size() ? std::string_view{text.tokens[index].text}
                                          : std::string_view{};
    }

    [[nodiscard]] static auto is_identifier(const expression_text& text, std::size_t index)
        -> bool {
        return index < text.tokens.size() &&
            text.tokens[index].kind == expression_token_kind::identifier &&
            text.tokens[index].text.find("::") == std::string::npos;
    }

    // The spelling of a qualified name without template arguments, `N::x` or
    // `::x`, or empty.
    [[nodiscard]] static auto qualified_name(const expression_text& text, const expression& node)
        -> std::string {
        if (node.kind != expression_kind::name || node.last < node.first + 2 ||
            !node.children.empty()) {
            return {};
        }
        auto result = std::string{};
        for (auto index = node.first; index < node.last; ++index) {
            result += text.tokens[index].text;
        }
        return result;
    }

    [[nodiscard]] static auto single_name(const expression_text& text, const expression& node)
        -> bool {
        return node.kind == expression_kind::name && node.last == node.first + 1 &&
            is_identifier(text, node.first);
    }

    // The object, parameter or function `name` names at `point`.
    [[nodiscard]] auto lookup(std::string_view name, scope_point point) const
        -> const scope_entry* {
        const auto* found = scopes_.lookup(name, point);
        return found != nullptr ? scopes_.resolve(*found) : nullptr;
    }

    [[nodiscard]] static auto is_object(const scope_entry& value) noexcept -> bool {
        using kind = scope_model::entry_kind;
        return value.kind == kind::object || value.kind == kind::parameter ||
            value.kind == kind::statement_parameter;
    }

    // Whether `value` is a member of the type `type`, its own or inherited.
    [[nodiscard]] auto is_member(const scope_entry& value, const scope_entry& type) const -> bool {
        return scopes_.declared_in(value, type) || scopes_.member(type, value.name) == &value;
    }

    // The access of the name at token `index`, with its members in `paths`:
    // `this` or a local, parameter or member, or its part `this.a`, `x.a.b`.
    [[nodiscard]] auto access_at(const expression_text& text, std::size_t index,
                                 scope_point point, const member_paths& paths) const
        -> access_path {
        const auto path = paths.find(index);
        return access_of(token_text(text, index), point,
                         path != paths.end() ? path->second : std::vector<std::string>{},
                         calls_member(text, index));
    }

    // The access of the possibly qualified `name` with the members `parts`;
    // `member_call` when the name is the callee of a call of a member function
    // on the implicit `this`.
    [[nodiscard]] auto access_of(std::string_view name, scope_point point,
                                 std::vector<std::string> parts, bool member_call = false) const
        -> access_path {
        const auto* type = scopes_.enclosing_type(point);
        if (name == "this") {
            if (type == nullptr) return {};
            const auto* member = parts.empty() ? nullptr : scopes_.member(*type, parts.front());
            if (member == nullptr || !is_object(*member)) parts.clear();
            return {type, std::move(parts)};
        }
        const auto* found = lookup(name, point);
        if (found == nullptr) {
            const auto capture = captures_.find(name);
            return capture != captures_.end() ? access_path{&capture->second, std::move(parts)}
                                              : access_path{};
        }
        // A member function called on the implicit `this` reads or writes `this`.
        if (found->kind == scope_model::entry_kind::function) {
            return member_call && type != nullptr ? access_path{type, {}} : access_path{};
        }
        if (!is_object(*found)) return {};
        if (type != nullptr && is_member(*found, *type)) {
            parts.insert(parts.begin(), found->name);
            return {type, std::move(parts)};
        }
        // A name that refers to an object is that object, or a part of it, or
        // an element within it. A name in scope in its own initializer,
        // `(q := q)`, is followed once.
        auto referred = referent(*found);
        if (referred && std::find(following_.begin(), following_.end(), found) == following_.end()) {
            const auto& initializer = referred->text->tree();
            const auto* root = referred->node != nullptr ? referred->node : &initializer.root;
            if (root->kind == expression_kind::sequence && root->children.size() == 1) {
                root = &root->children.front();
            }
            following_.push_back(found);
            auto access = bound_object(initializer, *root, referred->point, paths_of(initializer),
                                       &referred->exact);
            following_.pop_back();
            if (access.object != nullptr && access.object != found) {
                if (!referred->exact) return {found, std::move(parts), {std::move(access)}};
                access.parts.insert(access.parts.end(), parts.begin(), parts.end());
                return access;
            }
        }
        return {found, std::move(parts)};
    }

    // The text that binds what a name refers to, at its point, and the
    // expression of the text that does, or null for all of it; `exact` when
    // the name is the object it binds rather than an element or part of it.
    struct referred_text final {
        const parsed_expression* text = nullptr;
        scope_point point;
        bool exact = true;
        const expression* node = nullptr;
    };

    // What `value` refers to when it is an `in`, `inout` or `forward`
    // statement or range parameter, which refers to its initializer's object
    // or an element of its range, a statement parameter or local whose type
    // is a reference, or a let-else name or a pattern test's binding, which
    // refers into the value it tests. A statement parameter or local that a
    // for-comprehension initializes, and whose type does not own its values,
    // is an element of its range.
    [[nodiscard]] auto referent(const scope_entry& value) const -> std::optional<referred_text> {
        const auto* parameter = value.declared_parameter;
        const auto reference = [&](source_position begin, std::string_view name) {
            const auto* type = type_at(name_node(begin, name));
            return type != nullptr && type->reference;
        };
        const auto refers = [&](const cppfrontier::parameter& found) {
            return (found.passing != passing_style::copy && found.passing != passing_style::move &&
                    found.passing != passing_style::out) ||
                reference(found.name_span.begin, found.name);
        };
        if (value.kind == scope_model::entry_kind::statement_parameter && parameter != nullptr) {
            const auto* form = value.declaring_statement != nullptr
                ? std::get_if<statement::block_form>(&value.declaring_statement->form) : nullptr;
            if (form == nullptr) return std::nullopt;
            for (const auto& found : form->parameters) {
                if (&found.value != parameter) continue;
                const auto point = scopes_.at(found);
                if (const auto* range = comprehension_range(found.initializer,
                        name_node(found.value.name_span.begin, found.value.name))) {
                    return referred_text{&found.initializer, point, false, range};
                }
                if (constructs_from_list(found) || !refers(found.value)) return std::nullopt;
                return referred_text{&found.initializer, point};
            }
            return std::nullopt;
        }
        if (parameter != nullptr) {
            const auto loop = loops_.find(parameter);
            if (loop == loops_.end()) return std::nullopt;
            const auto point = scopes_.at(*loop->second);
            if (!refers(*parameter)) return std::nullopt;
            return referred_text{&std::get<statement::loop_form>(loop->second->form).condition,
                                 point, false};
        }
        if (value.declaring_statement == nullptr) return std::nullopt;
        const auto& declaring = *value.declaring_statement;
        if (const auto* initializer = let_else_initializer(declaring)) {
            const auto* whole = whole_expression(initializer->tree());
            if (whole == nullptr || whole->kind != expression_kind::is_as) return std::nullopt;
            return referred_text{initializer, scopes_.at(declaring), false, &whole->children[0]};
        }
        if (const auto* condition = condition_of(declaring)) {
            const auto& tree = condition->tree();
            const auto* subject = bound_subject(tree, tree.root, value.name).first;
            if (subject == nullptr) return std::nullopt;
            return referred_text{condition, scopes_.at(declaring), false, subject};
        }
        const auto* form = std::get_if<statement::declaration_form>(&declaring.form);
        if (form == nullptr || !form->declaration) return std::nullopt;
        const auto& data = *form->declaration;
        const auto point = scopes_.at(*value.declaring_statement);
        if (data.kind != declaration_kind::object || data.is_alias || data.initializer.empty()) {
            return std::nullopt;
        }
        if (const auto* range = comprehension_range(data.initializer, name_node(declaring.span.begin, data.name))) {
            return referred_text{&data.initializer, point, false, range};
        }
        if (!reference(declaring.span.begin, data.name)) return std::nullopt;
        return referred_text{&data.initializer, point};
    }

    // The range of `text` when it is a for-comprehension, through a range
    // that is itself one, that initializes the object `declared` to a view
    // whose elements are those of the range: a type that does not own its
    // values. Else null, as for an optional source, whose comprehension holds
    // a value of its own.
    [[nodiscard]] auto comprehension_range(const parsed_expression& text,
                                           const cpp2_ref& declared) const -> const expression* {
        const auto ungrouped = [](const expression* value) {
            while (value != nullptr && value->kind == expression_kind::group &&
                   value->children.size() == 1) {
                value = &value->children.front();
            }
            return value;
        };
        const auto* range = ungrouped(whole_expression(text.tree()));
        if (range == nullptr || range->kind != expression_kind::comprehension) return nullptr;
        while (range->kind == expression_kind::comprehension) {
            range = ungrouped(&range->children.front());
        }
        const auto type = facts_.type_of(declared, context_);
        if (!type) return nullptr;
        const auto owns = facts_.owns(*type);
        return owns == ownership::pointer || owns == ownership::unknown ? range : nullptr;
    }

    // The innermost operand of a member, subscript or dereference path,
    // which names its object or is a call; with `subscripts`, the number of
    // subscripts on the way.
    [[nodiscard]] static auto path_root(const expression_text& text, const expression& node,
                                        std::ptrdiff_t* subscripts = nullptr) -> const expression* {
        const auto* root = &node;
        while (root->kind == expression_kind::member || root->kind == expression_kind::subscript ||
               root->kind == expression_kind::group ||
               (root->kind == expression_kind::postfix && text.tokens[root->op].text == "*")) {
            if (root->children.empty()) return nullptr;
            if (root->kind == expression_kind::subscript && subscripts != nullptr) ++*subscripts;
            const auto* same = address_dereferenced(text.tokens, *root);
            root = same != nullptr ? same : &root->children.front();
        }
        return root;
    }

    // `node` as written when it binds a call's result within an operand (`call_argument::element`).
    [[nodiscard]] auto element_of(const expression_text& text, const expression& node) const -> std::string {
        const auto* root = path_root(text, node);
        return root != nullptr && !result_operands(text, *root).empty() ? typed_detail::written(text, node) : std::string{};
    }

    // The object a name, member path or subscript path binds as a whole.
    // `exact` is cleared when the path holds a subscript other than a part `[0]`.
    [[nodiscard]] auto bound_object(const expression_text& text, const expression& node,
                                    scope_point point, const member_paths& paths,
                                    bool* exact = nullptr) const -> access_path {
        auto subscripts = std::ptrdiff_t{0};
        const auto* root = path_root(text, node, &subscripts);
        if (root == nullptr) return {};
        if (exact != nullptr && subscripts > 0) {
            const auto path = paths.find(root->first);
            if (path == paths.end() || std::ranges::count_if(path->second, [](const auto& part) {
                    return part.starts_with('[');
                }) != subscripts) {
                *exact = false;
            }
        }
        if (const auto operands = result_operands(text, *root); !operands.empty()) {
            if (exact != nullptr) *exact = false;
            auto result = access_path{};
            for (const auto& [operand, pointee, assumed] : operands) {
                auto access = bound_object(text, *operand, point, paths);
                if (access.object == nullptr) continue;
                if (pointee) access.parts.emplace_back(raw_pointee);
                if (assumed) access.assume();
                if (result.object == nullptr) result = std::move(access);
                else result.alternatives.push_back(std::move(access));
            }
            return result;
        }
        if (single_name(text, *root)) return access_at(text, root->first, point, paths);
        const auto name = qualified_name(text, *root);
        return name.empty() ? access_path{} : access_of(name, point, {});
    }

    // An operand of a call whose result refers into what the operand owns,
    // as `items.front()` does into `items`, or with `pointee`, into what a
    // raw pointer operand points to, as `p*[0]` returned from `p`.
    struct result_operand final {
        const expression* operand = nullptr;
        bool pointee = false;
        bool assumed = false;
    };

    // Each operand that a call's result refers into (`origin_of`); none for
    // a result that refers to no object, or into a view operand other than a
    // raw pointer, which refers rather than owns.
    [[nodiscard]] auto result_operands(const expression_text& text, const expression& call) const
        -> std::vector<result_operand> {
        if (call.kind != expression_kind::call) return {};
        const auto callee = callee_at(text, call);
        if (!callee || callee->constructor) return {};
        const auto node = expression_node(text, call);
        const auto category = node ? facts_.category(*node, context_) : std::nullopt;
        const auto* type = type_at(node);
        if ((!category || *category == value_category::prvalue) && (type == nullptr || !(type->pointer || type->refers))) {
            return {};
        }
        const auto [object, arguments] = typed_detail::operands(text, call, *callee);
        const auto origin = origin_of(facts_, *callee);
        auto result = std::vector<result_operand>{};
        const auto owns = [&](const expression* operand, const body_effect::place& at) {
            const auto* operand_type = operand != nullptr ? type_at(expression_node(text, *operand)) : nullptr;
            if (operand_type == nullptr) return;
            if (operand_type->pointer) result.push_back({operand, true, at.assumed});
            else if (!operand_type->refers) result.push_back({operand, false, at.assumed});
        };
        if (object != nullptr && origin.object) owns(object, *origin.object);
        for (auto index = std::size_t{0}; index < arguments.size() && index < origin.parameters.size(); ++index) {
            if (origin.parameters[index]) owns(arguments[index], *origin.parameters[index]);
        }
        return result;
    }

    // The mentions of `mentions` in `node`.
    [[nodiscard]] static auto mentions_in(const std::vector<argument_mention>& mentions,
                                          const expression& node)
        -> std::vector<argument_mention> {
        auto result = std::vector<argument_mention>{};
        std::copy_if(mentions.begin(), mentions.end(), std::back_inserter(result),
            [&](const auto& value) { return value.second >= node.first && value.second < node.last; });
        return result;
    }

    auto check_call(const parsed_expression& source, const expression& call,
                    const std::vector<argument_mention>& mentions, const member_paths& paths,
                    scope_point point, source_span span) -> void {
        const auto& text = source.tree();
        const auto callee = checked(callee_at(text, call));
        if (!callee) return;
        // `:T = (a, b)` calls a constructor of `T`.
        if (call.kind == expression_kind::typed_value) {
            check_list(source, call.children[1], *callee, mentions, paths, point, span);
            return;
        }
        // An operator `a + b`, `a += b` or `a[i]` calls an operator function
        // with its operands, of which a chain `a + b + c` passes the first two.
        if (call.kind != expression_kind::call) {
            auto arguments = std::vector<call_argument>{};
            for (auto index = std::size_t{0}; index < 2; ++index) {
                arguments.push_back(argument_of(text, call.children[index], mentions, paths, point));
            }
            check_arguments(source, passings(*callee, callee->object.has_value()), arguments, span);
            return;
        }
        // Argument 0 is the object of `x.f()`, of `f(x)` that calls
        // `f.operator()`, or the implicit `this` of a member function call,
        // which no token spells; `x.f()` that calls a free `f` passes `x` first.
        auto arguments = std::vector<call_argument>(call.children.size());
        const auto& function = call.children.front();
        const auto member = function.kind == expression_kind::member;
        if (member || function.kind == expression_kind::name) {
            const auto* object = member ? &function.children.front() : &function;
            // `(x).f()`, or `(move x).f()`.
            while ((object->kind == expression_kind::group ||
                    object->kind == expression_kind::argument) && object->children.size() == 1) {
                object = &object->children.front();
            }
            auto bound = bound_object(text, *object, point, paths);
            if (member) {
                arguments[0] = {object, std::move(bound), mentions_in(mentions, *object), element_of(text, *object)};
            }
            else if (callee->object && bound.object != nullptr) {
                // The callee's name, an object's or a member function's on `this`, uses that object.
                arguments[0] = {object, bound, {{bound, function.first}}};
            }
            else if (const auto* type = scopes_.enclosing_type(point); callee->object && type != nullptr) {
                arguments[0] = {nullptr, {type, {}}, {{{type, {}}, function.first}}};
            }
        }
        for (auto index = std::size_t{1}; index < arguments.size(); ++index) {
            arguments[index] = argument_of(text, call.children[index], mentions, paths, point);
        }
        check_arguments(source, passings(*callee, callee->object || !member), arguments, span);
    }

    // How `callee` takes each argument, the first its object when `object`
    // and else its first parameter.
    [[nodiscard]] static auto passings(const callee_info& callee, bool object)
        -> std::vector<std::optional<passing>> {
        auto result = std::vector<std::optional<passing>>{};
        if (object) result.push_back(callee.object);
        result.insert(result.end(), callee.parameters.begin(), callee.parameters.end());
        return result;
    }

    [[nodiscard]] auto argument_of(const expression_text& text, const expression& item,
                                   const std::vector<argument_mention>& mentions,
                                   const member_paths& paths, scope_point point) const
        -> call_argument {
        const auto* node = &item;
        if (node->kind == expression_kind::argument && !node->children.empty()) {
            node = &node->children.front();
        }
        return {node, bound_object(text, *node, point, paths), mentions_in(mentions, *node), element_of(text, *node)};
    }

    // The constructor call of the list `(a, b)`, or of the single value `value`.
    auto check_list(const parsed_expression& source, const expression& value, const callee_info& callee,
                    const std::vector<argument_mention>& mentions, const member_paths& paths,
                    scope_point point, source_span span) -> void {
        const auto list = value.kind == expression_kind::group && value.children.size() != 1;
        auto arguments = std::vector<call_argument>{};
        for (auto index = std::size_t{0}; index < (list ? value.children.size() : 1); ++index) {
            arguments.push_back(argument_of(source.tree(), list ? value.children[index] : value,
                                            mentions, paths, point));
        }
        check_arguments(source, passings(callee, false), arguments, span);
    }

    // Reports an argument passed `inout`, `out` or `move` that another
    // argument also mentions; `passed` is how the callee takes each argument.
    auto check_arguments(const parsed_expression& source, const std::vector<std::optional<passing>>& passed,
                         const std::vector<call_argument>& arguments, source_span span) -> void {
        const auto passing_of = [&](std::size_t index) {
            return index < passed.size() ? passed[index] : std::nullopt;
        };
        for (auto later = std::size_t{1}; later < arguments.size(); ++later) {
            for (auto earlier = std::size_t{0}; earlier < later; ++earlier) {
                // The token of `other` that overlaps the object `index` passes
                // exclusively, one shown other than by assumed accesses if there is one.
                const auto conflict = [&](std::size_t index, std::size_t other)
                    -> std::optional<std::pair<std::size_t, bool>> {
                    const auto& bound = arguments[index].binds;
                    const auto how = passing_of(index);
                    if (bound.object == nullptr || !how || !exclusive(*how)) return std::nullopt;
                    for (const auto shown : {true, false}) {
                        for (const auto& [access, token] : arguments[other].mentions) {
                            if (bound.overlaps(access, shown)) return std::pair{token, shown};
                        }
                    }
                    return std::nullopt;
                };
                const auto word = [&](std::size_t index) {
                    const auto how = *passing_of(index);
                    return how == passing::out ? "out" : how == passing::move ? "move" : "inout";
                };
                if (const auto found = conflict(earlier, later)) {
                    report(source, arguments[earlier], word(earlier), found->first, span, found->second);
                    break;
                }
                if (const auto found = conflict(later, earlier)) {
                    report(source, arguments[later], word(later), arguments[later].mentions.front().second, span,
                           found->second);
                    break;
                }
            }
        }
    }

    [[nodiscard]] static auto spell(const access_path& access) -> std::string {
        auto result = access.object->kind == scope_model::entry_kind::type ? std::string{}
                                                                           : access.object->name;
        for (const auto& part : access.parts) {
            if (part.starts_with('*')) result += "*";
            else result += (result.empty() || part.starts_with('[') ? "" : ".") + part;
        }
        return result.empty() ? "this" : result;
    }

    // `access` and its alternatives, as `a' or 'b`.
    [[nodiscard]] static auto spell_all(const access_path& access) -> std::string {
        auto result = spell(access);
        for (const auto& each : access.alternatives) result += "' or '" + spell(each);
        return result;
    }

    // Reports `argument` passed `passing` while the token `token` of another
    // argument uses its object; a warning unless `shown` other than by an
    // assumed call's result.
    auto report(const parsed_expression& source, const call_argument& argument,
                std::string_view passing, std::size_t token, source_span span, bool shown) -> void {
        const auto begin = source.position_of(token);
        const auto at = begin
            ? source_span{*begin, {begin->line, begin->column + static_cast<std::uint32_t>(
                                                     source.tree().tokens[token].text.size())}}
            : locate(source.tree(), token, span);
        diagnostics_.push_back({"exclusivity-violation", shown ? diagnostic_severity::error : diagnostic_severity::warning, at,
            "'" + (argument.element.empty() ? spell(argument.binds) + "'"
                                            : argument.element + "', which refers into '" + spell_all(argument.binds) + "',") +
                " is passed " + std::string{passing} + " and also used by another argument of the same call - copy what the other argument reads into a local before the call" +
                (shown ? "" : "; a call's result is only assumed to refer into it: " + std::string{assumed_origin})});
    }

    // The span of the expression token `index` of a text that does not know
    // where it begins, in the statement at `span`: the token with that text
    // and ordinal there.
    [[nodiscard]] auto locate(const expression_text& text, std::size_t index,
                              source_span span) const -> source_span {
        // Generated text has no tokens in the file.
        if (span.begin.column >= generated_column) return span;
        const auto word = token_text(text, index);
        auto ordinal = std::count_if(text.tokens.begin(), text.tokens.begin() +
            static_cast<std::ptrdiff_t>(index),
            [&](const auto& token) { return token.text == word; });
        const auto matches = [&](std::string_view candidate) {
            return candidate == word ||
                (candidate.starts_with(word) && (candidate.substr(word.size()).starts_with("::") ||
                                                 candidate.substr(word.size()) == "*"));
        };
        const auto key = [](source_position position) {
            return std::pair{position.line, position.column};
        };
        auto first = std::lower_bound(tokens_.begin(), tokens_.end(), span.begin,
            [&](const token& value, source_position position) {
                return key(value.span.begin) < key(position);
            });
        const auto limit = std::min<std::size_t>(tokens_.size(),
            static_cast<std::size_t>(first - tokens_.begin()) + text.tokens.size() + 8);
        for (auto position = static_cast<std::size_t>(first - tokens_.begin()); position < limit;
             ++position) {
            if (matches(tokens_[position].text) && ordinal-- == 0) return tokens_[position].span;
        }
        return span;
    }
};

}

auto check_exclusivity(const check_input& input, std::vector<diagnostic>& diagnostics) -> void {
    // Without Clang, as with `-translate-only`, there are no facts to check with.
    if (input.types == nullptr) return;
    const auto found = exclusivity_checker{input}.check();
    diagnostics.insert(diagnostics.end(), found.begin(), found.end());
}

}
