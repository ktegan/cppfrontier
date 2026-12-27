#include "scope_model.hpp"

#include "cpp1_text.hpp"
#include "ir_walk.hpp"
#include "metafunction_names.hpp"
#include "name_spelling.hpp"

#include <algorithm>
#include <iterator>
#include <type_traits>
#include <utility>

namespace cppfrontier {

namespace {

constexpr auto none = scope_point::none;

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

// The types that `clause` joins by `&&`.
auto required_types(const parsed_expression& clause) -> std::vector<type_id> {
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

}

// Builds a model from a program: what only the building needs is held here.
class scope_model::builder final {
public:
    builder(scope_model& model, const ir_program& program) : model_{model}, program_{program} {}
    auto build() -> void;

private:
    // The declarations of the file, apart from its function expressions.
    auto add_program() -> void;
    // The function expressions and the names that expressions bind, each
    // site once, enclosing ones first, so a nested one is placed inside its parent.
    auto add_expression_sites() -> void;
    // The declarations of Cpp1 lines, by qualified name.
    auto add_cpp1_declarations() -> void;
    // The namespace scopes by qualified name, which Cpp1 namespace braces of
    // that name reopen.
    auto declare_cpp1_names() -> void;
    // Finds the namespace that each using-directive names.
    auto resolve_directives() -> void;
    // The names whose declarations in a namespace disagree in kind across
    // the branches of an `#if` group, as `k: int = 1;` and `k: type == int;`.
    auto find_unknown_kinds() -> void;
    // A template parameter whose kind names a concept, `T: C`, is a type.
    auto read_concept_parameters() -> void;
    // Whether each type has a base of Cpp1 code.
    auto find_unseen_bases() -> void;

    // Whether a declaration of `kind`, `type` and `initializer` is an object
    // that holds a generic function expression, see `entry::holds_generic_function`.
    [[nodiscard]] auto holds_generic_function(declaration_kind kind, const type_id& type,
                                              std::string_view initializer) const -> bool;
    auto add_scope(scope_kind kind, std::size_t parent, std::size_t anchor,
                   std::vector<source_span> spans, bool generated) -> std::size_t;
    auto add_item(std::size_t scope, source_span span) -> std::size_t;
    auto add_region(std::size_t scope, source_span span, std::size_t child) -> void;
    auto add_entry(entry value) -> std::size_t;
    // The symbol of `value`, declared in `parent` when one is given.
    [[nodiscard]] auto parameter_symbol(const parameter& value,
                                        std::optional<symbol_id> parent) const -> symbol_id;
    [[nodiscard]] auto template_parameter_symbol(const template_parameter& value,
                                                 symbol_id parent) const -> symbol_id;
    auto add_declaration(const ir_declaration& declaration, std::size_t scope, bool generated)
        -> void;
    // The Cpp1 declaration of `declaration` of an included header in `scope`.
    auto included_cpp1(const ir_declaration& declaration, std::size_t scope)
        -> const cpp1_model::declaration&;
    auto add_function_scope(const ir_declaration& declaration, scope_kind kind,
                            std::size_t parent, std::size_t anchor, bool generated)
        -> std::size_t;
    auto add_statements(const statement_list& statements, std::size_t scope, bool generated)
        -> void;
    auto add_statement(const statement& value, std::size_t scope, bool generated) -> void;
    // Adds a scope for the names a condition of `value` binds, in which `body`
    // is nested, and returns the body's block scope; just the block without them.
    auto add_bound(const statement& value, const std::vector<statement::binding>& bindings,
                   const statement_list& body, std::size_t parent, std::size_t anchor,
                   bool generated) -> std::size_t;
    // Adds a block scope for `statements` and `leading`, unless both are empty, and returns it.
    auto add_nested(const statement_list& statements, std::size_t parent, std::size_t anchor,
                    const parameter* leading, bool generated) -> std::size_t;

    scope_model& model_;
    const ir_program& program_;
    // The names of the function expressions that have template parameters.
    std::unordered_set<std::string, name_hash, std::equal_to<>> generic_function_expressions_;
    std::vector<const ir_declaration*> function_expressions_;
    // Symbols declared inside others by name and position, to find those of parameters.
    std::map<std::tuple<std::string, std::uint32_t, std::uint32_t>, std::vector<const symbol*>>
        parameter_symbols_;
    // The function expressions that default arguments hold.
    std::unordered_set<std::string> default_argument_expressions_;
    // While adding the declarations of included headers.
    bool including_ = false;
};

scope_model::scope_model(const ir_program& program) { builder{*this, program}.build(); }

auto scope_model::builder::build() -> void {
    static_cast<void>(add_scope(scope_kind::namespace_scope, none, none, {}, false));
    add_program();
    add_expression_sites();
    // The scopes of included headers' declarations hold no source position.
    including_ = true;
    for (const auto& declaration : program_.included) add_declaration(declaration, 0, true);
    including_ = false;
    add_cpp1_declarations();
    declare_cpp1_names();
    resolve_directives();
    find_unknown_kinds();
    read_concept_parameters();
    find_unseen_bases();
    model_.built_ = true;
}

auto scope_model::builder::add_program() -> void {
    for (const auto& value : program_.symbols) {
        if (value.id != invalid_symbol && value.parent != invalid_symbol) {
            parameter_symbols_[{value.name, value.span.begin.line, value.span.begin.column}]
                .push_back(&value);
        }
    }
    for (const auto& declaration : program_.declarations) {
        if (is_function_expression_name(declaration.name) && !declaration.template_parameters.empty()) {
            generic_function_expressions_.insert(declaration.name);
        }
    }
    for (const auto& declaration : program_.declarations) {
        if (is_function_expression_name(declaration.name)) function_expressions_.push_back(&declaration);
        else add_declaration(declaration, 0, false);
    }
}

auto scope_model::builder::add_expression_sites() -> void {
    auto bindings = std::vector<expression_bindings>{};
    ir_detail::visit_source_texts(program_, [&](const expression_text& text) {
        add_expression_bindings(text, text.root, false, bindings);
    });
    struct site final {
        source_span span;
        const ir_declaration* function_expression = nullptr;
        const expression_bindings* bound = nullptr;
    };
    auto sites = std::vector<site>{};
    for (const auto* declaration : function_expressions_) {
        sites.push_back({declaration->span, declaration, nullptr});
    }
    for (const auto& bound : bindings) sites.push_back({bound.span, nullptr, &bound});
    std::ranges::stable_sort(sites, [](const site& left, const site& right) {
        return left.span.begin != right.span.begin ? left.span.begin < right.span.begin
                                                   : right.span.end < left.span.end;
    });
    for (auto index = std::size_t{0}; index < sites.size(); ++index) {
        if (const auto* bound = sites[index].bound) {
            // A generated declaration's copy of a source text binds nothing more.
            if (index > 0 && sites[index - 1].bound != nullptr &&
                sites[index - 1].span.begin >= bound->span.begin) {
                continue;
            }
            const auto point = model_.at(bound->span.begin);
            if (!point.valid() || point.ordinal >= model_.scopes_[point.scope].items.size()) continue;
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
        auto point = model_.at(declaration->span.begin);
        if (!point.valid()) point = {0, none};
        const auto scope = add_function_scope(*declaration, scope_kind::function_expression,
                                              point.scope, point.ordinal, false);
        // Each capture `_N` is an entry of the scope, which lookup does not
        // find: the name table binds the body's `_N` to its capture.
        if (const auto* expression = find_function_expression(program_.function_expressions,
                                                              declaration->name)) {
            for (const auto& capture : expression->captures) {
                auto value = entry{};
                value.name = capture.name;
                value.span.begin = value.span.end =
                    capture.expression.position_of(0).value_or(declaration->span.begin);
                value.scope = scope;
                value.ordinal = 0;
                value.declared_capture = &capture;
                model_.capture_entries_.try_emplace(&capture, model_.entries_.size());
                model_.entries_.push_back(std::move(value));
            }
        }
        model_.scopes_[scope].in_default_argument =
            default_argument_expressions_.contains(declaration->name);
    }
}

auto scope_model::builder::add_cpp1_declarations() -> void {
    for (const auto& declaration : program_.cpp1.declarations) {
        if (!declaration.at_namespace_scope) continue;
        auto value = entry{};
        value.name = declaration.name;
        value.kind = cpp1_entry_kind(declaration.kind);
        value.span.begin = value.span.end = {declaration.line, 1};
        value.cpp1 = &declaration;
        value.included = declaration.included;
        model_.cpp1_names_[declaration.space.empty() ? declaration.name
                                              : declaration.space + "::" + declaration.name]
            .push_back(model_.cpp1_entries_.size());
        model_.cpp1_entries_.push_back(std::move(value));
    }
}

auto scope_model::builder::declare_cpp1_names() -> void {
    if (model_.cpp1_entries_.empty()) return;
    auto paths = std::unordered_map<std::string, std::vector<std::size_t>>{};
    auto path_of = std::vector<std::string>(model_.scopes_.size());
    for (auto scope = std::size_t{0}; scope < model_.scopes_.size(); ++scope) {
        const auto& value = model_.scopes_[scope];
        if (value.kind != scope_kind::namespace_scope) continue;
        if (value.parent != none && value.owner != none) {
            const auto& outer = path_of[value.parent];
            path_of[scope] = (outer.empty() ? "" : outer + "::") + model_.entries_[value.owner].name;
        }
        paths[path_of[scope]].push_back(scope);
    }
    // The Cpp1 namespaces that Cpp1 using-directives in namespace braces
    // nominate, with the namespaces of those braces, for whose lookups
    // their names count as declared there.
    auto joins = std::unordered_map<std::string, std::vector<std::string>>{};
    for (const auto& directive : program_.cpp1.using_directives) {
        if (!directive.at_namespace_scope || directive.space.empty()) continue;
        const auto rooted = directive.target.starts_with("::");
        const auto target = rooted ? directive.target.substr(2) : directive.target;
        for (auto outer = rooted ? std::string{} : directive.space;;) {
            const auto named = outer.empty() ? target : outer + "::" + target;
            const auto found = model_.cpp1_names_.find(named);
            if (found != model_.cpp1_names_.end() &&
                std::ranges::any_of(found->second, [&](std::size_t index) {
                    return model_.cpp1_entries_[index].kind == entry_kind::namespace_node;
                })) {
                joins[named].push_back(directive.space);
                break;
            }
            if (outer.empty()) break;
            outer = std::string{detail::qualifier_name(outer)};
        }
    }
    for (const auto& value : model_.cpp1_entries_) {
        const auto declare = [&](const std::string& space) {
            const auto found = paths.find(space);
            if (found == paths.end()) return;
            for (const auto scope : found->second) {
                model_.cpp1_declared_[value.name].emplace_back(scope, value.kind);
            }
        };
        declare(value.cpp1->space);
        if (const auto joined = joins.find(value.cpp1->space); joined != joins.end()) {
            for (const auto& space : joined->second) declare(space);
        }
    }
}

auto scope_model::builder::resolve_directives() -> void {
    // A Cpp1 using-directive at file scope, or in an inline namespace there,
    // applies to the whole file; one that names no namespace declared here
    // nominates Cpp1 code's names.
    for (const auto& directive : program_.cpp1.using_directives) {
        if (!directive.at_namespace_scope || !directive.scope.empty()) continue;
        model_.scopes_[0].using_namespaces.push_back({0, directive.target, none});
    }
    // Each using-directive names the namespace its target finds where it
    // appears, through the directives resolved before it.
    for (auto changed = true; changed;) {
        changed = false;
        for (auto scope = std::size_t{0}; scope < model_.scopes_.size(); ++scope) {
            for (auto& directive : model_.scopes_[scope].using_namespaces) {
                if (directive.named != none) continue;
                const auto* named =
                    model_.qualified(directive.target, {scope, directive.ordinal}, finds::name_space);
                if (named != nullptr) named = model_.resolve(*named);
                if (named == nullptr || named->inner == none) continue;
                directive.named = named->inner;
                changed = true;
            }
        }
    }
}

auto scope_model::builder::find_unknown_kinds() -> void {
    for (auto& value : model_.scopes_) {
        if (value.kind != scope_kind::namespace_scope) continue;
        for (const auto& [name, indexes] : value.names) {
            const auto kind_of = [&](std::size_t index) { return model_.resolve(model_.entries_[index])->kind; };
            if (std::ranges::all_of(indexes, [&](std::size_t index) {
                    return kind_of(index) == kind_of(indexes.front());
                })) {
                continue;
            }
            for (auto left = indexes.begin(); left != indexes.end(); ++left) {
                if (std::any_of(std::next(left), indexes.end(), [&](std::size_t right) {
                        return kind_of(*left) != kind_of(right) &&
                            program_.cpp1.regions.excludes(model_.entries_[*left].span.begin.line,
                                                          model_.entries_[right].span.begin.line);
                    })) {
                    value.unknown_kinds.insert(name);
                    break;
                }
            }
        }
    }
}

auto scope_model::builder::read_concept_parameters() -> void {
    for (auto& value : model_.entries_) {
        if (value.kind != entry_kind::template_parameter || value.type.kind != type_kind::name) {
            continue;
        }
        const auto* found = model_.lookup(name_without_arguments(value.type), value.point());
        if (found != nullptr) found = model_.resolve(*found);
        if (found == nullptr || found->kind != entry_kind::concept_declaration) continue;
        value.concept_type = std::exchange(value.type, {});
        value.is_constant = false;
    }
}

auto scope_model::builder::find_unseen_bases() -> void {
    model_.unseen_bases_.assign(model_.scopes_.size(), false);
    auto known = std::vector<std::uint8_t>(model_.scopes_.size(), 0);
    for (auto scope = std::size_t{0}; scope < model_.scopes_.size(); ++scope) {
        if (model_.scopes_[scope].kind == scope_kind::type && model_.scopes_[scope].owner != none) {
            auto cut = false;
            model_.unseen_bases_[scope] = model_.has_unseen_base(scope, known, cut);
        }
    }
}

auto scope_model::builder::add_scope(scope_kind kind, std::size_t parent, std::size_t anchor,
                            std::vector<source_span> spans, bool generated) -> std::size_t {
    const auto index = model_.scopes_.size();
    model_.scopes_.push_back({kind, parent, anchor, std::move(spans), {}, {}, {}, false, generated, none});
    if (parent == none) return index;
    model_.scopes_[parent].children.push_back(index);
    if (kind == scope_kind::namespace_scope) {
        for (auto outer = parent; outer != none && !model_.scopes_[outer].nests_namespace;
             outer = model_.scopes_[outer].parent) {
            model_.scopes_[outer].nests_namespace = true;
        }
    }
    if (generated) return index;
    if (kind == scope_kind::block || kind == scope_kind::statement_parameters) {
        model_.scopes_[parent].items[anchor].blocks.push_back(index);
    }
    else {
        for (const auto& span : model_.scopes_[index].spans) add_region(parent, span, index);
    }
    return index;
}

auto scope_model::builder::add_item(std::size_t scope, source_span span) -> std::size_t {
    auto& owner = model_.scopes_[scope];
    const auto index = owner.items.size();
    const auto sorted = owner.sorted_items.empty() || [&] {
        const auto& last = owner.items[owner.sorted_items.back()].span;
        return span.begin >= last.begin && (model_.ordered(scope) || span.end >= last.end);
    }();
    (sorted ? owner.sorted_items : owner.unsorted_items).push_back(index);
    owner.items.push_back({span, {}});
    return index;
}

auto scope_model::builder::add_region(std::size_t scope, source_span span, std::size_t child) -> void {
    auto& regions = model_.scopes_[scope].regions;
    const auto position = std::upper_bound(regions.begin(), regions.end(), span.begin,
        [](const source_position& value, const auto& region) { return value < region.first.begin; });
    if ((position != regions.begin() && std::prev(position)->first.end >= span.begin) ||
        (position != regions.end() && span.end >= position->first.begin)) {
        model_.scopes_[scope].overlapping_regions.emplace_back(span, child);
    }
    else {
        regions.insert(position, {span, child});
    }
}

auto scope_model::builder::parameter_symbol(const parameter& value,
                                   std::optional<symbol_id> parent) const -> symbol_id {
    const auto found = parameter_symbols_.find(
        {value.name, value.name_span.begin.line, value.name_span.begin.column});
    if (found == parameter_symbols_.end()) return invalid_symbol;
    for (const auto* candidate : found->second) {
        if (!parent || candidate->parent == *parent) return candidate->id;
    }
    return invalid_symbol;
}

auto scope_model::builder::template_parameter_symbol(const template_parameter& value,
                                            symbol_id parent) const -> symbol_id {
    const auto found = parameter_symbols_.find(
        {value.name, value.name_span.begin.line, value.name_span.begin.column});
    if (found == parameter_symbols_.end()) return invalid_symbol;
    for (const auto* candidate : found->second) {
        if (candidate->parent == parent) return candidate->id;
    }
    return invalid_symbol;
}

auto scope_model::builder::add_entry(entry value) -> std::size_t {
    const auto index = model_.entries_.size();
    if (!value.name.empty()) {
        auto& scope = model_.scopes_[value.scope];
        scope.names[value.name].push_back(index);
        if (scope.kind == scope_kind::type) model_.member_names_.insert(value.name);
        scope.declares_template = scope.declares_template ||
            value.kind == entry_kind::template_parameter ||
            (value.kind == entry_kind::parameter && value.type.is_wildcard() &&
             scope.kind != scope_kind::block && value.name != "this" && value.name != "that");
    }
    if (value.declared_parameter != nullptr) {
        model_.parameter_entries_.try_emplace(value.declared_parameter, index);
    }
    model_.entries_.push_back(std::move(value));
    return index;
}

auto scope_model::builder::holds_generic_function(declaration_kind kind, const type_id& type,
                                         std::string_view initializer) const -> bool {
    const auto first = initializer.find_first_not_of(" \t\n");
    const auto last = initializer.find_last_not_of(" \t\n;");
    return kind == declaration_kind::object && type.is_wildcard() &&
        first != std::string_view::npos &&
        generic_function_expressions_.contains(initializer.substr(first, last + 1 - first));
}

auto scope_model::builder::add_function_scope(const ir_declaration& declaration, scope_kind kind,
                                     std::size_t parent, std::size_t anchor, bool generated)
    -> std::size_t {
    const auto scope = add_scope(kind, parent, anchor, {declaration.span}, generated);
    model_.scopes_[scope].has_this = declaration.is_generated ||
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
        ? model_.statement_points_.find(body->statements.front().get()) : model_.statement_points_.end();
    if (declaration.symbol != invalid_symbol) {
        model_.declaration_scopes_.try_emplace(declaration.symbol,
            shared != model_.statement_points_.end() ? shared->second.scope : scope);
    }
    if (body != nullptr && shared == model_.statement_points_.end()) {
        add_statements(body->statements, scope, generated);
    }
    return scope;
}

auto scope_model::builder::add_declaration(const ir_declaration& declaration, std::size_t scope,
                                  bool generated) -> void {
    generated = generated || declaration.is_generated;
    if (declaration.kind == declaration_kind::using_declaration &&
        declaration.using_name.ends_with(wildcard_suffix)) {
        model_.scopes_[scope].using_namespaces.push_back({model_.scopes_[scope].items.size(),
            std::string{without_suffix(declaration.using_name, wildcard_suffix)}});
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
    value.is_literal_constant = value.is_constant && detail::integer_literal_value(declaration.alias.source()).has_value();
    value.is_constexpr_function =
        declaration.kind == declaration_kind::function && declaration.is_constexpr;
    value.holds_generic_function =
        holds_generic_function(declaration.kind, declaration.type,
                               declaration.alias.empty() ? declaration.body.source()
                                                         : declaration.alias.source());
    if (declaration.kind == declaration_kind::type) value.alias = declaration.alias.source();
    if (declaration.kind == declaration_kind::using_declaration) {
        value.name = detail::simple_name(declaration.using_name);
        value.target = declaration.using_name;
    }
    if (declaration.kind == declaration_kind::namespace_node && !declaration.alias.empty()) {
        value.target = declaration.alias.source();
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
        if (const auto* existing = model_.find_in(scope, none, declaration.name);
            existing != nullptr && existing->kind == entry_kind::namespace_node &&
            existing->inner != none) {
            value.inner = existing->inner;
            model_.scopes_[value.inner].spans.push_back(declaration.span);
            if (!model_.scopes_[value.inner].generated) add_region(scope, declaration.span, value.inner);
        }
        else {
            value.inner = add_scope(scope_kind::namespace_scope, scope, ordinal,
                                    {declaration.span}, generated);
            // As in Cpp1, an anonymous namespace is nominated where it is declared.
            if (declaration.name == "_") {
                model_.scopes_[scope].using_namespaces.push_back({ordinal, "_", value.inner});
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
        has_metafunction(declaration, metafunction_name::trait)) {
        model_.traits_.emplace_back(index, &declaration);
    }
    const auto inner = model_.entries_[index].inner;
    if (declaration.symbol != invalid_symbol) {
        model_.declaration_entries_.try_emplace(declaration.symbol, index);
        if (inner != none && declaration.kind != declaration_kind::function) {
            model_.declaration_scopes_.try_emplace(declaration.symbol, inner);
        }
    }
    if (inner == none || declaration.kind == declaration_kind::function ||
        declaration.kind == declaration_kind::object ||
        declaration.kind == declaration_kind::concept_declaration) {
        return;
    }
    if (model_.scopes_[inner].owner == none) model_.scopes_[inner].owner = index;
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

auto scope_model::builder::included_cpp1(const ir_declaration& declaration, std::size_t scope)
    -> const cpp1_model::declaration& {
    using kind = cpp1_model::declaration_kind;
    auto& result = model_.included_cpp1_.emplace_back();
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
    result.at_namespace_scope = model_.scopes_[scope].kind == scope_kind::namespace_scope;
    for (auto at = scope; at != none && model_.scopes_[at].owner != none; at = model_.scopes_[at].parent) {
        const auto& name = model_.entries_[model_.scopes_[at].owner].name;
        result.space = result.space.empty() ? name : name + "::" + result.space;
    }
    return result;
}

auto scope_model::builder::add_statements(const statement_list& statements, std::size_t scope,
                                 bool generated) -> void {
    for (const auto& value : statements) add_statement(*value, scope, generated);
}

auto scope_model::builder::add_statement(const statement& value, std::size_t scope, bool generated)
    -> void {
    const auto ordinal = add_item(scope, value.span);
    model_.statement_points_.try_emplace(&value, scope_point{scope, ordinal});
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
            model_.statement_entries_.try_emplace(&value, add_entry(std::move(local)));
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
                model_.binding_entries_.try_emplace(&binding, add_entry(std::move(local)));
            }
        }
        else if constexpr (std::is_same_v<form_type, statement::using_form>) {
            if (form.name.ends_with(wildcard_suffix)) {
                model_.scopes_[scope].using_namespaces.push_back(
                    {ordinal, std::string{without_suffix(form.name, wildcard_suffix)}});
                return;
            }
            auto local = entry{};
            local.name = detail::simple_name(form.name);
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
                    model_.statement_points_.try_emplace(&parameter,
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
            if (form.range_parameter) model_.range_loops_.try_emplace(&*form.range_parameter, &value);
            const auto body = form.bindings.empty()
                ? add_nested(form.body, scope, ordinal,
                             form.range_parameter ? &*form.range_parameter : nullptr, generated)
                : add_bound(value, form.bindings, form.body, scope, ordinal, generated);
            // A do statement's condition follows its body, outside it.
            if (body != none && value.kind == statement_kind::do_statement) {
                model_.scopes_[body].spans.front().end = value.span.end;
            }
        }
    }, value.form);
}

auto scope_model::builder::add_bound(const statement& value,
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
        model_.binding_entries_.try_emplace(&binding, add_entry(std::move(local)));
    }
    const auto body_begin = body.empty() ? bindings.back().span.end : body.front()->span.begin;
    return add_nested(body, bound, add_item(bound, {body_begin, body_begin}), nullptr, generated);
}

auto scope_model::builder::add_nested(const statement_list& statements, std::size_t parent,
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

}
