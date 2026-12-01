#include <cppfrontier/pipeline.hpp>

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
#include "known_types.hpp"
#include "mentions.hpp"
#include "scope_model.hpp"

namespace cppfrontier {
namespace {

using scope_entry = scope_model::entry;

// What an argument accesses: a local or parameter (`object`), or the enclosing
// type through `this` (`object` is the type), with `parts` the members named
// by `x.a.b` or `this.a.b`, outermost first, or empty for all of it.
struct access_path final {
    const scope_entry* object = nullptr;
    std::vector<std::string> parts;
    // For a name that refers to some element of a range or subscript path,
    // the access of that whole path.
    std::vector<access_path> within;

    // Whether one access is the other or contains it. Distinct members of one
    // element are disjoint, and an element overlaps any part of its container.
    // A constant subscript `[0]` is a part: the same one is the same element,
    // and two others may be too. A pointer's pointee `p*` is a part of `p`
    // that does not overlap the pointer itself.
    [[nodiscard]] auto overlaps(const access_path& other) const -> bool {
        if (object == nullptr || other.object == nullptr) return false;
        if (object == other.object) {
            const auto common = std::min(parts.size(), other.parts.size());
            for (auto index = std::size_t{0}; index < common; ++index) {
                if (parts[index] == other.parts[index]) continue;
                return parts[index].starts_with('[') && other.parts[index].starts_with('[');
            }
            const auto& longer = parts.size() > common ? parts : other.parts;
            return longer.size() == common || longer[common] != "*";
        }
        return (!within.empty() && within.front().overlaps(other)) ||
            (!other.within.empty() && overlaps(other.within.front()));
    }
};

// A mention in an argument: the object it accesses, at a token of the
// outermost text.
using argument_mention = std::pair<access_path, std::size_t>;

// The parts of each path `x.a.b`, `x[0].a` or `p*.a` of a text, by the token
// of `x`, without a member function it calls: members, integer-literal
// subscripts `[0]` and dereferences `*`.
using member_paths = std::unordered_map<std::size_t, std::vector<std::string>>;

auto paths_of(const expression_text& text) -> member_paths {
    auto result = member_paths{};
    const auto& tokens = text.tokens;
    const auto part = [&](const expression& node) -> std::optional<std::string> {
        if (node.kind == expression_kind::member && tokens[node.op].text == "." &&
            node.children.size() == 2 && is_single_name(node.children[1])) {
            return tokens[node.children[1].first].text;
        }
        if (node.kind == expression_kind::postfix && node.children.size() == 1 &&
            tokens[node.op].text == "*") {
            return "*";
        }
        if (node.kind == expression_kind::subscript && node.children.size() == 2) {
            const auto& index = node.children[1];
            if (index.kind == expression_kind::literal && index.last == index.first + 1 &&
                tokens[index.first].kind == expression_token_kind::number) {
                return "[" + tokens[index.first].text + "]";
            }
        }
        return std::nullopt;
    };
    const auto visit = [&](const auto& self, const expression& node, bool callee) -> void {
        if (node.kind == expression_kind::member || node.kind == expression_kind::subscript ||
            node.kind == expression_kind::postfix) {
            auto names = std::vector<std::string>{};
            const auto* object = &node;
            for (auto name = part(*object); name; name = part(*object)) {
                names.insert(names.begin(), std::move(*name));
                object = &object->children[0];
            }
            if (object != &node && is_single_name(*object)) {
                if (callee) names.pop_back();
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

// An argument of one call: the receiver of a member or UFCS call counts as the
// first argument.
struct call_argument final {
    const expression* node = nullptr;
    // The object the argument binds as a whole, when it is a name or a member
    // or subscript path rooted at one.
    access_path binds;
    // Every object a name mentioned anywhere in the argument accesses.
    std::vector<argument_mention> mentions;
};

// Rejects a call that passes an object `inout`, `out` or `move` to a function declared
// in this translation unit while another argument of the same call mentions
// the same object or a part of it. Cpp2 does not mark `inout` at the call
// site, so the parameter passing comes from the callee's declaration, and a
// call whose callee cannot be resolved is not checked.
class exclusivity_checker final {
public:
    exclusivity_checker(const ir_program& program, const scope_model& scopes,
                        const token_list& tokens)
        : program_{program}, tokens_{tokens}, scopes_{scopes}, types_{program, scopes} {}

    auto check() -> std::vector<diagnostic> {
        // A generated member may share its source member's body, which is checked once.
        auto checked = std::set<const function_body*>{};
        ir_detail::visit_declarations(program_.declarations,
            [&](const ir_declaration& declaration) {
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
                            const auto* form =
                                std::get_if<statement::declaration_form>(&value->form);
                            if (form == nullptr || !form->declaration ||
                                !form->declaration->is_named_return) {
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
                    if (checked.insert(declaration.function_statements.get()).second) {
                        ir_detail::visit_statements(declaration.function_statements->statements,
                            [&](const statement& value) { check(value); });
                    }
                }
                else if (!declaration.is_generated && !declaration.body.empty() &&
                         (declaration.kind == declaration_kind::object ||
                          declaration.kind == declaration_kind::function)) {
                    check(declaration.body, scopes_.inside(declaration.symbol),
                          declaration.span,
                          declaration.kind == declaration_kind::object ? &declaration.type
                                                                        : nullptr);
                }
            });
        return std::move(diagnostics_);
    }

private:
    const ir_program& program_;
    const token_list& tokens_;
    const scope_model& scopes_;
    known_types types_;
    std::vector<diagnostic> diagnostics_;
    // The loop of each range parameter seen.
    std::unordered_map<const parameter*, const statement*> loops_;
    // The names whose initializers access_at is following.
    mutable std::vector<const scope_entry*> following_;
    // The captures of the function expression being checked, each an object
    // of its own.
    std::map<std::string, scope_entry, std::less<>> captures_;

    auto check(const statement& value) -> void {
        const auto point = scopes_.at(value);
        const auto check_text = [&](const parsed_expression& text, scope_point at,
                                    const type_id* constructed = nullptr) {
            check(text, at, value.span, constructed);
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
                    check_text(form.declaration->initializer, point, &form.declaration->type);
                }
            }
            else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
                check_text(form.initializer, point);
            }
            else if constexpr (std::is_same_v<form_type, statement::block_form>) {
                for (const auto& parameter : form.parameters) {
                    check_text(parameter.initializer, scopes_.at(parameter),
                               constructs_from_list(parameter) ? &parameter.value.type : nullptr);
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
    // initializes an object of type `constructed` when it is not null.
    auto check(const parsed_expression& source, scope_point point, source_span span,
               const type_id* constructed = nullptr) -> void {
        if (!point.valid()) return;
        const auto& text = source.tree();
        // The mentions that are uses, including those in captures and string
        // interpolations, in token order.
        auto paths = std::unordered_map<const expression_text*, member_paths>{};
        paths.emplace(&text, paths_of(text));
        auto mentions = std::vector<argument_mention>{};
        for_each_mention(text, [&](const mention& value) {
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
                const auto access = access_of(name, point, {});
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
            if (node.kind == expression_kind::call || node.kind == expression_kind::typed_value) {
                check_call(source, node, mentions, paths.at(&text), point, span);
            }
            for (const auto& child : node.children) self(self, child);
        };
        visit(visit, text.root);
        // `v: T = (a, b)` calls a constructor of `T`.
        const auto* whole = constructed != nullptr ? whole_expression(text) : nullptr;
        if (whole != nullptr && whole->kind == expression_kind::group &&
            whole->children.size() > 1) {
            check_list(source, *whole, types_.constructors({*constructed, point},
                                                           whole->children.size()),
                       mentions, paths.at(&text), point, span);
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

    // Adds the uses of the names that the alternatives of each inspect in
    // `node` bind (experiment `patterns`), which refer into its subject, as
    // uses of the subject. `enclosing` holds the names that enclosing
    // alternatives bind, innermost last, with their subjects, so a nested
    // inspect of one has the enclosing subject.
    using bound_subjects = std::vector<std::pair<std::string_view, access_path>>;
    auto inspect_bindings(const expression_text& text, const expression& node, scope_point point,
                          const member_paths& paths, std::vector<argument_mention>& mentions,
                          const bound_subjects& enclosing = {}) const -> void {
        if (node.kind == expression_kind::inspect && node.children.size() > 2) {
            const auto subject = subject_object(text, node.children[0], point, paths, enclosing);
            for (auto index = std::size_t{2}; index < node.children.size(); ++index) {
                const auto& alternative = node.children[index];
                if (alternative.kind != expression_kind::alternative) continue;
                const auto parts = inspect_alternative_of(text.tokens, alternative);
                auto names = bound_names(text, parts);
                for (const auto* pattern : parts.patterns) {
                    inspect_bindings(text, *pattern, point, paths, mentions, enclosing);
                }
                auto inner = enclosing;
                for (const auto name : names) inner.emplace_back(name, subject);
                for (const auto* used : {parts.guard, parts.value}) {
                    if (used == nullptr) continue;
                    if (subject.object != nullptr && !names.empty()) {
                        uses_of(text, *used, names, subject, mentions);
                    }
                    inspect_bindings(text, *used, point, paths, mentions, inner);
                }
            }
            inspect_bindings(text, node.children[0], point, paths, mentions, enclosing);
            return;
        }
        for (const auto& child : node.children) {
            inspect_bindings(text, child, point, paths, mentions, enclosing);
        }
    }

    // The object an inspect's subject refers into: that of an enclosing
    // alternative's subject for a name it binds, `m` or `m.x`, else its own.
    [[nodiscard]] auto subject_object(const expression_text& text, const expression& node,
                                      scope_point point, const member_paths& paths,
                                      const bound_subjects& enclosing) const -> access_path {
        const auto* root = &node;
        while ((root->kind == expression_kind::member || root->kind == expression_kind::subscript ||
                root->kind == expression_kind::group) && !root->children.empty()) {
            root = &root->children.front();
        }
        if (single_name(text, *root)) {
            const auto name = std::string_view{text.tokens[root->first].text};
            for (auto bound = enclosing.rbegin(); bound != enclosing.rend(); ++bound) {
                if (bound->first == name) return bound->second;
            }
        }
        return bound_object(text, node, point, paths);
    }

    [[nodiscard]] static auto bound_names(const expression_text& text,
                                          const inspect_alternative& parts)
        -> std::vector<std::string_view> {
        auto result = std::vector<std::string_view>{};
        if (parts.binding != nullptr) result.push_back(text.tokens[parts.binding->first].text);
        if (parts.destructuring != nullptr) {
            for (const auto& item : parts.destructuring->children) {
                result.push_back(text.tokens[item.first].text);
            }
        }
        return result;
    }

    // Adds each use in `node` of one of `names` as a use of `subject`, except
    // in a compile-time context, as a member name or where a nested
    // alternative binds the name again.
    static auto uses_of(const expression_text& text, const expression& node,
                        std::vector<std::string_view> names, const access_path& subject,
                        std::vector<argument_mention>& mentions) -> void {
        if (node.kind == expression_kind::alternative) {
            for (const auto name : bound_names(text, inspect_alternative_of(text.tokens, node))) {
                std::erase(names, name);
            }
        }
        if (node.kind == expression_kind::name && node.last == node.first + 1 &&
            std::find(names.begin(), names.end(), text.tokens[node.first].text) != names.end()) {
            mentions.emplace_back(subject, node.first);
            return;
        }
        for (auto index = std::size_t{0}; index < node.children.size(); ++index) {
            if (compile_time_child(text, node, index) ||
                (node.kind == expression_kind::member && index == 1)) {
                continue;
            }
            uses_of(text, node.children[index], names, subject, mentions);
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

    // Whether `function` names a member function of the enclosing type `type`.
    [[nodiscard]] auto is_member_function(const scope_entry& function,
                                          const scope_entry* type) const -> bool {
        if (type == nullptr || !is_member(function, *type)) return false;
        const auto candidates = types_.overloads(&function);
        return std::any_of(candidates.begin(), candidates.end(),
            [](const auto* value) { return cppfrontier::receiver(*value) != nullptr; });
    }

    // The access of the name at token `index`, with its members in `paths`:
    // `this` or a local, parameter or member, or its part `this.a`, `x.a.b`.
    [[nodiscard]] auto access_at(const expression_text& text, std::size_t index,
                                 scope_point point, const member_paths& paths) const
        -> access_path {
        const auto path = paths.find(index);
        return access_of(token_text(text, index), point,
                         path != paths.end() ? path->second : std::vector<std::string>{});
    }

    // The access of the possibly qualified `name` with the members `parts`.
    [[nodiscard]] auto access_of(std::string_view name, scope_point point,
                                 std::vector<std::string> parts) const -> access_path {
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
            return is_member_function(*found, type) ? access_path{type, {}} : access_path{};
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
            auto access = bound_object(initializer, *root, referred->point,
                                       paths_of(initializer), &referred->exact);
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
    // is visibly a reference, or a let-else name or a pattern test's binding,
    // which refers into the value it tests. A statement parameter or local
    // initialized by a for-comprehension is an element of its range.
    [[nodiscard]] auto referent(const scope_entry& value) const -> std::optional<referred_text> {
        const auto* parameter = value.declared_parameter;
        const auto refers = [&](const cppfrontier::parameter& found, scope_point point) {
            return (found.passing != passing_style::copy && found.passing != passing_style::move &&
                    found.passing != passing_style::out) ||
                is_reference_type(found.type, scopes_, point);
        };
        if (value.kind == scope_model::entry_kind::statement_parameter && parameter != nullptr) {
            const auto* form = value.declaring_statement != nullptr
                ? std::get_if<statement::block_form>(&value.declaring_statement->form) : nullptr;
            if (form == nullptr) return std::nullopt;
            for (const auto& found : form->parameters) {
                if (&found.value != parameter) continue;
                const auto point = scopes_.at(found);
                if (const auto* range = comprehension_range(found.initializer, point)) {
                    return referred_text{&found.initializer, point, false, range};
                }
                if (constructs_from_list(found) || !refers(found.value, point)) return std::nullopt;
                return referred_text{&found.initializer, point};
            }
            return std::nullopt;
        }
        if (parameter != nullptr) {
            const auto loop = loops_.find(parameter);
            if (loop == loops_.end()) return std::nullopt;
            const auto point = scopes_.at(*loop->second);
            if (!refers(*parameter, point)) return std::nullopt;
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
        if (const auto* range = comprehension_range(data.initializer, point)) {
            return referred_text{&data.initializer, point, false, range};
        }
        if (!is_reference_type(data.type, scopes_, point)) return std::nullopt;
        return referred_text{&data.initializer, point};
    }

    // The range of `text` at `point` when it is a for-comprehension over a
    // source that is visibly a range, a view whose elements are those of the
    // range, through a range that is itself one; else null, as for an
    // optional source, whose comprehension holds a value of its own.
    [[nodiscard]] auto comprehension_range(const parsed_expression& text,
                                           scope_point point) const -> const expression* {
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
        return types_.is_range(text.tree(), *range, point) ? range : nullptr;
    }

    // The object a name, member path or subscript path binds as a whole.
    // `exact` is cleared when the path holds a subscript other than a part `[0]`.
    [[nodiscard]] auto bound_object(const expression_text& text, const expression& node,
                                    scope_point point, const member_paths& paths,
                                    bool* exact = nullptr) const -> access_path {
        const auto* root = &node;
        auto subscripts = std::ptrdiff_t{0};
        while (root->kind == expression_kind::member || root->kind == expression_kind::subscript ||
               root->kind == expression_kind::group ||
               (root->kind == expression_kind::postfix && text.tokens[root->op].text == "*")) {
            if (root->children.empty()) return {};
            if (root->kind == expression_kind::subscript) ++subscripts;
            root = &root->children.front();
        }
        if (exact != nullptr && subscripts > 0) {
            const auto path = paths.find(root->first);
            if (path == paths.end() || std::ranges::count_if(path->second, [](const auto& part) {
                    return part.starts_with('[');
                }) != subscripts) {
                *exact = false;
            }
        }
        if (single_name(text, *root)) return access_at(text, root->first, point, paths);
        const auto name = qualified_name(text, *root);
        return name.empty() ? access_path{} : access_of(name, point, {});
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
        const auto candidates = types_.callees(text, call, point);
        if (candidates.functions.empty()) return;
        // `:T = (a, b)` calls a constructor of `T`.
        if (call.kind == expression_kind::typed_value) {
            check_list(source, call.children[1], candidates, mentions, paths, point, span);
            return;
        }
        // Argument 0 is the receiver: the object of `x.f()` or of `f(x)` that
        // calls `f.operator()`, or the implicit `this` of an unqualified member
        // function call, which no token spells.
        auto arguments = std::vector<call_argument>(call.children.size());
        const auto& callee = call.children.front();
        if (candidates.receiver) {
            const auto* object = callee.kind == expression_kind::member ? &callee.children.front()
                                                                        : &callee;
            // `(x).f()`, or `(move x).f()`.
            while ((object->kind == expression_kind::group ||
                    object->kind == expression_kind::argument) && object->children.size() == 1) {
                object = &object->children.front();
            }
            arguments[0] = {object, bound_object(text, *object, point, paths),
                            mentions_in(mentions, *object)};
        }
        else if (const auto* type = scopes_.enclosing_type(point);
                 callee.kind == expression_kind::name && type != nullptr &&
                 !candidates.constructs &&
                 std::any_of(candidates.functions.begin(), candidates.functions.end(),
                     [](const auto* value) { return cppfrontier::receiver(*value) != nullptr; })) {
            arguments[0] = {nullptr, {type, {}}, {{{type, {}}, callee.first}}};
        }
        for (auto index = std::size_t{1}; index < call.children.size(); ++index) {
            arguments[index] = argument_of(text, call.children[index], mentions, paths, point);
        }
        check_arguments(source, candidates, arguments, span);
    }

    [[nodiscard]] auto argument_of(const expression_text& text, const expression& item,
                                   const std::vector<argument_mention>& mentions,
                                   const member_paths& paths, scope_point point) const
        -> call_argument {
        const auto* node = &item;
        if (node->kind == expression_kind::argument && !node->children.empty()) {
            node = &node->children.front();
        }
        return {node, bound_object(text, *node, point, paths), mentions_in(mentions, *node)};
    }

    // The constructor call of the list `(a, b)`, or of the single value `value`.
    auto check_list(const parsed_expression& source, const expression& value,
                    const call_candidates& candidates,
                    const std::vector<argument_mention>& mentions, const member_paths& paths,
                    scope_point point, source_span span) -> void {
        if (candidates.functions.empty()) return;
        const auto list = value.kind == expression_kind::group && value.children.size() != 1;
        auto arguments = std::vector<call_argument>(1);
        for (auto index = std::size_t{0}; index < (list ? value.children.size() : 1); ++index) {
            arguments.push_back(argument_of(source.tree(), list ? value.children[index] : value,
                                            mentions, paths, point));
        }
        check_arguments(source, candidates, arguments, span);
    }

    // Reports an argument passed `inout`, `out` or `move` that another
    // argument also mentions.
    auto check_arguments(const parsed_expression& source, const call_candidates& candidates,
                         const std::vector<call_argument>& arguments, source_span span) -> void {
        // Whether every candidate passes the argument `index` as `passing`, or
        // for `inout`, as any of `inout`, `out` and `move`, which may change it.
        const auto passed = [&](std::size_t index, passing_style passing) {
            return !candidates.unseen_function &&
                candidates.all_bind(index, [&](const parameter& found) {
                    return found.passing == passing ||
                        (passing == passing_style::inout &&
                         (found.passing == passing_style::out ||
                          found.passing == passing_style::move));
                });
        };
        for (auto later = std::size_t{1}; later < arguments.size(); ++later) {
            for (auto earlier = std::size_t{0}; earlier < later; ++earlier) {
                // The token of `other` that overlaps the object `index` passes exclusively.
                const auto conflict = [&](std::size_t index, std::size_t other)
                    -> std::optional<std::size_t> {
                    const auto& bound = arguments[index].binds;
                    if (bound.object == nullptr || !passed(index, passing_style::inout)) {
                        return std::nullopt;
                    }
                    for (const auto& [access, token] : arguments[other].mentions) {
                        if (bound.overlaps(access)) return token;
                    }
                    return std::nullopt;
                };
                const auto word = [&](std::size_t index) {
                    return passed(index, passing_style::out) ? "out"
                        : passed(index, passing_style::move) ? "move" : "inout";
                };
                if (const auto token = conflict(earlier, later)) {
                    report(source, arguments[earlier].binds, word(earlier), *token, span);
                    break;
                }
                if (conflict(later, earlier)) {
                    report(source, arguments[later].binds, word(later),
                           arguments[later].mentions.front().second, span);
                    break;
                }
            }
        }
    }

    [[nodiscard]] static auto spell(const access_path& access) -> std::string {
        auto result = access.object->kind == scope_model::entry_kind::type ? std::string{}
                                                                           : access.object->name;
        for (const auto& part : access.parts) {
            result += (result.empty() || part.starts_with('[') || part == "*" ? "" : ".") + part;
        }
        return result.empty() ? "this" : result;
    }

    auto report(const parsed_expression& source, const access_path& object,
                std::string_view passing, std::size_t token, source_span span) -> void {
        const auto begin = source.position_of(token);
        const auto at = begin
            ? source_span{*begin, {begin->line, begin->column + static_cast<std::uint32_t>(
                                                     source.tree().tokens[token].text.size())}}
            : locate(source.tree(), token, span);
        diagnostics_.push_back({"exclusivity-violation", diagnostic_severity::error, at,
            "'" + spell(object) + "' is passed " + std::string{passing} +
                " and also used by another argument of the same call"});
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

auto check_exclusivity(const ir_program& program, const scope_model& scopes,
                       const token_list& tokens) -> std::vector<diagnostic> {
    return exclusivity_checker{program, scopes, tokens}.check();
}

}
