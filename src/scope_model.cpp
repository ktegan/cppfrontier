#include "scope_model.hpp"

#include <cppfrontier/expression.hpp>

#include <algorithm>
#include <iterator>
#include <unordered_set>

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

constexpr auto none = scope_point::none;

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
    // Enclosing expressions first, so a nested one is placed inside its parent.
    std::stable_sort(function_expressions.begin(), function_expressions.end(),
        [](const ir_declaration* left, const ir_declaration* right) {
            if (before(left->span.begin, right->span.begin)) return true;
            if (before(right->span.begin, left->span.begin)) return false;
            return before(right->span.end, left->span.end);
        });
    for (const auto* declaration : function_expressions) {
        auto point = at(declaration->span.begin);
        if (!point.valid()) point = {0, none};
        static_cast<void>(add_function_scope(*declaration, scope_kind::function_expression,
                                             point.scope, point.ordinal, false));
    }
    parameter_symbols_.clear();
    // A Cpp1 using-directive applies to the whole file; one that names no
    // namespace declared here nominates Cpp1 code's names.
    for (const auto& target : program.cpp1_using_directives) {
        scopes_[0].using_namespaces.push_back({0, target, none});
    }
    // Each using-directive names the namespace its target finds where it
    // appears, through the directives resolved before it.
    for (auto changed = true; changed;) {
        changed = false;
        for (auto scope = std::size_t{0}; scope < scopes_.size(); ++scope) {
            for (auto& directive : scopes_[scope].using_namespaces) {
                if (directive.named != none) continue;
                const auto* named =
                    qualified(directive.target, {scope, directive.ordinal}, 0, finds::name_space);
                if (named != nullptr) named = resolve(*named);
                if (named == nullptr || named->inner == none) continue;
                directive.named = named->inner;
                changed = true;
            }
        }
    }
    // A template parameter whose kind names a concept, `T: C`, is a type.
    for (auto& value : entries_) {
        if (value.kind != entry_kind::template_parameter || value.type.kind != type_kind::name) {
            continue;
        }
        const auto* found = lookup(value.type.text, {value.scope, value.ordinal});
        if (found != nullptr) found = resolve(*found);
        if (found == nullptr || found->kind != entry_kind::concept_declaration) continue;
        value.type = {};
        value.is_constant = false;
    }
    unseen_bases_.assign(scopes_.size(), false);
    for (auto scope = std::size_t{0}; scope < scopes_.size(); ++scope) {
        if (scopes_[scope].kind == scope_kind::type && scopes_[scope].owner != none) {
            unseen_bases_[scope] = has_unseen_base(scope);
        }
    }
}

auto scope_model::add_scope(scope_kind kind, std::size_t parent, std::size_t anchor,
                            std::vector<source_span> spans, bool generated) -> std::size_t {
    const auto index = scopes_.size();
    scopes_.push_back({kind, parent, anchor, std::move(spans), {}, {}, {}, generated, none});
    if (parent == none) return index;
    scopes_[parent].children.push_back(index);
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
        scopes_[value.scope].names[value.name].push_back(index);
        if (scopes_[value.scope].kind == scope_kind::type) member_names_.insert(value.name);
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

auto scope_model::add_function_scope(const ir_declaration& declaration, scope_kind kind,
                                     std::size_t parent, std::size_t anchor, bool generated)
    -> std::size_t {
    const auto scope = add_scope(kind, parent, anchor, {declaration.span}, generated);
    const auto signature = add_item(scope, declaration.span);
    for (const auto& parameter : declaration.template_parameters) {
        auto value = entry{};
        value.name = parameter.name;
        value.kind = entry_kind::template_parameter;
        value.type = parameter.type;
        value.is_constant = !parameter.type.empty();
        value.span = declaration.span;
        value.symbol = template_parameter_symbol(parameter, declaration.symbol);
        value.scope = scope;
        value.ordinal = signature;
        static_cast<void>(add_entry(std::move(value)));
    }
    for (const auto& parameter : declaration.parameters) {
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
    const auto ordinal = add_item(scope, declaration.span);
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
    value.has_this = declaration.kind == declaration_kind::function &&
        receiver(declaration) != nullptr;
    value.is_static_or_alias = !declaration.alias.empty();
    value.is_constant = declaration.kind == declaration_kind::object && !declaration.alias.empty();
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
    const auto index = add_entry(std::move(value));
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
        template_value.span = declaration.span;
        template_value.symbol = template_parameter_symbol(parameter, declaration.symbol);
        template_value.scope = inner;
        static_cast<void>(add_entry(std::move(template_value)));
    }
    for (const auto& member : declaration.members) add_declaration(member, inner, generated);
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
    for (const auto& binding : bindings) {
        auto local = entry{};
        local.name = binding.name;
        local.kind = entry_kind::object;
        local.symbol = binding.symbol;
        local.span = binding.span;
        local.scope = bound;
        local.ordinal = add_item(bound, binding.span);
        local.type = parse_type("auto");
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
                          finds kind, int depth) const -> const entry* {
    const auto& names = scopes_[scope].names;
    const auto found = names.find(name);
    if (found == names.end()) return nullptr;
    // As in Cpp1, only a namespace or a type is found before `::`, and only a
    // namespace as a using-directive's or namespace alias's.
    const auto eligible = [&](const entry& candidate) {
        if (kind == finds::any) return true;
        const auto* resolved = resolve(candidate, depth + 1);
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

auto scope_model::unqualified(std::string_view name, scope_point point, finds kind,
                              int depth, std::vector<const entry*>* set) const -> const entry* {
    // The namespaces that using-directives passed so far name. As in Cpp1, the
    // names of each are visible as if declared in the nearest enclosing
    // namespace that contains both the directive and the namespace it names,
    // so a local hides them.
    auto nominated = std::vector<std::size_t>{};
    auto seen = std::unordered_set<std::size_t>{};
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
        const auto* found = find_in(scope, ordinal, name, kind, depth);
        if (found == nullptr) found = find_in_bases(scope, name, kind, depth);
        if (found != nullptr) add(*found, found->scope);
        const auto is_namespace = scopes_[scope].kind == scope_kind::namespace_scope;
        if (found != nullptr && (set == nullptr || !is_namespace)) return found;
        for (const auto& directive : scopes_[scope].using_namespaces) {
            if ((!ordered(scope) || directive.ordinal <= ordinal) && directive.named != none) {
                // As in Cpp1, so are the namespaces that a nominated one nominates.
                if (!seen.insert(directive.named).second) continue;
                nominated.push_back(directive.named);
                for (auto index = nominated.size() - 1; index < nominated.size(); ++index) {
                    for (const auto& inner : scopes_[nominated[index]].using_namespaces) {
                        if (inner.named != none && seen.insert(inner.named).second) {
                            nominated.push_back(inner.named);
                        }
                    }
                }
            }
        }
        if (!is_namespace) continue;
        // The overload set also holds the names of the namespaces nominated here.
        for (const auto named : nominated) {
            if (!encloses(scope, named)) continue;
            const auto* member = find_in(named, none, name, kind, depth);
            if (member == nullptr) member = find_in_bases(named, name, kind, depth);
            if (member != nullptr) {
                if (found == nullptr) found = member;
                if (set == nullptr) return found;
                add(*member, member->scope);
            }
        }
        if (found != nullptr) return found;
        std::erase_if(nominated, [&](std::size_t named) { return encloses(scope, named); });
    }
    return nullptr;
}

auto scope_model::lookup_overloads(std::string_view name, scope_point point) const
    -> std::vector<const entry*> {
    auto result = std::vector<const entry*>{};
    if (!point.valid() || name.empty()) return result;
    if (name.find("::") == std::string_view::npos) {
        static_cast<void>(unqualified(name, point, finds::any, 0, &result));
    } else if (const auto* found = lookup(name, point)) {
        result = overloads(*found);
    }
    return result;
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
                            bool& dependent, int depth) const -> const entry* {
    // Whether the name `name` is, at `arguments_at`, a template parameter or a
    // member of a type template.
    const auto dependent_name = [&](std::string_view name) {
        const auto* found = unqualified(name, arguments_at, finds::any, depth + 1);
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
    for (auto step = 0; step < 8; ++step) {
        if (type->kind != type_kind::name || type->components.empty()) return nullptr;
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
        const auto* found = qualified(name, point, depth + 1);
        if (found != nullptr) found = resolve(*found, depth + 1);
        if (found == nullptr || found->kind != entry_kind::type) return nullptr;
        if (found->alias.empty()) return found->inner == none ? nullptr : found;
        alias = parse_type(found->alias);
        type = &alias;
        point = {found->scope, found->ordinal};
        arguments_at = in_type_template(found->scope) ? point : scope_point{};
    }
    return nullptr;
}

auto scope_model::find_in_bases(std::size_t scope, std::string_view name, finds kind,
                                int depth, bool* dependent_found) const -> const entry* {
    if (scopes_[scope].kind != scope_kind::type || scopes_[scope].owner == none || depth > 8 ||
        !member_names_.contains(name)) {
        return nullptr;
    }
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
            const auto* found = base_type(base, {owner.scope, owner.ordinal},
                in_type_template(searched_scope) ? scope_point{searched_scope, 0} : scope_point{},
                dependent, depth);
            if (found == nullptr || (dependent && kind != finds::any) ||
                !seen.insert(found->inner).second) {
                continue;
            }
            if (const auto* member = find_in(found->inner, none, name, kind, depth);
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

auto scope_model::find_member(std::size_t scope, std::string_view name, finds kind,
                              int depth) const -> const entry* {
    auto searched = std::vector<std::size_t>{scope};
    auto seen = std::vector<bool>(scopes_.size());
    seen[scope] = true;
    for (auto index = std::size_t{0}; index < searched.size(); ++index) {
        if (const auto* found = find_in(searched[index], none, name, kind, depth)) return found;
        if (const auto* found = find_in_bases(searched[index], name, kind, depth)) {
            return found;
        }
        if (scopes_[searched[index]].kind != scope_kind::namespace_scope) continue;
        for (const auto& directive : scopes_[searched[index]].using_namespaces) {
            if (directive.named != none && !seen[directive.named]) {
                seen[directive.named] = true;
                searched.push_back(directive.named);
            }
        }
    }
    return nullptr;
}

auto scope_model::qualified(std::string_view name, scope_point point, int depth,
                            finds kind) const -> const entry* {
    if (depth > 8) return nullptr;
    // The parts are read as the lookup reaches them.
    auto next = std::size_t{0};
    auto part = qualified_part(name, next);
    if (next == std::string_view::npos) return unqualified(part, point, kind, depth);
    auto scope = std::size_t{0};
    for (auto first = true; next != std::string_view::npos;
         first = false, part = qualified_part(name, next)) {
        if (first && part.empty()) continue;
        const auto* found = first ? unqualified(part, point, finds::qualifier, depth)
                                  : find_member(scope, part, finds::qualifier, depth);
        if (found != nullptr) found = resolve(*found, depth + 1);
        // An alias of a type, as `A` in `A::f`; of a specialization, the
        // template's members.
        if (found != nullptr && found->kind == entry_kind::type && !found->alias.empty()) {
            auto dependent = false;
            found = found->alias.find('<') == std::string::npos
                ? qualified(found->alias, {found->scope, found->ordinal}, depth + 1)
                : base_type(parse_type(found->alias), {found->scope, found->ordinal}, {},
                            dependent, depth + 1);
        }
        if (found == nullptr || found->inner == none ||
            found->kind == entry_kind::function) {
            return nullptr;
        }
        scope = found->inner;
    }
    return find_member(scope, part, kind, depth);
}

auto scope_model::resolve(const entry& value, int depth) const -> const entry* {
    if (value.target.empty() || depth > 8) return &value;
    const auto* found = qualified(value.target, {value.scope, value.ordinal}, depth + 1,
                                  value.kind == entry_kind::namespace_node ? finds::name_space
                                                                           : finds::any);
    if (found == nullptr || found == &value) return &value;
    return resolve(*found, depth + 1);
}

auto scope_model::resolve(const entry& value) const -> const entry* { return resolve(value, 0); }

auto scope_model::in_dependent_base(std::string_view name, scope_point point) const -> bool {
    for (auto scope = point.scope, ordinal = point.ordinal;
         point.valid() && scope != none && scopes_[scope].kind != scope_kind::namespace_scope;
         ordinal = scopes_[scope].anchor, scope = scopes_[scope].parent) {
        if (find_in(scope, ordinal, name, finds::any, 0) != nullptr) return false;
        auto dependent = false;
        if (find_in_bases(scope, name, finds::any, 0, &dependent) != nullptr) return dependent;
    }
    return false;
}

auto scope_model::has_unseen_base(std::size_t scope) const -> bool {
    auto searched = std::vector<std::size_t>{scope};
    for (auto index = std::size_t{0}; index < searched.size() && index < 16; ++index) {
        const auto& owner = entries_[scopes_[searched[index]].owner];
        const auto at = scope_point{searched[index], 0};
        for (const auto& base : owner.bases) {
            auto dependent = false;
            const auto* found = base_type(base, {owner.scope, owner.ordinal}, at, dependent, 0);
            if (dependent) continue;
            if (found != nullptr) {
                if (std::ranges::find(searched, found->inner) == searched.end()) {
                    searched.push_back(found->inner);
                }
                continue;
            }
            // A base named by a template parameter, or by a name of a type
            // template, is dependent.
            const auto* first = base.kind == type_kind::name && !base.is_global &&
                    !base.components.empty()
                ? unqualified(base.components.front().identifier, at, finds::any, 1) : nullptr;
            if (first == nullptr || (first->kind != entry_kind::template_parameter &&
                                     !in_type_template(first->scope))) {
                return true;
            }
        }
    }
    return false;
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
        if (find_in(scope, ordinal, name, finds::any, 0) != nullptr ||
            find_in_bases(scope, name, finds::any, 0) != nullptr) {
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
        const auto found = find_in(scope, ordinal, name, finds::any, 0) != nullptr ||
            find_in_bases(scope, name, finds::any, 0) != nullptr;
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

auto scope_model::lookup(std::string_view name, scope_point point) const -> const entry* {
    if (!point.valid() || name.empty()) return nullptr;
    return qualified(name, point, 0);
}

auto scope_model::lookup_namespace(std::string_view name, scope_point point) const
    -> const entry* {
    if (!point.valid() || name.empty()) return nullptr;
    return qualified(name, point, 0, finds::name_space);
}

auto scope_model::aliased(const entry& value) const -> const entry* {
    if (value.kind != entry_kind::type || value.alias.empty()) return &value;
    auto dependent = false;
    return base_type(parse_type(value.alias), {value.scope, value.ordinal}, {}, dependent, 0);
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
    // Each base with the point its names are found at.
    auto searched = std::vector<std::pair<const type_id*, scope_point>>{{&base, point}};
    for (auto index = std::size_t{0}; index < searched.size() && index < 16; ++index) {
        const auto& [type, at] = searched[index];
        auto dependent = false;
        const auto* found = base_type(*type, at, {}, dependent, 0);
        if (found == nullptr) continue;
        if (const auto* value = member(*found, name); value != nullptr) return value;
        for (const auto& next : found->bases) {
            searched.emplace_back(&next, scope_point{found->scope, found->ordinal});
        }
    }
    return nullptr;
}

auto scope_model::cpp1_specialized(const entry& found, const type_id& written,
                                   const std::set<std::string, std::less<>>& cpp1_words) const
    -> bool {
    const auto* type = aliased(found);
    return type != nullptr && type->is_template && cpp1_words.contains(type->name) &&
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

auto scope_model::enclosing_namespace(std::size_t scope) const -> std::size_t {
    while (scope != none && scopes_[scope].kind != scope_kind::namespace_scope) {
        scope = scopes_[scope].parent;
    }
    return scope;
}

auto scope_model::in_template(scope_point point) const -> bool {
    for (auto scope = point.scope; scope != none; scope = scopes_[scope].parent) {
        for (const auto& [name, found] : scopes_[scope].names) {
            for (const auto index : found) {
                const auto& value = entries_[index];
                if (value.kind == entry_kind::template_parameter ||
                    (value.kind == entry_kind::parameter && value.type.is_wildcard() &&
                     scopes_[scope].kind != scope_kind::block &&
                     value.name != "this" && value.name != "that")) {
                    return true;
                }
            }
        }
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

auto scope_model::no_member_takes(const entry& value, std::size_t count) const -> bool {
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
        // The first child scope containing `position`.
        auto next = none;
        const auto found = std::upper_bound(current.regions.begin(), current.regions.end(),
            position, [](const source_position& value, const auto& region) {
                return before(value, region.first.begin);
            });
        if (found != current.regions.begin() && contains(std::prev(found)->first, position)) {
            next = std::prev(found)->second;
        }
        for (const auto& [span, child] : current.overlapping_regions) {
            if (child < next && contains(span, position)) next = child;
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
        return {value.scope, value.ordinal};
    }
    return {};
}

auto scope_model::outside(symbol_id declaration) const -> scope_point {
    if (const auto found = declaration_entries_.find(declaration);
        found != declaration_entries_.end()) {
        const auto& value = entries_[found->second];
        return {value.scope, value.ordinal};
    }
    if (const auto found = declaration_scopes_.find(declaration);
        found != declaration_scopes_.end()) {
        const auto& scope = scopes_[found->second];
        return {scope.parent, scope.anchor};
    }
    return {};
}

auto unaliased(type_id type, const scope_model& scopes, scope_point point) -> type_id {
    for (auto depth = 0; depth < 8; ++depth) {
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
            entry->alias.empty()) {
            break;
        }
        point = {entry->scope, entry->ordinal};
        core = parse_type(entry->alias);
    }
    return type;
}

auto is_reference_type(const type_id& type, const scope_model& scopes, scope_point point,
                       int depth) -> bool {
    if (depth > 8) return false;
    if (type.kind == type_kind::reference) return true;
    if (type.kind == type_kind::constant) {
        return !type.children.empty() &&
            is_reference_type(type.children.front(), scopes, point, depth);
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
    return entry->kind == scope_model::entry_kind::type && !entry->alias.empty() &&
        is_reference_type(parse_type(entry->alias), scopes, {entry->scope, entry->ordinal},
                          depth + 1);
}

}
