#include "scope_model.hpp"

#include <cppfrontier/expression.hpp>

#include "cpp1_text.hpp"
#include "ir_walk.hpp"

#include <algorithm>
#include <iterator>
#include <set>
#include <unordered_set>
#include <utility>

namespace cppfrontier {

namespace {

auto before(const source_position& left, const source_position& right) -> bool {
    return left.line != right.line ? left.line < right.line : left.column < right.column;
}

auto contains(const source_span& outer, const source_position& inner) -> bool {
    return !before(inner, outer.begin) && !before(outer.end, inner);
}

auto is_function_expression(const ir_declaration& declaration) -> bool {
    return is_function_expression_name(declaration.name);
}

// The part of a qualified name that begins at `begin`, with `begin` moved
// past its `::`, else npos: `N::f<T>` has the parts `N` and `f`, and a
// leading `::` gives an empty first part.
auto qualified_part(std::string_view name, std::size_t& begin) -> std::string_view {
    auto depth = 0;
    auto part = name.substr(begin);
    begin = std::string_view::npos;
    for (auto index = std::size_t{0}; index < part.size(); ++index) {
        if (part[index] == '<') ++depth;
        else if (part[index] == '>') --depth;
        else if (depth == 0 && part.compare(index, 2, "::") == 0) {
            begin = name.size() - part.size() + index + 2;
            part = part.substr(0, index);
            break;
        }
    }
    part = part.substr(0, part.find('<'));
    while (!part.empty() && part.back() == ' ') part.remove_suffix(1);
    while (!part.empty() && part.front() == ' ') part.remove_prefix(1);
    return part;
}

auto entry_kind_of(declaration_kind kind) -> scope_model::entry_kind {
    switch (kind) {
    case declaration_kind::function: return scope_model::entry_kind::function;
    case declaration_kind::namespace_node: return scope_model::entry_kind::namespace_node;
    case declaration_kind::type: return scope_model::entry_kind::type;
    case declaration_kind::concept_declaration: return scope_model::entry_kind::concept_declaration;
    case declaration_kind::using_declaration: return scope_model::entry_kind::using_name;
    case declaration_kind::object: break;
    }
    return scope_model::entry_kind::object;
}

// A Cpp1 alias is a type, as a Cpp2 one is.
auto cpp1_entry_kind(cpp1_model::declaration_kind kind) -> scope_model::entry_kind {
    using cpp1_kind = cpp1_model::declaration_kind;
    switch (kind) {
    case cpp1_kind::type:
    case cpp1_kind::alias: return scope_model::entry_kind::type;
    case cpp1_kind::concept_declaration: return scope_model::entry_kind::concept_declaration;
    case cpp1_kind::namespace_node: return scope_model::entry_kind::namespace_node;
    case cpp1_kind::using_name: return scope_model::entry_kind::using_name;
    case cpp1_kind::function: return scope_model::entry_kind::function;
    case cpp1_kind::object: break;
    }
    return scope_model::entry_kind::object;
}

constexpr auto none = scope_point::none;

// The source span of token `index` of `text`, which knows where it is written.
auto token_span(const expression_text& text, std::size_t index) -> std::optional<source_span> {
    if (const auto* rewritten = text.rewritten_at(index)) return rewritten->span;
    const auto begin = text.position_of(index);
    if (!begin) return std::nullopt;
    auto end = *begin;
    const auto& token = text.tokens[index];
    for (const auto value : token.spelling.empty() ? token.text : token.spelling) {
        if (value == '\n') {
            ++end.line;
            end.column = 1;
        }
        else {
            ++end.column;
        }
    }
    return source_span{*begin, end};
}

// The type of the name `as n` of an inspect alternative or a pattern test
// binds: `T` for one type pattern, `is T as n`, which binds `s as T`; else
// deduced, as the subject that another pattern binds.
auto binding_type(const expression_text& text, const inspect_alternative& parts) -> type_id {
    const auto& patterns = parts.patterns;
    if (patterns.size() != 1 || parts.wildcard ||
        patterns.front()->kind != expression_kind::sequence) {
        return parse_type("auto");
    }
    return parse_type(text.tokens, patterns.front()->first, patterns.front()->last);
}

// The type of the name `name` that a pattern test in `node` binds by `as`,
// or none.
auto tested_binding_type(const expression_text& text, const expression& node,
                         std::string_view name) -> std::optional<type_id> {
    if (node.kind == expression_kind::pattern_test && node.children.size() > 1) {
        const auto parts = inspect_alternative_of(text.tokens, node.children[1]);
        if (parts.binding != nullptr && text.tokens[parts.binding->first].text == name) {
            return binding_type(text, parts);
        }
    }
    for (const auto& child : node.children) {
        if (auto found = tested_binding_type(text, child, name)) return found;
    }
    return std::nullopt;
}

// The names an inspect alternative or a for-comprehension binds, each with
// its type, and the span they are in scope in: from the first name to the
// end of the alternative or comprehension.
struct expression_bindings final {
    struct name final {
        std::string text;
        source_span span;
        type_id type;
    };
    source_span span;
    std::vector<name> names;
};

// The bindings of the alternatives and comprehensions in `node`; those of
// the alternative of a condition's pattern test (`v is T as n`) are the
// statement's.
auto add_expression_bindings(const expression_text& text, const expression& node, bool tested,
                             std::vector<expression_bindings>& result) -> void {
    auto names = std::vector<std::pair<std::size_t, type_id>>{};
    const auto name = [&](const expression* value, type_id type = parse_type("auto")) {
        if (value != nullptr && value->last == value->first + 1 &&
            text.tokens[value->first].kind == expression_token_kind::identifier &&
            text.tokens[value->first].text != "_") {
            names.emplace_back(value->first, std::move(type));
        }
    };
    if (node.kind == expression_kind::comprehension && node.children.size() > 1) {
        name(&node.children[1]);
    }
    else if (node.kind == expression_kind::alternative && !tested) {
        const auto parts = inspect_alternative_of(text.tokens, node);
        if (parts.destructuring != nullptr) {
            for (const auto& item : parts.destructuring->children) name(&item);
        }
        name(parts.binding, binding_type(text, parts));
    }
    const auto last = node.last > node.first ? token_span(text, node.last - 1) : std::nullopt;
    if (!names.empty() && last) {
        auto bound = expression_bindings{};
        for (auto& [index, type] : names) {
            if (const auto span = token_span(text, index)) {
                bound.names.push_back({text.tokens[index].text, *span, std::move(type)});
            }
        }
        if (!bound.names.empty()) {
            bound.span = {bound.names.front().span.begin, last->end};
            result.push_back(std::move(bound));
        }
    }
    for (const auto& child : node.children) {
        add_expression_bindings(text, child, node.kind == expression_kind::pattern_test, result);
    }
}

}

scope_model::scope_model(const ir_program& program) {
    static_cast<void>(add_scope(scope_kind::namespace_scope, none, none, {}, false));
    for (const auto& value : program.symbols) {
        if (value.id != invalid_symbol && value.parent != invalid_symbol) {
            parameter_symbols_[{value.name, value.span.begin.line, value.span.begin.column}]
                .push_back(&value);
        }
    }
    auto function_expressions = std::vector<const ir_declaration*>{};
    for (const auto& declaration : program.declarations) {
        if (is_function_expression(declaration) && !declaration.template_parameters.empty()) {
            generic_function_expressions_.insert(declaration.name);
        }
    }
    for (const auto& declaration : program.declarations) {
        if (is_function_expression(declaration)) function_expressions.push_back(&declaration);
        else add_declaration(declaration, 0, false);
    }
    // The function expressions and the names that expressions bind, each
    // site once, enclosing ones first, so a nested one is placed inside its parent.
    auto bindings = std::vector<expression_bindings>{};
    ir_detail::visit_source_texts(program, [&](const expression_text& text) {
        add_expression_bindings(text, text.root, false, bindings);
    });
    struct site final {
        source_span span;
        const ir_declaration* function_expression = nullptr;
        const expression_bindings* bound = nullptr;
    };
    auto sites = std::vector<site>{};
    for (const auto* declaration : function_expressions) {
        sites.push_back({declaration->span, declaration, nullptr});
    }
    for (const auto& bound : bindings) sites.push_back({bound.span, nullptr, &bound});
    std::stable_sort(sites.begin(), sites.end(), [](const site& left, const site& right) {
        if (before(left.span.begin, right.span.begin)) return true;
        if (before(right.span.begin, left.span.begin)) return false;
        return before(right.span.end, left.span.end);
    });
    for (auto index = std::size_t{0}; index < sites.size(); ++index) {
        if (const auto* bound = sites[index].bound) {
            // A generated declaration's copy of a source text binds nothing more.
            if (index > 0 && sites[index - 1].bound != nullptr &&
                !before(sites[index - 1].span.begin, bound->span.begin)) {
                continue;
            }
            const auto point = at(bound->span.begin);
            if (!point.valid() || point.ordinal >= scopes_[point.scope].items.size()) continue;
            const auto scope = add_scope(scope_kind::statement_parameters, point.scope,
                                         point.ordinal, {bound->span}, false);
            for (const auto& name : bound->names) {
                auto value = entry{};
                value.name = name.text;
                value.span = name.span;
                value.scope = scope;
                value.ordinal = add_item(scope, name.span);
                value.type = name.type;
                value.is_expression_binding = true;
                static_cast<void>(add_entry(std::move(value)));
            }
            // The rest is an item after the names, outside their declarations.
            const auto rest = bound->names.back().span.end;
            static_cast<void>(add_item(scope, {rest, rest}));
            continue;
        }
        const auto* declaration = sites[index].function_expression;
        auto point = at(declaration->span.begin);
        if (!point.valid()) point = {0, none};
        const auto scope = add_function_scope(*declaration, scope_kind::function_expression,
                                              point.scope, point.ordinal, false);
        // Each capture `_N` is an entry of the scope, which lookup does not
        // find: the name table binds the body's `_N` to its capture.
        if (const auto* expression = find_function_expression(program.function_expressions,
                                                              declaration->name)) {
            for (const auto& capture : expression->captures) {
                auto value = entry{};
                value.name = capture.name;
                value.span.begin = value.span.end =
                    capture.expression.position_of(0).value_or(declaration->span.begin);
                value.scope = scope;
                value.ordinal = 0;
                value.declared_capture = &capture;
                capture_entries_.try_emplace(&capture, entries_.size());
                entries_.push_back(std::move(value));
            }
        }
        scopes_[scope].in_default_argument =
            default_argument_expressions_.contains(declaration->name);
    }
    // The declarations of included headers, whose scopes hold no source
    // position.
    including_ = true;
    for (const auto& declaration : program.included) add_declaration(declaration, 0, true);
    including_ = false;
    default_argument_expressions_.clear();
    parameter_symbols_.clear();
    for (const auto& declaration : program.cpp1.declarations) {
        if (!declaration.at_namespace_scope) continue;
        auto value = entry{};
        value.name = declaration.name;
        value.kind = cpp1_entry_kind(declaration.kind);
        value.span.begin = value.span.end = {declaration.line, 1};
        value.cpp1 = &declaration;
        value.included = declaration.included;
        cpp1_names_[declaration.space.empty() ? declaration.name
                                              : declaration.space + "::" + declaration.name]
            .push_back(cpp1_entries_.size());
        cpp1_entries_.push_back(std::move(value));
    }
    // The namespace scopes by qualified name, which Cpp1 namespace braces of
    // that name reopen.
    if (!cpp1_entries_.empty()) {
        auto paths = std::unordered_map<std::string, std::vector<std::size_t>>{};
        auto path_of = std::vector<std::string>(scopes_.size());
        for (auto scope = std::size_t{0}; scope < scopes_.size(); ++scope) {
            const auto& value = scopes_[scope];
            if (value.kind != scope_kind::namespace_scope) continue;
            if (value.parent != none && value.owner != none) {
                const auto& outer = path_of[value.parent];
                path_of[scope] = (outer.empty() ? "" : outer + "::") + entries_[value.owner].name;
            }
            paths[path_of[scope]].push_back(scope);
        }
        // The Cpp1 namespaces that Cpp1 using-directives in namespace braces
        // nominate, with the namespaces of those braces, for whose lookups
        // their names count as declared there.
        auto joins = std::unordered_map<std::string, std::vector<std::string>>{};
        for (const auto& directive : program.cpp1.using_directives) {
            if (!directive.at_namespace_scope || directive.space.empty()) continue;
            const auto rooted = directive.target.starts_with("::");
            const auto target = rooted ? directive.target.substr(2) : directive.target;
            for (auto outer = rooted ? std::string{} : directive.space;;) {
                const auto named = outer.empty() ? target : outer + "::" + target;
                const auto found = cpp1_names_.find(named);
                if (found != cpp1_names_.end() &&
                    std::ranges::any_of(found->second, [&](std::size_t index) {
                        return cpp1_entries_[index].kind == entry_kind::namespace_node;
                    })) {
                    joins[named].push_back(directive.space);
                    break;
                }
                if (outer.empty()) break;
                const auto last = outer.rfind("::");
                outer = last == std::string::npos ? std::string{} : outer.substr(0, last);
            }
        }
        for (const auto& value : cpp1_entries_) {
            const auto declare = [&](const std::string& space) {
                const auto found = paths.find(space);
                if (found == paths.end()) return;
                for (const auto scope : found->second) {
                    cpp1_declared_[value.name].emplace_back(scope, value.kind);
                }
            };
            declare(value.cpp1->space);
            if (const auto joined = joins.find(value.cpp1->space); joined != joins.end()) {
                for (const auto& space : joined->second) declare(space);
            }
        }
    }
    // A Cpp1 using-directive at file scope, or in an inline namespace there,
    // applies to the whole file; one
    // that names no namespace declared here nominates Cpp1 code's names.
    for (const auto& directive : program.cpp1.using_directives) {
        if (!directive.at_namespace_scope || !directive.scope.empty()) continue;
        scopes_[0].using_namespaces.push_back({0, directive.target, none});
    }
    // Each using-directive names the namespace its target finds where it
    // appears, through the directives resolved before it.
    for (auto changed = true; changed;) {
        changed = false;
        for (auto scope = std::size_t{0}; scope < scopes_.size(); ++scope) {
            for (auto& directive : scopes_[scope].using_namespaces) {
                if (directive.named != none) continue;
                const auto* named =
                    qualified(directive.target, {scope, directive.ordinal}, finds::name_space);
                if (named != nullptr) named = resolve(*named);
                if (named == nullptr || named->inner == none) continue;
                directive.named = named->inner;
                changed = true;
            }
        }
    }
    // The names whose declarations in a namespace disagree in kind across
    // the branches of an `#if` group, as `k: int = 1;` and `k: type == int;`.
    for (auto& value : scopes_) {
        if (value.kind != scope_kind::namespace_scope) continue;
        for (const auto& [name, indexes] : value.names) {
            const auto kind_of = [&](std::size_t index) { return resolve(entries_[index])->kind; };
            if (std::ranges::all_of(indexes, [&](std::size_t index) {
                    return kind_of(index) == kind_of(indexes.front());
                })) {
                continue;
            }
            for (auto left = indexes.begin(); left != indexes.end(); ++left) {
                if (std::any_of(std::next(left), indexes.end(), [&](std::size_t right) {
                        return kind_of(*left) != kind_of(right) &&
                            program.cpp1.regions.excludes(entries_[*left].span.begin.line,
                                                          entries_[right].span.begin.line);
                    })) {
                    value.unknown_kinds.insert(name);
                    break;
                }
            }
        }
    }
    // A template parameter whose kind names a concept, `T: C`, is a type.
    for (auto& value : entries_) {
        if (value.kind != entry_kind::template_parameter || value.type.kind != type_kind::name) {
            continue;
        }
        const auto* found = lookup(name_without_arguments(value.type), value.point());
        if (found != nullptr) found = resolve(*found);
        if (found == nullptr || found->kind != entry_kind::concept_declaration) continue;
        value.concept_type = std::exchange(value.type, {});
        value.is_constant = false;
    }
    unseen_bases_.assign(scopes_.size(), false);
    auto known = std::vector<std::uint8_t>(scopes_.size(), 0);
    for (auto scope = std::size_t{0}; scope < scopes_.size(); ++scope) {
        if (scopes_[scope].kind == scope_kind::type && scopes_[scope].owner != none) {
            auto cut = false;
            unseen_bases_[scope] = has_unseen_base(scope, known, cut);
        }
    }
    built_ = true;
}

auto scope_model::add_scope(scope_kind kind, std::size_t parent, std::size_t anchor,
                            std::vector<source_span> spans, bool generated) -> std::size_t {
    const auto index = scopes_.size();
    scopes_.push_back({kind, parent, anchor, std::move(spans), {}, {}, {}, false, generated, none});
    if (parent == none) return index;
    scopes_[parent].children.push_back(index);
    if (kind == scope_kind::namespace_scope) {
        for (auto outer = parent; outer != none && !scopes_[outer].nests_namespace;
             outer = scopes_[outer].parent) {
            scopes_[outer].nests_namespace = true;
        }
    }
    if (generated) return index;
    if (kind == scope_kind::block || kind == scope_kind::statement_parameters) {
        scopes_[parent].items[anchor].blocks.push_back(index);
    }
    else {
        for (const auto& span : scopes_[index].spans) add_region(parent, span, index);
    }
    return index;
}

auto scope_model::add_item(std::size_t scope, source_span span) -> std::size_t {
    auto& owner = scopes_[scope];
    const auto index = owner.items.size();
    const auto sorted = owner.sorted_items.empty() || [&] {
        const auto& last = owner.items[owner.sorted_items.back()].span;
        return !before(span.begin, last.begin) && (ordered(scope) || !before(span.end, last.end));
    }();
    (sorted ? owner.sorted_items : owner.unsorted_items).push_back(index);
    owner.items.push_back({span, {}});
    return index;
}

auto scope_model::add_region(std::size_t scope, source_span span, std::size_t child) -> void {
    auto& regions = scopes_[scope].regions;
    const auto position = std::upper_bound(regions.begin(), regions.end(), span.begin,
        [](const source_position& value, const auto& region) {
            return before(value, region.first.begin);
        });
    if ((position != regions.begin() && !before(std::prev(position)->first.end, span.begin)) ||
        (position != regions.end() && !before(span.end, position->first.begin))) {
        scopes_[scope].overlapping_regions.emplace_back(span, child);
    }
    else {
        regions.insert(position, {span, child});
    }
}

auto scope_model::parameter_symbol(const parameter& value,
                                   std::optional<symbol_id> parent) const -> symbol_id {
    const auto found = parameter_symbols_.find(
        {value.name, value.name_span.begin.line, value.name_span.begin.column});
    if (found == parameter_symbols_.end()) return invalid_symbol;
    for (const auto* candidate : found->second) {
        if (!parent || candidate->parent == *parent) return candidate->id;
    }
    return invalid_symbol;
}

auto scope_model::template_parameter_symbol(const template_parameter& value,
                                            symbol_id parent) const -> symbol_id {
    const auto found = parameter_symbols_.find(
        {value.name, value.name_span.begin.line, value.name_span.begin.column});
    if (found == parameter_symbols_.end()) return invalid_symbol;
    for (const auto* candidate : found->second) {
        if (candidate->parent == parent) return candidate->id;
    }
    return invalid_symbol;
}

auto scope_model::add_entry(entry value) -> std::size_t {
    const auto index = entries_.size();
    if (!value.name.empty()) {
        auto& scope = scopes_[value.scope];
        scope.names[value.name].push_back(index);
        if (scope.kind == scope_kind::type) member_names_.insert(value.name);
        scope.declares_template = scope.declares_template ||
            value.kind == entry_kind::template_parameter ||
            (value.kind == entry_kind::parameter && value.type.is_wildcard() &&
             scope.kind != scope_kind::block && value.name != "this" && value.name != "that");
    }
    if (value.declared_parameter != nullptr) {
        parameter_entries_.try_emplace(value.declared_parameter, index);
    }
    entries_.push_back(std::move(value));
    return index;
}

auto scope_model::holds_generic_function(declaration_kind kind, const type_id& type,
                                         std::string_view initializer) const -> bool {
    const auto first = initializer.find_first_not_of(" \t\n");
    const auto last = initializer.find_last_not_of(" \t\n;");
    return kind == declaration_kind::object && type.is_wildcard() &&
        first != std::string_view::npos &&
        generic_function_expressions_.contains(initializer.substr(first, last + 1 - first));
}

// The types that `clause` joins by `&&`.
static auto required_types(const parsed_expression& clause) -> std::vector<type_id> {
    auto result = std::vector<type_id>{};
    if (clause.empty()) return result;
    const auto& tokens = clause.tree().tokens;
    const auto visit = [&](const auto& self, const expression& grouped) -> void {
        const auto& node = ungrouped(tokens, grouped);
        if (node.kind == expression_kind::name) {
            auto text = tokens[node.first].text;
            for (auto index = node.first + 1; index < node.last; ++index) {
                text += tokens[index].leading + tokens[index].text;
            }
            result.push_back(parse_type(text));
        }
        else if (node.kind == expression_kind::binary && node.children.size() > 1 &&
                 tokens[node.children[1].first - 1].text == "&&") {
            for (const auto& child : node.children) self(self, child);
        }
    };
    const auto& root = clause.tree().root;
    if (root.children.size() == 1) visit(visit, root.children.front());
    return result;
}

auto scope_model::add_function_scope(const ir_declaration& declaration, scope_kind kind,
                                     std::size_t parent, std::size_t anchor, bool generated)
    -> std::size_t {
    const auto scope = add_scope(kind, parent, anchor, {declaration.span}, generated);
    scopes_[scope].has_this = declaration.is_generated ||
        declaration.special_member != ir_declaration::special_member_kind::none ||
        std::ranges::any_of(declaration.parameters,
                            [](const parameter& value) { return value.name == "this"; });
    const auto signature = add_item(scope, declaration.span);
    for (const auto& parameter : declaration.template_parameters) {
        auto value = entry{};
        value.name = parameter.name;
        value.kind = entry_kind::template_parameter;
        value.type = parameter.type;
        value.is_constant = !parameter.type.empty();
        if (parameter.constraint.kind == type_kind::name) value.concept_type = parameter.constraint;
        value.required = required_types(declaration.requires_clause);
        value.span = declaration.span;
        value.symbol = template_parameter_symbol(parameter, declaration.symbol);
        value.scope = scope;
        value.ordinal = signature;
        static_cast<void>(add_entry(std::move(value)));
    }
    for (const auto& parameter : declaration.parameters) {
        for (const auto& token : parameter.default_value.tree().tokens) {
            if (is_function_expression_name(token.text)) {
                default_argument_expressions_.insert(token.text);
            }
        }
        auto value = entry{};
        value.name = parameter.name;
        value.kind = entry_kind::parameter;
        value.span = parameter.name_span;
        value.scope = scope;
        value.ordinal = signature;
        value.type = parameter.type;
        value.declared_parameter = &parameter;
        value.symbol = parameter_symbol(parameter, declaration.symbol);
        static_cast<void>(add_entry(std::move(value)));
    }
    // A generated function that shares its source's body is inside the
    // source's scope, where the body's names find the source's parameters.
    const auto* body = declaration.function_statements.get();
    const auto shared = body != nullptr && !body->statements.empty()
        ? statement_points_.find(body->statements.front().get()) : statement_points_.end();
    if (declaration.symbol != invalid_symbol) {
        declaration_scopes_.try_emplace(declaration.symbol,
            shared != statement_points_.end() ? shared->second.scope : scope);
    }
    if (body != nullptr && shared == statement_points_.end()) {
        add_statements(body->statements, scope, generated);
    }
    return scope;
}

auto scope_model::add_declaration(const ir_declaration& declaration, std::size_t scope,
                                  bool generated) -> void {
    generated = generated || declaration.is_generated;
    if (declaration.kind == declaration_kind::using_declaration &&
        declaration.using_name.ends_with("::_")) {
        scopes_[scope].using_namespaces.push_back({scopes_[scope].items.size(),
            declaration.using_name.substr(0, declaration.using_name.size() - 3)});
        return;
    }
    if (declaration.name == "this") return;
    const auto ordinal = including_ ? none : add_item(scope, declaration.span);
    auto value = entry{};
    // A constructor is named `operator=`, so it does not hide its type's name.
    value.name = !declaration.special_member_owner.empty() &&
            declaration.name == declaration.special_member_owner
        ? std::string{"operator="} : declaration.name;
    value.kind = entry_kind_of(declaration.kind);
    value.symbol = declaration.symbol;
    value.span = declaration.span;
    value.scope = scope;
    value.ordinal = ordinal;
    value.type = declaration.type;
    value.is_template = !declaration.template_parameters.empty();
    value.template_parameters = declaration.template_parameters;
    value.has_this = declaration.kind == declaration_kind::function &&
        receiver(declaration) != nullptr;
    value.is_static_or_alias = !declaration.alias.empty();
    value.is_constant = declaration.kind == declaration_kind::object && !declaration.alias.empty();
    value.is_literal_constant = value.is_constant && detail::integer_literal_value(declaration.alias).has_value();
    value.is_constexpr_function =
        declaration.kind == declaration_kind::function && declaration.is_constexpr;
    value.holds_generic_function =
        holds_generic_function(declaration.kind, declaration.type,
                               declaration.alias.empty() ? declaration.body.source()
                                                         : declaration.alias);
    if (declaration.kind == declaration_kind::type) value.alias = declaration.alias;
    if (declaration.kind == declaration_kind::using_declaration) {
        const auto separator = declaration.using_name.rfind("::");
        value.name = separator == std::string::npos ? declaration.using_name
                                                    : declaration.using_name.substr(separator + 2);
        value.target = declaration.using_name;
    }
    if (declaration.kind == declaration_kind::namespace_node && !declaration.alias.empty()) {
        value.target = declaration.alias;
    }
    switch (declaration.kind) {
    // A concept's or variable template's scope holds its template parameters.
    case declaration_kind::object:
        if (declaration.template_parameters.empty()) break;
        [[fallthrough]];
    case declaration_kind::function:
    case declaration_kind::concept_declaration:
        value.inner = add_function_scope(declaration, scope_kind::function, scope, ordinal,
                                         generated);
        break;
    case declaration_kind::namespace_node:
        if (!declaration.alias.empty()) break;
        // A reopened namespace shares the scope of its first declaration.
        if (const auto* existing = find_in(scope, none, declaration.name);
            existing != nullptr && existing->kind == entry_kind::namespace_node &&
            existing->inner != none) {
            value.inner = existing->inner;
            scopes_[value.inner].spans.push_back(declaration.span);
            if (!scopes_[value.inner].generated) add_region(scope, declaration.span, value.inner);
        }
        else {
            value.inner = add_scope(scope_kind::namespace_scope, scope, ordinal,
                                    {declaration.span}, generated);
            // As in Cpp1, an anonymous namespace is nominated where it is declared.
            if (declaration.name == "_") {
                scopes_[scope].using_namespaces.push_back({ordinal, "_", value.inner});
            }
        }
        break;
    case declaration_kind::type:
        if (!declaration.alias.empty()) break;
        value.inner = add_scope(scope_kind::type, scope, ordinal, {declaration.span}, generated);
        for (const auto& member : declaration.members) {
            if (member.name == "this") value.bases.push_back(member.type);
        }
        break;
    default:
        break;
    }
    if (including_) {
        value.cpp1 = &included_cpp1(declaration, scope);
        value.included = true;
    }
    const auto index = add_entry(std::move(value));
    if (declaration.kind == declaration_kind::concept_declaration &&
        has_metaclass(declaration, "trait")) {
        traits_.emplace_back(index, &declaration);
    }
    const auto inner = entries_[index].inner;
    if (declaration.symbol != invalid_symbol) {
        declaration_entries_.try_emplace(declaration.symbol, index);
        if (inner != none && declaration.kind != declaration_kind::function) {
            declaration_scopes_.try_emplace(declaration.symbol, inner);
        }
    }
    if (inner == none || declaration.kind == declaration_kind::function ||
        declaration.kind == declaration_kind::object ||
        declaration.kind == declaration_kind::concept_declaration) {
        return;
    }
    if (scopes_[inner].owner == none) scopes_[inner].owner = index;
    for (const auto& parameter : declaration.template_parameters) {
        auto template_value = entry{};
        template_value.name = parameter.name;
        template_value.kind = entry_kind::template_parameter;
        template_value.type = parameter.type;
        template_value.is_constant = !parameter.type.empty();
        if (parameter.constraint.kind == type_kind::name) template_value.concept_type = parameter.constraint;
        template_value.required = required_types(declaration.requires_clause);
        template_value.span = declaration.span;
        template_value.symbol = template_parameter_symbol(parameter, declaration.symbol);
        template_value.scope = inner;
        static_cast<void>(add_entry(std::move(template_value)));
    }
    for (const auto& member : declaration.members) add_declaration(member, inner, generated);
}

auto scope_model::included_cpp1(const ir_declaration& declaration, std::size_t scope)
    -> const cpp1_model::declaration& {
    using kind = cpp1_model::declaration_kind;
    auto& result = included_cpp1_.emplace_back();
    result.name = declaration.name;
    result.line = declaration.span.begin.line;
    switch (declaration.kind) {
    case declaration_kind::type:
        result.kind = declaration.alias.empty() ? kind::type : kind::alias;
        break;
    case declaration_kind::namespace_node: result.kind = kind::namespace_node; break;
    case declaration_kind::concept_declaration: result.kind = kind::concept_declaration; break;
    case declaration_kind::using_declaration: result.kind = kind::using_name; break;
    case declaration_kind::function: result.kind = kind::function; break;
    default: result.kind = declaration.alias.empty() ? kind::object : kind::alias; break;
    }
    result.at_namespace_scope = scopes_[scope].kind == scope_kind::namespace_scope;
    for (auto at = scope; at != none && scopes_[at].owner != none; at = scopes_[at].parent) {
        const auto& name = entries_[scopes_[at].owner].name;
        result.space = result.space.empty() ? name : name + "::" + result.space;
    }
    return result;
}

auto scope_model::add_statements(const statement_list& statements, std::size_t scope,
                                 bool generated) -> void {
    for (const auto& value : statements) add_statement(*value, scope, generated);
}

auto scope_model::add_statement(const statement& value, std::size_t scope, bool generated)
    -> void {
    const auto ordinal = add_item(scope, value.span);
    statement_points_.try_emplace(&value, scope_point{scope, ordinal});
    // A let-else declaration's names are declared at an item after the
    // statement, outside its initializer and `else` block.
    const auto declared = [&](const auto& form) {
        if (!form.is_let_else) return ordinal;
        add_nested(form.else_body, scope, ordinal, nullptr, generated);
        return add_item(scope, {value.span.end, value.span.end});
    };
    std::visit([&](const auto& form) {
        using form_type = std::remove_cvref_t<decltype(form)>;
        if constexpr (std::is_same_v<form_type, statement::declaration_form>) {
            const auto declared_at = declared(form);
            if (!form.declaration) return;
            const auto& data = *form.declaration;
            auto local = entry{};
            local.name = data.name;
            local.kind = entry_kind_of(data.kind);
            local.symbol = data.symbol;
            local.span = value.span;
            local.scope = scope;
            local.ordinal = declared_at;
            local.type = data.type;
            local.target = data.kind == declaration_kind::namespace_node ? data.alias : "";
            local.is_template = !data.template_parameters.empty();
            local.is_static_or_alias = data.is_static || data.is_alias;
            local.is_constant = data.kind == declaration_kind::object && data.is_alias;
            local.is_literal_constant = local.is_constant &&
                detail::integer_literal_value(data.alias.empty() ? data.initializer.source() : data.alias).has_value();
            local.holds_generic_function =
                holds_generic_function(data.kind, data.type,
                                       data.is_alias ? data.alias : data.initializer.source());
            if (data.kind == declaration_kind::type) local.alias = data.alias;
            local.declaring_statement = &value;
            statement_entries_.try_emplace(&value, add_entry(std::move(local)));
        }
        else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
            const auto declared_at = declared(form);
            for (const auto& binding : form.bindings) {
                if (binding.name == "_") continue;
                auto local = entry{};
                local.name = binding.name;
                local.kind = entry_kind::object;
                local.symbol = binding.symbol;
                local.span = binding.span;
                local.scope = scope;
                local.ordinal = declared_at;
                local.type = parse_type("auto");
                local.declaring_statement = &value;
                binding_entries_.try_emplace(&binding, add_entry(std::move(local)));
            }
        }
        else if constexpr (std::is_same_v<form_type, statement::using_form>) {
            if (form.name.ends_with("::_")) {
                scopes_[scope].using_namespaces.push_back(
                    {ordinal, form.name.substr(0, form.name.size() - 3)});
                return;
            }
            auto local = entry{};
            const auto separator = form.name.rfind("::");
            local.name = separator == std::string::npos ? form.name
                                                        : form.name.substr(separator + 2);
            local.kind = entry_kind::using_name;
            local.span = value.span;
            local.scope = scope;
            local.ordinal = ordinal;
            local.target = form.name;
            local.declaring_statement = &value;
            static_cast<void>(add_entry(std::move(local)));
        }
        else if constexpr (std::is_same_v<form_type, statement::block_form>) {
            if (!form.parameters.empty()) {
                const auto parameters = add_scope(scope_kind::statement_parameters, scope, ordinal,
                                                  {value.span}, generated);
                for (const auto& parameter : form.parameters) {
                    auto local = entry{};
                    local.name = parameter.value.name;
                    local.kind = entry_kind::statement_parameter;
                    local.span = parameter.value.name_span;
                    local.scope = parameters;
                    local.ordinal = add_item(parameters, parameter.value.name_span);
                    local.type = parameter.value.type;
                    local.declared_parameter = &parameter.value;
                    local.declaring_statement = &value;
                    if (!generated) local.symbol = parameter_symbol(parameter.value, {});
                    statement_points_.try_emplace(&parameter,
                                                  scope_point{parameters, local.ordinal});
                    static_cast<void>(add_entry(std::move(local)));
                }
                // The body is an item after the parameters, outside their initializers.
                const auto body_begin = form.body.empty() ? value.span.end
                                                          : form.body.front()->span.begin;
                add_nested(form.body, parameters,
                           add_item(parameters, {body_begin, value.span.end}), nullptr, generated);
                return;
            }
            add_nested(form.body, scope, ordinal, nullptr, generated);
            for (const auto& handler : form.handlers) {
                add_nested(handler.body, scope, ordinal, &handler.caught, generated);
            }
        }
        else if constexpr (std::is_same_v<form_type, statement::if_form>) {
            add_bound(value, form.bindings, form.body, scope, ordinal, generated);
            // An else-if is an item of the chain's scope, which keeps a long
            // chain's scopes shallow.
            const auto* chained = form.else_body.size() == 1
                ? std::get_if<statement::if_form>(&form.else_body.front()->form) : nullptr;
            if (chained != nullptr && chained->is_else_if) {
                add_statement(*form.else_body.front(), scope, generated);
            }
            else {
                add_nested(form.else_body, scope, ordinal, nullptr, generated);
            }
        }
        else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
            if (form.range_parameter) range_loops_.try_emplace(&*form.range_parameter, &value);
            const auto body = form.bindings.empty()
                ? add_nested(form.body, scope, ordinal,
                             form.range_parameter ? &*form.range_parameter : nullptr, generated)
                : add_bound(value, form.bindings, form.body, scope, ordinal, generated);
            // A do statement's condition follows its body, outside it.
            if (body != none && value.kind == statement_kind::do_statement) {
                scopes_[body].spans.front().end = value.span.end;
            }
        }
    }, value.form);
}

auto scope_model::add_bound(const statement& value,
                            const std::vector<statement::binding>& bindings,
                            const statement_list& body, std::size_t parent, std::size_t anchor,
                            bool generated) -> std::size_t {
    if (bindings.empty()) return add_nested(body, parent, anchor, nullptr, generated);
    const auto begin = bindings.front().span.begin;
    const auto bound = add_scope(scope_kind::statement_parameters, parent, anchor,
                                 {{begin, begin}}, generated);
    const auto* condition = std::visit([](const auto& form) -> const parsed_expression* {
        using form_type = std::remove_cvref_t<decltype(form)>;
        if constexpr (std::is_same_v<form_type, statement::if_form> ||
                      std::is_same_v<form_type, statement::loop_form>) {
            return &form.condition;
        }
        else {
            return nullptr;
        }
    }, value.form);
    for (const auto& binding : bindings) {
        auto local = entry{};
        local.name = binding.name;
        local.kind = entry_kind::object;
        local.symbol = binding.symbol;
        local.span = binding.span;
        local.scope = bound;
        local.ordinal = add_item(bound, binding.span);
        local.type = parse_type("auto");
        if (condition != nullptr && !condition->empty()) {
            const auto& text = condition->tree();
            if (auto type = tested_binding_type(text, text.root, binding.name)) {
                local.type = std::move(*type);
            }
        }
        local.declaring_statement = &value;
        binding_entries_.try_emplace(&binding, add_entry(std::move(local)));
    }
    const auto body_begin = body.empty() ? bindings.back().span.end : body.front()->span.begin;
    return add_nested(body, bound, add_item(bound, {body_begin, body_begin}), nullptr, generated);
}

auto scope_model::add_nested(const statement_list& statements, std::size_t parent,
                             std::size_t anchor, const parameter* leading, bool generated)
    -> std::size_t {
    const auto named = leading != nullptr && !leading->name.empty() && leading->name != "_";
    if (statements.empty() && !named) return none;
    const auto begin = named ? leading->name_span.begin : statements.front()->span.begin;
    const auto scope = add_scope(scope_kind::block, parent, anchor, {{begin, begin}}, generated);
    if (named) {
        auto local = entry{};
        local.name = leading->name;
        local.kind = entry_kind::parameter;
        local.span = leading->name_span;
        local.scope = scope;
        local.ordinal = add_item(scope, leading->name_span);
        local.type = leading->type;
        local.declared_parameter = leading;
        if (!generated) local.symbol = parameter_symbol(*leading, {});
        static_cast<void>(add_entry(std::move(local)));
    }
    add_statements(statements, scope, generated);
    return scope;
}

auto scope_model::ordered(std::size_t scope) const -> bool {
    const auto kind = scopes_[scope].kind;
    return kind != scope_kind::namespace_scope && kind != scope_kind::type;
}

auto scope_model::find_in(std::size_t scope, std::size_t ordinal, std::string_view name,
                          finds kind) const -> const entry* {
    const auto& names = scopes_[scope].names;
    const auto found = names.find(name);
    if (found == names.end() || kind_unknown(scope, name)) return nullptr;
    // As in Cpp1, only a namespace or a type is found before `::`, and only a
    // namespace as a using-directive's or namespace alias's.
    const auto eligible = [&](const entry& candidate) {
        if (kind == finds::any) return true;
        const auto* resolved = resolve(candidate);
        return resolved->kind == entry_kind::namespace_node ||
            (kind == finds::qualifier && resolved->kind == entry_kind::type) ||
            (kind == finds::qualifier && resolved->kind == entry_kind::template_parameter &&
             resolved->type.empty());
    };
    const entry* result = nullptr;
    for (const auto index : found->second) {
        const auto& candidate = entries_[index];
        if (!eligible(candidate)) continue;
        if (!ordered(scope)) return &candidate;
        if (candidate.ordinal <= ordinal &&
            (result == nullptr || result->ordinal <= candidate.ordinal)) {
            result = &candidate;
        }
    }
    return result;
}

auto scope_model::unknown_kind(std::size_t scope, std::string_view name, finds kind) const
    -> bool {
    return kind_unknown(scope, name) || cpp1_declares(scope, name, kind);
}

auto scope_model::cpp1_declares(std::size_t scope, std::string_view name, finds kind) const
    -> bool {
    const auto found = cpp1_declared_.find(name);
    if (found == cpp1_declared_.end()) return false;
    return std::ranges::any_of(found->second, [&](const auto& declared) {
        return declared.first == scope &&
            (kind == finds::any || declared.second == entry_kind::namespace_node ||
             (kind == finds::qualifier && declared.second == entry_kind::type));
    });
}

auto scope_model::unqualified(std::string_view name, scope_point point, finds kind,
                              std::vector<const entry*>* set) const -> const entry* {
    // The namespaces that using-directives passed so far name. As in Cpp1, the
    // names of each are visible as if declared in the nearest enclosing
    // namespace that contains both the directive and the namespace it names,
    // so a local hides them.
    auto nominated = std::vector<std::size_t>{};
    auto seen = std::unordered_set<std::size_t>{};
    // The namespaces that the directives passed so far name, until a
    // namespace that may enclose one is searched.
    auto named_here = std::vector<std::size_t>{};
    const auto encloses = [&](std::size_t outer, std::size_t inner) {
        for (; inner != none; inner = scopes_[inner].parent) {
            if (inner == outer) return true;
        }
        return false;
    };
    const auto add = [&](const entry& found, std::size_t scope) {
        if (set == nullptr) return;
        if (ordered(scope)) set->push_back(&found);
        else std::ranges::copy(overloads(found), std::back_inserter(*set));
    };
    for (auto scope = point.scope, ordinal = point.ordinal; scope != none;
         ordinal = scopes_[scope].anchor, scope = scopes_[scope].parent) {
        const auto* found = find_in(scope, ordinal, name, kind);
        if (found == nullptr) found = find_in_bases(scope, name, kind);
        if (found != nullptr) add(*found, found->scope);
        const auto is_namespace = scopes_[scope].kind == scope_kind::namespace_scope;
        if (found != nullptr && (set == nullptr || !is_namespace)) return found;
        for (const auto& directive : scopes_[scope].using_namespaces) {
            if ((!ordered(scope) || directive.ordinal <= ordinal) && directive.named != none) {
                named_here.push_back(directive.named);
            }
        }
        if (!is_namespace) continue;
        // A namespace that nests none encloses no nominated namespace but
        // itself, whose names are found above.
        if (scopes_[scope].parent == none || scopes_[scope].nests_namespace) {
            for (const auto named : named_here) {
                // As in Cpp1, so are the namespaces that a nominated one nominates.
                if (!seen.insert(named).second) continue;
                nominated.push_back(named);
                for (auto index = nominated.size() - 1; index < nominated.size(); ++index) {
                    for (const auto& inner : scopes_[nominated[index]].using_namespaces) {
                        if (inner.named != none && seen.insert(inner.named).second) {
                            nominated.push_back(inner.named);
                        }
                    }
                }
            }
            named_here.clear();
            // The overload set also holds the names of the namespaces nominated here.
            for (const auto named : nominated) {
                if (!encloses(scope, named)) continue;
                const auto* member = find_in(named, none, name, kind);
                if (member == nullptr) member = find_in_bases(named, name, kind);
                if (member != nullptr) {
                    if (found == nullptr) found = member;
                    if (set == nullptr) return found;
                    add(*member, member->scope);
                }
            }
            std::erase_if(nominated, [&](std::size_t named) { return encloses(scope, named); });
        }
        if (found != nullptr) return found;
        // Cpp1 lookup stops at a namespace whose Cpp1 lines declare the name.
        if (is_namespace && unknown_kind(scope, name, kind)) return nullptr;
    }
    return nullptr;
}

auto scope_model::lookup_overloads(std::string_view name, scope_point point) const
    -> std::vector<const entry*> {
    auto result = std::vector<const entry*>{};
    if (!point.valid() || name.empty()) return result;
    if (name.find("::") == std::string_view::npos) {
        static_cast<void>(unqualified(name, point, finds::any, &result));
    } else if (const auto* found = lookup(name, point)) {
        result = overloads(*found);
    }
    return result;
}

// The trait or concept that `type` names, with its arguments.
static auto instance_named(const type_id& type) -> trait_instance {
    if (type.kind != type_kind::name) return {};
    return {name_without_arguments(type), joined_arguments(arguments_of(type))};
}

auto scope_model::trait_functions(std::string_view name, scope_point point,
                                  const std::function<bool(const trait_function&)>& selects) const
    -> std::vector<const entry*> {
    auto result = std::vector<const entry*>{};
    // Whether a type satisfying `type`, or an associated type of it, implements `trait`.
    const auto names = [&](const type_id& type, scope_point at, const entry& trait) {
        auto reached = std::vector<const entry*>{};
        const auto add = [&](std::string_view bound) {
            const auto* found = lookup(bound, at);
            if (found != nullptr) found = resolve(*found);
            if (found != nullptr && std::ranges::find(reached, found) == reached.end()) reached.push_back(found);
        };
        if (type.kind == type_kind::name) add(name_without_arguments(type));
        for (auto index = std::size_t{0}; index < reached.size(); ++index) {
            if (reached[index] == &trait) return true;
            const auto* bounded = trait_declaration(*reached[index]);
            if (bounded == nullptr) continue;
            for (const auto& value : bounded->associated_types) add(value.bound.name);
        }
        return false;
    };
    // Whether `trait` constrains a template parameter, or a parameter
    // `x: _ is Trait`, of a scope around `point`.
    const auto constrains = [&](const entry& trait) {
        for (auto scope = point.scope; scope != none; scope = scopes_[scope].parent) {
            if (scopes_[scope].kind == scope_kind::namespace_scope) break;
            for (const auto& [_, indexes] : scopes_[scope].names) {
                for (const auto index : indexes) {
                    const auto& value = entries_[index];
                    const auto* constraint = value.kind == entry_kind::template_parameter ? &value.concept_type
                        : value.kind == entry_kind::parameter ? value.type.constraint() : nullptr;
                    const auto satisfies = [&](const type_id& type) { return names(type, value.point(), trait); };
                    if ((constraint != nullptr && satisfies(*constraint)) ||
                        std::ranges::any_of(value.required, satisfies)) {
                        return true;
                    }
                }
            }
        }
        return false;
    };
    for (const auto& [index, declaration] : traits_) {
        const auto& functions = declaration->trait_functions;
        const auto function = std::ranges::find(functions, name, &trait_function::name);
        if (function == functions.end() || !selects(*function)) continue;
        const auto& trait = entries_[index];
        const auto* visible = lookup(trait.name, point);
        if ((visible == nullptr || resolve(*visible) != &trait) && !constrains(trait)) continue;
        const auto* found = lookup(function->trait.name + "_functions::" + std::string{name}, point);
        if (found != nullptr && std::ranges::find(result, found) == result.end()) result.push_back(found);
    }
    return result;
}

auto scope_model::trait_declaration(const entry& trait) const -> const ir_declaration* {
    const auto found = std::ranges::find(traits_, &trait, [&](const auto& value) {
        return &entries_[value.first];
    });
    return found == traits_.end() ? nullptr : found->second;
}

auto scope_model::applied_trait(const trait_instance& bound, const std::string& type,
                                scope_point point) const
    -> std::optional<std::pair<const ir_declaration*, std::function<void(std::string&)>>> {
    const auto* found = lookup(bound.name, point);
    const auto* trait = found == nullptr ? nullptr : trait_declaration(*resolve(*found));
    if (trait == nullptr) return std::nullopt;
    // The first parameter of the concept is the implementing type.
    auto names = std::vector<std::string>{};
    for (auto index = std::size_t{1}; index < trait->template_parameters.size(); ++index) {
        names.push_back(trait->template_parameters[index].name);
    }
    auto values = arguments_of(parse_type(template_instance("T", {}, bound.arguments)));
    if (values.size() != names.size()) return std::nullopt;
    for (const auto& value : trait->associated_types) {
        auto arguments = with_names_replaced(value.trait.arguments, names, values);
        names.push_back(value.name);
        values.push_back(associated_type{value.name, {value.trait.name, arguments}, {}}.of(type));
    }
    return std::pair{trait, [names, values](std::string& text) {
        text = with_names_replaced(text, names, values);
    }};
}

auto scope_model::bounds_of(const entry& parameter, std::string_view type, const trait_instance& bound)
    -> std::vector<trait_instance> {
    auto result = std::vector<trait_instance>{};
    if (!bound.name.empty()) result.push_back(bound);
    for (const auto& value : parameter.required) {
        auto arguments = arguments_of(value);
        if (arguments.empty() || arguments.front() != type) continue;
        arguments.erase(arguments.begin());
        result.push_back({name_without_arguments(value), joined_arguments(arguments)});
    }
    return result;
}

auto scope_model::associated_types(const type_id& name, scope_point point) const
    -> std::vector<associated_type> {
    auto result = std::vector<associated_type>{};
    if (traits_.empty() || name.kind != type_kind::name || name.is_global ||
        name.components.size() < 2 || name.components.front().has_arguments) {
        return result;
    }
    auto type = name.components.front().identifier;
    const auto* found = lookup(type, point);
    if (found == nullptr || found->kind != entry_kind::template_parameter) return result;
    auto written = type;
    auto bound = instance_named(found->concept_type);
    for (auto index = std::size_t{1}; index < name.components.size(); ++index) {
        const auto& component = name.components[index];
        if (component.has_arguments) break;
        for (const auto& value : bounds_of(*found, written, bound)) {
            const auto trait = applied_trait(value, type, index == 1 ? found->point() : point);
            if (!trait) continue;
            const auto& types = trait->first->associated_types;
            const auto member = std::ranges::find(types, component.identifier, &associated_type::name);
            if (member == types.end() || member->is_self()) continue;
            result.push_back(*member);
            trait->second(result.back().trait.arguments);
            trait->second(result.back().bound.arguments);
            break;
        }
        if (result.size() != index) break;
        type = result.back().of(type);
        bound = result.back().bound;
        written += "::" + component.identifier;
    }
    return result;
}

auto scope_model::bounding_trait(const type_id& type, std::string_view function,
                                 scope_point point) const -> std::optional<trait_function> {
    if (traits_.empty()) return std::nullopt;
    auto bounds = std::vector<trait_instance>{};
    if (const auto* constraint = type.constraint(); constraint != nullptr) {
        bounds.push_back(instance_named(*constraint));
    }
    else if (type.kind == type_kind::name && !type.components.empty()) {
        const auto* parameter = lookup(type.components.front().identifier, point);
        if (parameter == nullptr || parameter->kind != entry_kind::template_parameter) return std::nullopt;
        const auto associated = associated_types(type, point);
        if (associated.size() + 1 != type.components.size()) return std::nullopt;
        bounds = bounds_of(*parameter, type.text, associated.empty() ? instance_named(parameter->concept_type)
                                                                     : associated.back().bound);
    }
    auto result = std::optional<trait_function>{};
    for (const auto& bound : bounds) {
        const auto trait = applied_trait(bound, type.text, point);
        if (!trait) continue;
        const auto& functions = trait->first->trait_functions;
        const auto found = std::ranges::find(functions, function, &trait_function::name);
        if (found == functions.end()) continue;
        auto arguments = found->trait.arguments;
        trait->second(arguments);
        if (!result) {
            result = *found;
            result->trait.arguments = std::move(arguments);
        }
        // Of several instances of a generic trait, the arguments of the call
        // choose where their types tell the instance.
        else if (result->trait.name == found->trait.name && result->trait.arguments != arguments &&
                 std::ranges::all_of(arguments_of(parse_type(template_instance("T", {}, found->trait.arguments))), [&](const auto& value) {
                     return std::ranges::find(found->parameters, value, [](const auto& parameter) {
                         return parameter.type;
                     }) != found->parameters.end();
                 })) {
            result->trait.arguments.clear();
        }
    }
    return result;
}

auto scope_model::trait_arguments(const type_id& type, std::string_view function,
                                  scope_point point) const -> std::string {
    const auto found = bounding_trait(type, function, point);
    return found ? found->trait.arguments : std::string{};
}

auto scope_model::static_trait_function(const type_id& name, scope_point point) const
    -> std::optional<trait_instance> {
    if (traits_.empty() || name.kind != type_kind::name || name.components.size() < 2) return std::nullopt;
    const auto& function = name.components.back().identifier;
    if (std::ranges::none_of(traits_, [&](const auto& trait) {
            const auto& functions = trait.second->trait_functions;
            const auto found = std::ranges::find(functions, function, &trait_function::name);
            return found != functions.end() && found->is_static;
        })) {
        return std::nullopt;
    }
    const auto separator = name.text.rfind("::", name.components.back().has_arguments
        ? name.text.rfind(function + "<") : std::string::npos);
    const auto type = parse_type(name.text.substr(0, separator));
    const auto instance = [&](const std::string& found, const std::string& arguments) {
        return trait_instance{found, type.text + (arguments.empty() ? "" : ", ") + arguments};
    };
    if (const auto found = bounding_trait(type, function, point)) {
        if (!found->is_static) return std::nullopt;
        return instance(found->trait.name + "_functions::" + function, found->trait.arguments);
    }
    if (type.kind != type_kind::fundamental) {
        const auto* found = lookup(name_without_arguments(type), point);
        if (found != nullptr) found = resolve(*found);
        if (found == nullptr || found->kind != entry_kind::type || !found->bases.empty() ||
            member(*found, function) != nullptr) {
            return std::nullopt;
        }
    }
    const auto functions = trait_functions(function, point, &trait_function::is_static);
    if (functions.size() != 1) return std::nullopt;
    return instance(qualified_name(*functions.front()), {});
}

auto scope_model::in_type_template(std::size_t scope) const -> bool {
    for (; scope != none; scope = scopes_[scope].parent) {
        if (scopes_[scope].kind == scope_kind::type && scopes_[scope].owner != none &&
            entries_[scopes_[scope].owner].is_template) {
            return true;
        }
    }
    return false;
}

auto scope_model::base_type(const type_id& base, scope_point point, scope_point arguments_at,
                            bool& dependent, bool memoized) const -> const entry* {
    // Whether the name `name` is, at `arguments_at`, a template parameter or a
    // member of a type template.
    const auto dependent_name = [&](std::string_view name) {
        const auto* found = unqualified(name, arguments_at, finds::any);
        return found != nullptr &&
            (found->kind == entry_kind::template_parameter || in_type_template(found->scope));
    };
    // Whether a template argument names a dependent name, also in an
    // expression, as `N` in `N + 1`.
    const auto names_dependent = [&](const auto& self, const type_id& argument) -> bool {
        if (argument.kind == type_kind::decltype_of || argument.kind == type_kind::expression ||
            argument.kind == type_kind::cpp1) {
            const auto tokens = parse_expression_text(argument.text).tokens;
            return std::ranges::any_of(tokens, [&](const expression_token& value) {
                const auto at = &value - tokens.data();
                return value.kind == expression_token_kind::identifier &&
                    !value.text.starts_with("::") &&
                    (at == 0 || (tokens[at - 1].text != "." && tokens[at - 1].text != "..")) &&
                    dependent_name(std::string_view{value.text}.substr(0, value.text.find("::")));
            });
        }
        if (argument.kind != type_kind::name) {
            return std::ranges::any_of(argument.children,
                [&](const type_id& child) { return self(self, child); });
        }
        if (!argument.is_global && !argument.components.empty() &&
            dependent_name(argument.components.front().identifier)) {
            return true;
        }
        return std::ranges::any_of(argument.components, [&](const type_name_component& component) {
            return std::ranges::any_of(component.arguments,
                [&](const type_id& nested) { return self(self, nested); });
        });
    };
    auto alias = type_id{};
    const auto* type = &base;
    // The aliases followed: one that leads back to itself names no type.
    auto followed = chain<const entry*>{};
    // Each alias followed names what the chain names.
    const auto named = [&](const entry* result) {
        if (memoized) {
            for (const auto* link : followed.links()) aliased_.emplace(link, result);
        }
        return result;
    };
    while (true) {
        if (type->kind != type_kind::name || type->components.empty()) return named(nullptr);
        dependent = dependent ||
            (arguments_at.valid() &&
             std::ranges::any_of(type->components, [&](const type_name_component& component) {
                 return std::ranges::any_of(component.arguments,
                     [&](const type_id& argument) { return names_dependent(names_dependent, argument); });
             }));
        auto name = std::string{type->is_global ? "::" : ""};
        for (const auto& component : type->components) {
            if (&component != &type->components.front()) name += "::";
            name += component.identifier;
        }
        const auto* found = qualified(name, point);
        if (found != nullptr) found = resolve(*found);
        if (found == nullptr || found->kind != entry_kind::type) return named(nullptr);
        if (found->alias.empty()) return named(found->inner == none ? nullptr : found);
        if (memoized) {
            if (const auto known = aliased_.find(found); known != aliased_.end()) return named(known->second);
        }
        if (!followed.add(found)) return named(nullptr);
        alias = parse_type(found->alias);
        type = &alias;
        point = found->point();
        arguments_at = in_type_template(found->scope) ? point : scope_point{};
    }
}

auto scope_model::base_of(const entry& owner, const type_id& base) const -> const entry* {
    auto dependent = false;
    const auto* found = base_type(base, owner.point(),
        owner.inner != none && in_type_template(owner.inner) ? scope_point{owner.inner, 0} : scope_point{},
        dependent);
    return dependent ? nullptr : found;
}

auto scope_model::find_in_bases(std::size_t scope, std::string_view name, finds kind,
                                bool* dependent_found) const -> const entry* {
    if (scopes_[scope].kind != scope_kind::type || scopes_[scope].owner == none ||
        !member_names_.contains(name)) {
        return nullptr;
    }
    // A base named through the members searched for, as `B` in
    // `A: type = { this: A::B; }`, leads back here: nothing is found.
    const auto step = chain<base_search>::step{base_searches_, {scope, name, kind}};
    if (!step.entered()) return nullptr;
    // Each type scope searched, and whether it is a dependent base, whose
    // names Cpp1 does not find: only its data members and functions are
    // found, which are reached through `this->`.
    auto searched = std::vector<std::pair<std::size_t, bool>>{{scope, false}};
    auto seen = std::unordered_set<std::size_t>{scope};
    for (auto index = std::size_t{0}; index < searched.size(); ++index) {
        const auto [searched_scope, searched_dependent] = searched[index];
        const auto& owner = entries_[scopes_[searched_scope].owner];
        for (const auto& base : owner.bases) {
            auto dependent = searched_dependent;
            const auto* found = base_type(base, owner.point(),
                in_type_template(searched_scope) ? scope_point{searched_scope, 0} : scope_point{},
                dependent);
            if (found == nullptr || (dependent && kind != finds::any) ||
                !seen.insert(found->inner).second) {
                continue;
            }
            if (const auto* member = find_in(found->inner, none, name, kind);
                member != nullptr && member->kind != entry_kind::template_parameter &&
                (!dependent || member->kind == entry_kind::object ||
                 member->kind == entry_kind::function)) {
                if (dependent_found != nullptr) *dependent_found = dependent;
                return member;
            }
            searched.emplace_back(found->inner, dependent);
        }
    }
    return nullptr;
}

auto scope_model::find_member(std::size_t scope, std::string_view name, finds kind) const
    -> const entry* {
    auto searched = std::vector<std::size_t>{scope};
    // The scopes searched, marked once a directive names one.
    auto seen = std::vector<bool>{};
    for (auto index = std::size_t{0}; index < searched.size(); ++index) {
        if (const auto* found = find_in(searched[index], none, name, kind)) return found;
        if (const auto* found = find_in_bases(searched[index], name, kind)) {
            return found;
        }
        if (scopes_[searched[index]].kind != scope_kind::namespace_scope) continue;
        if (unknown_kind(searched[index], name, kind)) return nullptr;
        for (const auto& directive : scopes_[searched[index]].using_namespaces) {
            if (directive.named == none) continue;
            if (seen.empty()) {
                seen.resize(scopes_.size());
                for (const auto searched_scope : searched) seen[searched_scope] = true;
            }
            if (!seen[directive.named]) {
                seen[directive.named] = true;
                searched.push_back(directive.named);
            }
        }
    }
    return nullptr;
}

auto scope_model::qualified(std::string_view name, scope_point point, finds kind) const
    -> const entry* {
    // A name that leads back to itself through aliases names nothing.
    const auto step = chain<qualified_lookup>::step{lookups_, {name, point.scope, point.ordinal, kind}};
    if (!step.entered()) return nullptr;
    // The parts are read as the lookup reaches them.
    auto next = std::size_t{0};
    auto part = qualified_part(name, next);
    if (next == std::string_view::npos) return unqualified(part, point, kind);
    auto scope = std::size_t{0};
    for (auto first = true; next != std::string_view::npos;
         first = false, part = qualified_part(name, next)) {
        if (first && part.empty()) continue;
        const auto* found = first ? unqualified(part, point, finds::qualifier)
                                  : find_member(scope, part, finds::qualifier);
        if (found != nullptr) found = resolve(*found);
        // An alias of a type, as `A` in `A::f`; of a specialization, the
        // template's members.
        if (found != nullptr && found->kind == entry_kind::type && !found->alias.empty()) {
            auto dependent = false;
            found = found->alias.find('<') == std::string::npos
                ? qualified(found->alias, found->point())
                : base_type(parse_type(found->alias), found->point(), {}, dependent);
        }
        if (found == nullptr || found->inner == none ||
            found->kind == entry_kind::function) {
            return nullptr;
        }
        scope = found->inner;
    }
    return find_member(scope, part, kind);
}

auto scope_model::resolve(const entry& value) const -> const entry* {
    if (value.target.empty()) return &value;
    // An alias that leads back to itself, as `N: namespace == M; M: namespace == N;`,
    // stays itself.
    const auto step = chain<const entry*>::step{resolving_, &value};
    if (!step.entered()) return &value;
    const auto* found = qualified(value.target, value.point(),
                                  value.kind == entry_kind::namespace_node ? finds::name_space
                                                                           : finds::any);
    if (found == &value) found = alias_target(value);
    if (found == nullptr || found == &value) return &value;
    return resolve(*found);
}

auto scope_model::alias_target(const entry& alias) const -> const entry* {
    if (alias.target.empty() || !alias.point().valid()) return nullptr;
    const auto* found = qualified(alias.target, alias.point());
    if (found == &alias && alias.scope != none && scopes_[alias.scope].parent != none) {
        const auto* outer =
            qualified(alias.target, {scopes_[alias.scope].parent, scopes_[alias.scope].anchor});
        if (outer != nullptr) found = outer;
    }
    return found;
}

auto scope_model::nondependent_base_member(scope_point inside, std::string_view name) const
    -> const entry* {
    if (!inside.valid()) return nullptr;
    auto dependent = false;
    const auto* found = find_in_bases(inside.scope, name, finds::any, &dependent);
    return dependent ? nullptr : found;
}

auto scope_model::in_dependent_base(std::string_view name, scope_point point) const -> bool {
    for (auto scope = point.scope, ordinal = point.ordinal;
         point.valid() && scope != none && scopes_[scope].kind != scope_kind::namespace_scope;
         ordinal = scopes_[scope].anchor, scope = scopes_[scope].parent) {
        if (find_in(scope, ordinal, name, finds::any) != nullptr) return false;
        auto dependent = false;
        if (find_in_bases(scope, name, finds::any, &dependent) != nullptr) return dependent;
    }
    return false;
}

auto scope_model::has_unseen_base(std::size_t scope, std::vector<std::uint8_t>& known, bool& cut) const
    -> bool {
    enum : std::uint8_t { unknown, deciding, without, with };
    known[scope] = deciding;
    auto reached = false;
    const auto unseen = [&] {
        const auto& owner = entries_[scopes_[scope].owner];
        const auto at = scope_point{scope, 0};
        for (const auto& base : owner.bases) {
            auto dependent = false;
            const auto* found = base_type(base, owner.point(), at, dependent);
            if (dependent) continue;
            if (found != nullptr) {
                const auto state = known[found->inner];
                if (state == with) return true;
                if (state == deciding) reached = true;
                else if (state == unknown && has_unseen_base(found->inner, known, reached)) return true;
                continue;
            }
            // A base named by a template parameter, or by a name of a type
            // template, is dependent.
            const auto* first = base.kind == type_kind::name && !base.is_global &&
                    !base.components.empty()
                ? unqualified(base.components.front().identifier, at, finds::any) : nullptr;
            if (first == nullptr || (first->kind != entry_kind::template_parameter &&
                                     !in_type_template(first->scope))) {
                return true;
            }
        }
        return false;
    }();
    // An answer without an unseen base that rests on a scope being decided
    // is decided again when asked again.
    known[scope] = unseen ? with : reached ? unknown : without;
    cut = cut || (reached && !unseen);
    return unseen;
}

auto scope_model::in_unseen_base(std::string_view name, scope_point point) const -> bool {
    auto unseen = false;
    for (auto scope = point.scope; point.valid() && scope != none && !unseen;
         scope = scopes_[scope].parent) {
        unseen = unseen_bases_[scope];
    }
    if (!unseen) return false;
    for (auto scope = point.scope, ordinal = point.ordinal;
         point.valid() && scope != none && scopes_[scope].kind != scope_kind::namespace_scope;
         ordinal = scopes_[scope].anchor, scope = scopes_[scope].parent) {
        if (find_in(scope, ordinal, name, finds::any) != nullptr ||
            find_in_bases(scope, name, finds::any) != nullptr) {
            return false;
        }
        if (unseen_bases_[scope]) {
            return true;
        }
    }
    return false;
}

auto scope_model::nominates_unseen(std::string_view name, scope_point point) const -> bool {
    // Whether the namespace `named` nominates, itself or through the namespaces
    // it nominates, one that is not declared here.
    const auto unseen_in = [&](std::size_t named) {
        auto searched = std::vector<std::size_t>{named};
        auto seen = std::unordered_set<std::size_t>{named};
        for (auto index = std::size_t{0}; index < searched.size(); ++index) {
            for (const auto& inner : scopes_[searched[index]].using_namespaces) {
                if (inner.named == none) return true;
                if (seen.insert(inner.named).second) searched.push_back(inner.named);
            }
        }
        return false;
    };
    for (auto scope = point.scope, ordinal = point.ordinal; point.valid() && scope != none;
         ordinal = scopes_[scope].anchor, scope = scopes_[scope].parent) {
        const auto found = find_in(scope, ordinal, name, finds::any) != nullptr ||
            find_in_bases(scope, name, finds::any) != nullptr;
        if (found && scopes_[scope].kind != scope_kind::namespace_scope) return false;
        for (const auto& directive : scopes_[scope].using_namespaces) {
            if ((!ordered(scope) || directive.ordinal <= ordinal) &&
                (directive.named == none || unseen_in(directive.named))) {
                return true;
            }
        }
        if (found) return false;
    }
    return false;
}

auto scope_model::visible(scope_point point) const -> std::vector<const entry*> {
    auto result = std::vector<const entry*>{};
    if (!point.valid()) return result;
    auto seen = std::unordered_set<std::size_t>{};
    // The entries of `scope`, and of the bases of a type it opens; of an
    // ordered scope, those at or before `ordinal`.
    const auto add = [&](std::size_t scope, std::size_t ordinal) {
        auto searched = std::vector<std::size_t>{scope};
        for (auto index = std::size_t{0}; index < searched.size(); ++index) {
            const auto current = searched[index];
            if (!seen.insert(current).second) continue;
            for (const auto& [name, indices] : scopes_[current].names) {
                for (const auto at : indices) {
                    if (!ordered(current) || current != scope || entries_[at].ordinal <= ordinal) {
                        result.push_back(&entries_[at]);
                    }
                }
            }
            if (scopes_[current].kind != scope_kind::type || scopes_[current].owner == none) continue;
            const auto& owner = entries_[scopes_[current].owner];
            for (const auto& base : owner.bases) {
                if (const auto* found = base_of(owner, base); found != nullptr && found->inner != none) {
                    searched.push_back(found->inner);
                }
            }
        }
    };
    for (auto scope = point.scope, ordinal = point.ordinal; scope != none;
         ordinal = scopes_[scope].anchor, scope = scopes_[scope].parent) {
        add(scope, ordinal);
        for (const auto& directive : scopes_[scope].using_namespaces) {
            if ((!ordered(scope) || directive.ordinal <= ordinal) && directive.named != none) {
                add(directive.named, none);
            }
        }
    }
    return result;
}

auto scope_model::members_of(const entry& owner) const -> std::vector<const entry*> {
    auto result = std::vector<const entry*>{};
    const auto* resolved = resolve(owner);
    if (resolved != nullptr) resolved = aliased(*resolved);
    if (resolved == nullptr || resolved->inner == none || resolved->kind == entry_kind::function) return result;
    auto searched = std::vector<std::size_t>{resolved->inner};
    auto seen = std::unordered_set<std::size_t>{};
    for (auto index = std::size_t{0}; index < searched.size(); ++index) {
        const auto current = searched[index];
        if (!seen.insert(current).second) continue;
        for (const auto& [name, indices] : scopes_[current].names) {
            for (const auto at : indices) result.push_back(&entries_[at]);
        }
        if (scopes_[current].kind != scope_kind::type || scopes_[current].owner == none) continue;
        const auto& type = entries_[scopes_[current].owner];
        for (const auto& base : type.bases) {
            if (const auto* found = base_of(type, base); found != nullptr && found->inner != none) {
                searched.push_back(found->inner);
            }
        }
    }
    return result;
}

auto scope_model::lookup(std::string_view name, scope_point point) const -> const entry* {
    if (!point.valid() || name.empty()) return nullptr;
    return qualified(name, point);
}

auto scope_model::lookup_cpp1(std::string_view name, scope_point point) const
    -> std::vector<const entry*> {
    auto result = std::vector<const entry*>{};
    if (!point.valid() || name.empty() || cpp1_names_.empty()) return result;
    const auto add = [&](std::string_view qualified_name) {
        const auto found = cpp1_names_.find(qualified_name);
        if (found == cpp1_names_.end()) return false;
        for (const auto index : found->second) result.push_back(&cpp1_entries_[index]);
        return true;
    };
    if (name.starts_with("::")) {
        add(name.substr(2));
        return result;
    }
    // The enclosing namespaces, innermost first.
    auto spaces = std::vector<std::size_t>{};
    for (auto scope = point.scope; scope != none; scope = scopes_[scope].parent) {
        if (scopes_[scope].kind == scope_kind::namespace_scope &&
            scopes_[scope].owner != none) {
            spaces.push_back(scopes_[scope].owner);
        }
    }
    for (auto first = std::size_t{0}; first <= spaces.size(); ++first) {
        auto path = std::string{};
        for (auto index = spaces.size(); index > first; --index) {
            path += entries_[spaces[index - 1]].name;
            path += "::";
        }
        if (add(path + std::string{name})) break;
    }
    return result;
}

auto scope_model::lookup_namespace(std::string_view name, scope_point point) const
    -> const entry* {
    if (!point.valid() || name.empty()) return nullptr;
    return qualified(name, point, finds::name_space);
}

auto scope_model::without_namespace_aliases(std::string name, scope_point point) const
    -> std::string {
    auto followed = chain<const entry*>{};
    while (true) {
        const auto separator = name.find("::", 1);
        if (separator == std::string::npos) break;
        const auto* alias = lookup_namespace(name.substr(0, separator), point);
        if (alias == nullptr || alias->target.empty() || !followed.add(alias)) break;
        point = alias->point();
        name = alias->target + name.substr(separator);
    }
    return name;
}

auto scope_model::lookup_qualifier(std::string_view name, scope_point point) const
    -> const entry* {
    if (!point.valid() || name.empty()) return nullptr;
    return qualified(name, point, finds::qualifier);
}

auto scope_model::aliased(const entry& value) const -> const entry* {
    if (value.kind != entry_kind::type || value.alias.empty()) return &value;
    if (const auto known = aliased_.find(&value); known != aliased_.end()) return known->second;
    const auto memoized = memoizes();
    auto dependent = false;
    const auto* found = base_type(parse_type(value.alias), value.point(), {}, dependent, memoized);
    if (memoized) aliased_.emplace(&value, found);
    return found;
}

auto scope_model::memoizes() const -> bool {
    return built_ && lookups_.links().empty() && resolving_.links().empty() &&
        base_searches_.links().empty();
}

auto scope_model::member(const entry& owner, std::string_view name) const -> const entry* {
    const auto* resolved = resolve(owner);
    if (resolved != nullptr) resolved = aliased(*resolved);
    if (resolved == nullptr || resolved->inner == none ||
        resolved->kind == entry_kind::function) {
        return nullptr;
    }
    return find_member(resolved->inner, name);
}

auto scope_model::base_member(const type_id& base, std::string_view name,
                              scope_point point) const -> const entry* {
    const auto* value = base_declaration(base, name, point);
    return value != nullptr &&
            (value->kind == entry_kind::object || value->kind == entry_kind::function)
        ? value : nullptr;
}

auto scope_model::base_nested_type(const type_id& base, std::string_view name,
                                   scope_point point) const -> const entry* {
    const auto* value = base_declaration(base, name, point);
    return value != nullptr && value->kind == entry_kind::type ? value : nullptr;
}

auto scope_model::base_declaration(const type_id& base, std::string_view name,
                                   scope_point point) const -> const entry* {
    // Each base with the point its names are found at, and the types searched.
    auto searched = std::vector<std::pair<const type_id*, scope_point>>{{&base, point}};
    auto types = std::vector<const entry*>{};
    for (auto index = std::size_t{0}; index < searched.size(); ++index) {
        const auto& [type, at] = searched[index];
        auto dependent = false;
        const auto* found = base_type(*type, at, {}, dependent);
        if (found == nullptr || std::ranges::find(types, found) != types.end()) continue;
        types.push_back(found);
        if (const auto* value = member(*found, name); value != nullptr) return value;
        for (const auto& next : found->bases) {
            searched.emplace_back(&next, found->point());
        }
    }
    return nullptr;
}

auto scope_model::cpp1_specialized(const entry& found, const type_id& written,
                                   const cpp1_model& cpp1) const -> bool {
    const auto* type = aliased(found);
    return type != nullptr && type->is_template && cpp1.holds(type->name) &&
        (std::ranges::any_of(written.core().components, &type_name_component::has_arguments) ||
         found.alias.find('<') != std::string::npos);
}

auto scope_model::enclosing_type(scope_point point) const -> const entry* {
    for (auto scope = point.scope; scope != none; scope = scopes_[scope].parent) {
        if (scopes_[scope].kind == scope_kind::type) {
            const auto owner = scopes_[scope].owner;
            return owner == none ? nullptr : &entries_[owner];
        }
    }
    return nullptr;
}

auto scope_model::has_this(scope_point point) const -> bool {
    for (auto scope = point.scope; point.valid() && scope != none;
         scope = scopes_[scope].parent) {
        switch (scopes_[scope].kind) {
        case scope_kind::type:
        case scope_kind::namespace_scope:
            return true;
        case scope_kind::function:
            return scopes_[scope].has_this;
        default:
            break;
        }
    }
    return false;
}

auto scope_model::in_function_expression_outside_function(scope_point point) const -> bool {
    auto inside = false;
    for (auto scope = point.scope; point.valid() && scope != none;
         scope = scopes_[scope].parent) {
        const auto& current = scopes_[scope];
        switch (current.kind) {
        case scope_kind::function_expression:
            if (current.in_default_argument) return true;
            inside = true;
            break;
        case scope_kind::type:
            return inside;
        case scope_kind::function: {
            // An implicit member's scope spans its type, as a generated
            // constructor's does, and holds the member initializers.
            const auto parent = current.parent;
            if (parent == none || scopes_[parent].kind != scope_kind::type ||
                current.spans.empty() || scopes_[parent].spans.empty() ||
                before(current.spans.front().begin, scopes_[parent].spans.front().begin) ||
                before(scopes_[parent].spans.front().begin, current.spans.front().begin)) {
                return false;
            }
            break;
        }
        case scope_kind::namespace_scope:
            return inside;
        default:
            break;
        }
    }
    return false;
}

auto scope_model::member_declaring(source_position position) const -> const entry* {
    for (auto scope = at(position).scope; scope != none; scope = scopes_[scope].parent) {
        if (scopes_[scope].kind != scope_kind::type) continue;
        for (const auto& [name, found] : scopes_[scope].names) {
            for (const auto index : found) {
                const auto& value = entries_[index];
                if (value.kind == entry_kind::object && contains(value.span, position)) {
                    return &value;
                }
            }
        }
        return nullptr;
    }
    return nullptr;
}

auto scope_model::enclosing_namespace(std::size_t scope) const -> std::size_t {
    while (scope != none && scopes_[scope].kind != scope_kind::namespace_scope) {
        scope = scopes_[scope].parent;
    }
    return scope;
}

auto scope_model::in_anonymous_namespace(scope_point point) const -> bool {
    for (auto scope = point.scope; scope != none; scope = scopes_[scope].parent) {
        const auto owner = scopes_[scope].owner;
        if (scopes_[scope].kind == scope_kind::namespace_scope && owner != none &&
            entries_[owner].name == "_") {
            return true;
        }
    }
    return false;
}

auto scope_model::in_template(scope_point point) const -> bool {
    for (auto scope = point.scope; scope != none; scope = scopes_[scope].parent) {
        if (scopes_[scope].declares_template) return true;
    }
    return false;
}

auto scope_model::is_function_template_parameter(const entry& value) const -> bool {
    return value.kind == entry_kind::template_parameter && value.scope != none &&
        (scopes_[value.scope].kind == scope_kind::function ||
         scopes_[value.scope].kind == scope_kind::function_expression);
}

auto scope_model::forward_deduces(const entry& value) const -> bool {
    if (!is_function_template_parameter(value)) return false;
    for (const auto& [name, found] : scopes_[value.scope].names) {
        for (const auto index : found) {
            const auto& parameter = entries_[index];
            if (parameter.kind == entry_kind::parameter &&
                parameter.declared_parameter != nullptr &&
                parameter.declared_parameter->passing == passing_style::forward &&
                parameter.type.kind == type_kind::name &&
                parameter.type.components.size() == 1 && !parameter.type.is_global &&
                !parameter.type.components.front().has_arguments &&
                parameter.type.components.front().identifier == value.name) {
                return true;
            }
        }
    }
    return false;
}

auto scope_model::declares_list_constructor(const entry& value) const -> bool {
    return std::ranges::any_of(declared(value.inner, "operator="), [&](const entry* function) {
        if (function->inner >= scopes_.size()) return false;
        for (const auto& [name, found] : scopes_[function->inner].names) {
            for (const auto index : found) {
                const auto& parameter = entries_[index];
                if (parameter.kind == entry_kind::parameter &&
                    parameter.type.kind == type_kind::name &&
                    !parameter.type.components.empty() &&
                    parameter.type.components.back().identifier == "initializer_list") {
                    return true;
                }
            }
        }
        return false;
    });
}

auto scope_model::has_operator_call_template(const entry& value) const -> bool {
    if (value.holds_generic_function) return true;
    if (value.kind != entry_kind::object && value.kind != entry_kind::parameter &&
        value.kind != entry_kind::statement_parameter) {
        return false;
    }
    const auto* type = &value.type;
    while (type->kind == type_kind::constant && !type->children.empty()) {
        type = &type->children.front();
    }
    // A class not declared here, as a type from a `.h2` header or Cpp1, or a
    // type parameter, may declare one.
    auto alias = type_id{};
    auto point = value.point();
    auto followed = chain<const entry*>{};
    while (true) {
        if (type->kind != type_kind::name || type->components.empty()) return false;
        auto name = std::string{type->is_global ? "::" : ""};
        for (const auto& component : type->components) {
            if (&component != &type->components.front()) name += "::";
            name += component.identifier;
        }
        const auto* found = qualified(name, point);
        if (found != nullptr) found = resolve(*found);
        if (found == nullptr) return true;
        if (found->kind == entry_kind::template_parameter) return found->type.empty();
        if (found->kind != entry_kind::type) return false;
        if (found->alias.empty()) {
            return found->inner != none &&
                std::ranges::any_of(declared(found->inner, "operator()"),
                                    [](const entry* function) { return function->is_template; });
        }
        if (!followed.add(found)) return false;
        alias = parse_type(found->alias);
        type = &alias;
        point = found->point();
    }
}

auto scope_model::under_initialization(const entry& value, scope_point point) const -> bool {
    if (value.kind != entry_kind::object && value.kind != entry_kind::statement_parameter) {
        return false;
    }
    for (auto scope = point.scope, ordinal = point.ordinal; scope != none;
         ordinal = scopes_[scope].anchor, scope = scopes_[scope].parent) {
        if (scope == value.scope) return ordinal == value.ordinal;
    }
    return false;
}

auto scope_model::outside_function_expression(const entry& value, scope_point point) const
    -> bool {
    if ((value.kind != entry_kind::object && value.kind != entry_kind::parameter &&
         value.kind != entry_kind::statement_parameter) ||
        value.is_static_or_alias || scopes_[value.scope].kind == scope_kind::namespace_scope ||
        scopes_[value.scope].kind == scope_kind::type) {
        return false;
    }
    auto crossed = false;
    for (auto scope = point.scope; scope != none; scope = scopes_[scope].parent) {
        if (scope == value.scope) return crossed;
        crossed = crossed || scopes_[scope].kind == scope_kind::function_expression;
    }
    return false;
}

auto scope_model::overloads(const entry& value) const -> std::vector<const entry*> {
    auto result = std::vector<const entry*>{};
    if (value.scope == none) return {&value};
    const auto& names = scopes_[value.scope].names;
    if (const auto found = names.find(value.name); found != names.end()) {
        for (const auto index : found->second) result.push_back(&entries_[index]);
    }
    if (result.empty()) result.push_back(&value);
    return result;
}

auto scope_model::declared(std::size_t scope, std::string_view name) const
    -> std::vector<const entry*> {
    auto result = std::vector<const entry*>{};
    if (scope >= scopes_.size()) return result;
    const auto& names = scopes_[scope].names;
    if (const auto found = names.find(name); found != names.end()) {
        for (const auto index : found->second) result.push_back(&entries_[index]);
    }
    return result;
}

auto scope_model::namespace_functions(std::string_view name) const -> std::vector<const entry*> {
    auto result = std::vector<const entry*>{};
    auto spaces = std::set<std::size_t>{};
    for (const auto& value : entries_) {
        if (value.kind == entry_kind::function && value.name == name && value.scope != 0 &&
            value.scope < scopes_.size() && scopes_[value.scope].kind == scope_kind::namespace_scope &&
            !scopes_[value.scope].generated && spaces.insert(value.scope).second) {
            result.push_back(&value);
        }
    }
    return result;
}

auto scope_model::qualified_name(const entry& value) const -> std::string {
    auto result = "::" + value.name;
    for (auto scope = value.scope; scope != none; scope = scopes_[scope].parent) {
        if (scopes_[scope].kind != scope_kind::namespace_scope) return {};
        const auto owner = scopes_[scope].owner;
        if (owner != none && entries_[owner].name != "_") {
            result = "::" + entries_[owner].name + result;
        }
    }
    return result;
}

auto scope_model::has_value_template_parameter(const entry& value) const -> bool {
    if (value.inner >= scopes_.size()) return false;
    for (const auto& [name, indexes] : scopes_[value.inner].names) {
        for (const auto index : indexes) {
            if (entries_[index].kind == entry_kind::template_parameter &&
                !entries_[index].type.empty()) {
                return true;
            }
        }
    }
    return false;
}

auto scope_model::takes_value_argument(const entry& value, std::size_t index) const -> bool {
    const auto candidates = overloads(value);
    return std::ranges::all_of(candidates, [&](const entry* candidate) {
        const auto& parameters = candidate->template_parameters;
        if (parameters.empty()) return false;
        const auto& parameter = index < parameters.size() ? parameters[index] : parameters.back();
        return (index < parameters.size() || parameter.is_variadic) &&
            !parameter.is_type_parameter();
    });
}

auto scope_model::declared_in(const entry& value, const entry& owner) const -> bool {
    const auto* resolved = resolve(owner);
    return resolved != nullptr && resolved->inner != none && value.scope == resolved->inner;
}

auto scope_model::overload_has_this(const entry& value) const -> bool {
    if (value.has_this || value.scope == none) return value.has_this;
    const auto& names = scopes_[value.scope].names;
    const auto found = names.find(value.name);
    return found != names.end() &&
        std::any_of(found->second.begin(), found->second.end(), [&](std::size_t index) {
            return entries_[index].kind == entry_kind::function && entries_[index].has_this;
        });
}

auto scope_model::no_member_takes(const entry& value, std::size_t count,
                                  std::size_t expansions) const -> bool {
    if (value.kind != entry_kind::function || value.scope == none ||
        scopes_[value.scope].kind != scope_kind::type) {
        return false;
    }
    const auto takes = [&](const entry& function) {
        if (function.inner == none) return true;
        auto required = std::size_t{0};
        auto allowed = std::size_t{0};
        auto variadic = false;
        for (const auto& [name, indexes] : scopes_[function.inner].names) {
            for (const auto index : indexes) {
                const auto* parameter = entries_[index].declared_parameter;
                if (entries_[index].kind != entry_kind::parameter || parameter == nullptr ||
                    entries_[index].scope != function.inner || name == "this") {
                    continue;
                }
                variadic = variadic || parameter->is_variadic;
                if (parameter->is_variadic) continue;
                ++allowed;
                if (parameter->default_value.empty()) ++required;
            }
        }
        if (expansions != 0) return variadic || count - expansions <= allowed;
        return count >= required && (variadic || count <= allowed);
    };
    const auto found = overloads(value);
    return std::all_of(found.begin(), found.end(), [&](const entry* overload) {
        return overload->kind == entry_kind::function && overload->has_this && !takes(*overload);
    });
}

auto scope_model::declared_by(const statement& value) const -> const entry* {
    const auto found = statement_entries_.find(&value);
    return found == statement_entries_.end() ? nullptr : &entries_[found->second];
}

auto scope_model::declared_by(const statement::destructuring_form::binding& value) const
    -> const entry* {
    const auto found = binding_entries_.find(&value);
    return found == binding_entries_.end() ? nullptr : &entries_[found->second];
}

auto scope_model::declared_as(const parameter& value) const -> const entry* {
    const auto found = parameter_entries_.find(&value);
    return found == parameter_entries_.end() ? nullptr : &entries_[found->second];
}

auto scope_model::loop_of(const parameter& value) const -> const statement* {
    const auto found = range_loops_.find(&value);
    return found == range_loops_.end() ? nullptr : found->second;
}

auto scope_model::declared_as(const function_expression::capture& value) const -> const entry* {
    const auto found = capture_entries_.find(&value);
    return found == capture_entries_.end() ? nullptr : &entries_[found->second];
}

auto scope_model::parameter_of(symbol_id function, std::string_view name) const
    -> const entry* {
    const auto found = declaration_scopes_.find(function);
    if (found == declaration_scopes_.end()) return nullptr;
    const auto* value = find_in(found->second, 0, name);
    return value != nullptr && value->kind == entry_kind::parameter ? value : nullptr;
}

auto scope_model::at(const statement& value) const -> scope_point {
    const auto found = statement_points_.find(&value);
    return found == statement_points_.end() ? scope_point{} : found->second;
}

auto scope_model::at(const initialized_parameter& value) const -> scope_point {
    const auto found = statement_points_.find(&value);
    return found == statement_points_.end() ? scope_point{} : found->second;
}

// Declaration spans cover the declaration, but a statement's span may end at
// its first token, so a block scope extends from its first item to the next
// block scope or item of its parent, or to its end when that is known. Items
// and regions in source order are searched by bisection.
auto scope_model::at(source_position position) const -> scope_point {
    auto scope = std::size_t{0};
    for (;;) {
        const auto& current = scopes_[scope];
        const auto& items = current.items;
        // The last item that begins at or before `position`, or in a scope
        // without order the last that contains it.
        const auto at_item = [&](std::size_t index) {
            return ordered(scope) ? !before(position, items[index].span.begin)
                                  : contains(items[index].span, position);
        };
        auto ordinal = none;
        const auto& sorted = current.sorted_items;
        const auto count = static_cast<std::size_t>(
            std::upper_bound(sorted.begin(), sorted.end(), position,
                [&](const source_position& value, std::size_t index) {
                    return before(value, items[index].span.begin);
                }) - sorted.begin());
        if (count > 0 && at_item(sorted[count - 1])) ordinal = sorted[count - 1];
        for (const auto index : current.unsorted_items) {
            if (at_item(index) && (ordinal == none || ordinal < index)) ordinal = index;
        }
        if (ordinal == none && ordered(scope)) ordinal = 0;
        // The innermost child scope containing `position`: the one that
        // begins last, then ends first; of equal spans, the first added.
        auto next = none;
        auto next_span = source_span{};
        const auto inner = [&](const source_span& span, std::size_t child) {
            if (next == none) return true;
            if (before(next_span.begin, span.begin) != before(span.begin, next_span.begin)) {
                return before(next_span.begin, span.begin);
            }
            if (before(span.end, next_span.end) != before(next_span.end, span.end)) {
                return before(span.end, next_span.end);
            }
            return child < next;
        };
        const auto found = std::upper_bound(current.regions.begin(), current.regions.end(),
            position, [](const source_position& value, const auto& region) {
                return before(value, region.first.begin);
            });
        if (found != current.regions.begin() && contains(std::prev(found)->first, position)) {
            std::tie(next_span, next) = *std::prev(found);
        }
        for (const auto& [span, child] : current.overlapping_regions) {
            if (contains(span, position) && inner(span, child)) {
                next = child;
                next_span = span;
            }
        }
        if (next == none && ordinal < items.size()) {
            for (const auto child : items[ordinal].blocks) {
                const auto& span = scopes_[child].spans.front();
                const auto bounded = before(span.begin, span.end);
                if (!before(position, span.begin) && (!bounded || !before(span.end, position))) {
                    next = child;
                }
            }
        }
        if (next == none) return {scope, ordinal};
        scope = next;
    }
}

auto scope_model::inside(symbol_id declaration) const -> scope_point {
    if (const auto found = declaration_scopes_.find(declaration);
        found != declaration_scopes_.end()) {
        return {found->second, ordered(found->second) ? std::size_t{0} : none};
    }
    if (const auto found = declaration_entries_.find(declaration);
        found != declaration_entries_.end()) {
        const auto& value = entries_[found->second];
        return value.point();
    }
    return {};
}

auto scope_model::outside(symbol_id declaration) const -> scope_point {
    if (const auto found = declaration_entries_.find(declaration);
        found != declaration_entries_.end()) {
        const auto& value = entries_[found->second];
        return value.point();
    }
    if (const auto found = declaration_scopes_.find(declaration);
        found != declaration_scopes_.end()) {
        const auto& scope = scopes_[found->second];
        return {scope.parent, scope.anchor};
    }
    return {};
}

auto unaliased(type_id type, const scope_model& scopes, scope_point point) -> type_id {
    auto followed = chain<const scope_model::entry*>{};
    while (true) {
        auto& core = type.core();
        if (core.kind != type_kind::name || core.components.empty()) break;
        auto name = std::string{core.is_global ? "::" : ""};
        for (auto index = std::size_t{0}; index < core.components.size(); ++index) {
            // A member of a specialization, `Box<int>::Inner`, may be specialized.
            if (index + 1 < core.components.size() && core.components[index].has_arguments) {
                return type;
            }
            if (index != 0) name += "::";
            name += core.components[index].identifier;
        }
        // A base of Cpp1 code may declare a type of an unqualified name.
        if (!core.is_global && core.components.size() == 1 &&
            scopes.in_unseen_base(name, point)) {
            break;
        }
        const auto* entry = scopes.lookup(name, point);
        if (entry != nullptr) entry = scopes.resolve(*entry);
        if (entry == nullptr || entry->kind != scope_model::entry_kind::type ||
            entry->alias.empty() || !followed.add(entry)) {
            break;
        }
        point = entry->point();
        core = parse_type(entry->alias);
    }
    return in_std(std::move(type), scopes, point);
}

auto in_std(type_id type, const scope_model& scopes, scope_point point) -> type_id {
    auto& core = type.core();
    if (core.kind != type_kind::name && core.kind != type_kind::function) return type;
    const auto& text = core.text;
    auto spelled = std::string{};
    auto replaced = false;
    // Each name that leads a qualified name, also in a template argument or
    // a function type's parameter or result, outside literals.
    for (auto at = std::size_t{0}; at < text.size();) {
        if (text[at] == '"' || text[at] == '\'') {
            auto end = at + 1;
            while (end < text.size() && text[end] != text[at]) end += text[end] == '\\' ? 2 : 1;
            end = std::min(end + 1, text.size());
            spelled.append(text, at, end - at);
            at = end;
            continue;
        }
        if (!detail::is_identifier_continue(text[at]) ||
            (at != 0 && detail::is_identifier_continue(text[at - 1]))) {
            spelled += text[at++];
            continue;
        }
        auto end = at;
        while (end < text.size() && detail::is_identifier_continue(text[end])) ++end;
        const auto name = std::string_view{text}.substr(at, end - at);
        // The name follows nothing, `::` of a global name, or a token other
        // than `.` of a member or `::` of a qualified name.
        const auto previous = [&](std::size_t position) {
            while (position != 0 && text[position - 1] == ' ') --position;
            return position;
        };
        auto before = previous(at);
        const auto global = before >= 2 && text.compare(before - 2, 2, "::") == 0;
        if (global) before = previous(before - 2);
        const auto leads = text.compare(end, 2, "::") == 0 && name != "std" &&
            std::isdigit(static_cast<unsigned char>(name.front())) == 0 &&
            (before == 0 || (global ? !detail::is_identifier_continue(text[before - 1]) &&
                                          text[before - 1] != '>'
                                    : text[before - 1] != '.'));
        if (leads) {
            const auto first = (global ? "::" : "") + std::string{name} + "::";
            // The name of the namespace the leading name names, and `::`.
            auto space = scopes.without_namespace_aliases(first + "_", point);
            space.pop_back();
            if (space != first && (space.starts_with("std::") || space.starts_with("::std::"))) {
                if (global) spelled.erase(spelled.rfind("::"));
                spelled += space.substr(0, space.size() - 2);
                replaced = true;
                at = end;
                continue;
            }
        }
        spelled.append(name);
        at = end;
    }
    if (replaced) core = parse_type(spelled);
    return type;
}

namespace {

// `is_reference_type`, through the aliases `followed` not yet followed.
auto reference_type(const type_id& type, const scope_model& scopes, scope_point point,
                    chain<const scope_model::entry*>& followed) -> bool {
    if (type.kind == type_kind::reference) return true;
    if (type.kind == type_kind::constant) {
        return !type.children.empty() && reference_type(type.children.front(), scopes, point, followed);
    }
    if (type.kind != type_kind::name || type.components.empty()) return false;
    auto name = std::string{type.is_global ? "::" : ""};
    for (auto index = std::size_t{0}; index < type.components.size(); ++index) {
        if (index + 1 < type.components.size() && type.components[index].has_arguments) {
            return false;
        }
        if (index != 0) name += "::";
        name += type.components[index].identifier;
    }
    const auto* entry = scopes.lookup(name, point);
    if (entry != nullptr) entry = scopes.resolve(*entry);
    if (entry == nullptr) {
        if (name.starts_with("::")) name.erase(0, 2);
        if (name.starts_with("cpp2::")) name.erase(0, 6);
        return name == "cpp1_ref" || name == "cpp1_rvalue_ref";
    }
    return entry->kind == scope_model::entry_kind::type && !entry->alias.empty() && followed.add(entry) &&
        reference_type(parse_type(entry->alias), scopes, entry->point(), followed);
}

}

auto is_reference_type(const type_id& type, const scope_model& scopes, scope_point point) -> bool {
    auto followed = chain<const scope_model::entry*>{};
    return reference_type(type, scopes, point, followed);
}

namespace {

// Whether `entry` is a template parameter or an alias of a type that names one
// or a `decltype`, with `known` the aliases decided and `deciding` those being
// decided; `cut` is set when the answer rests on one being decided.
auto is_dependent_scope(const scope_model::entry* entry, const scope_model& scopes,
                        std::unordered_map<const scope_model::entry*, bool>& known,
                        chain<const scope_model::entry*>& deciding, bool& cut) -> bool {
    if (entry == nullptr) return false;
    if (entry->kind == scope_model::entry_kind::template_parameter) return true;
    if (entry->kind != scope_model::entry_kind::type || entry->alias.empty()) return false;
    if (const auto found = known.find(entry); found != known.end()) return found->second;
    const auto step = chain<const scope_model::entry*>::step{deciding, entry};
    if (!step.entered()) {
        cut = true;
        return false;
    }
    auto reached = false;
    const auto dependent = [&] {
        if (mentions_decltype(parse_type(entry->alias))) return true;
        const auto parsed = parse_expression_text(entry->alias);
        const auto point = entry->point();
        return std::any_of(parsed.tokens.begin(), parsed.tokens.end(), [&](const auto& value) {
            return value.kind == expression_token_kind::identifier &&
                is_dependent_scope(scopes.lookup(value.text, point), scopes, known, deciding, reached);
        });
    }();
    // An answer that rests on an alias being decided is decided again when asked again.
    if (dependent || !reached) known.emplace(entry, dependent);
    cut = cut || (reached && !dependent);
    return dependent;
}

}

auto is_nested_in_template(const scope_model::entry* entry, const scope_model& scopes) -> bool {
    if (entry == nullptr || entry->kind != scope_model::entry_kind::type ||
        !entry->alias.empty()) {
        return false;
    }
    for (const auto* owner = scopes.enclosing_type(entry->point());
         owner != nullptr; owner = scopes.enclosing_type(owner->point())) {
        if (owner->is_template) return true;
    }
    return false;
}

auto is_dependent_entry(const scope_model::entry* entry, const scope_model& scopes) -> bool {
    auto deciding = chain<const scope_model::entry*>{};
    auto cut = false;
    auto inner = std::unordered_map<const scope_model::entry*, bool>{};
    return is_dependent_scope(entry, scopes, scopes.memoizes() ? scopes.dependent_aliases_ : inner,
                              deciding, cut) ||
        is_nested_in_template(entry, scopes);
}

}
