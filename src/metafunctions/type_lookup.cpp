#include "type_lookup.hpp"

#include "../chain.hpp"
#include "../cpp1_text.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>

namespace cppfrontier::reflection_detail {

namespace {

auto find_type_declaration(const ir_program& program, const ir_declaration& type_scope,
                           const ir_declaration* parent, const type_id& type, bool keep_alias,
                           chain<const ir_declaration*>& followed) -> const ir_declaration*;

// Whether `value` spells `type` itself: `C` or, in a template, `C` with its
// own parameters.
auto spells_own_type(const ir_declaration& type, const type_id& value) -> bool {
    const auto& components = value.components;
    if (value.kind != type_kind::name || value.is_global || components.size() != 1 ||
        components[0].identifier != type.name) {
        return false;
    }
    const auto& arguments = components[0].arguments;
    const auto& parameters = type.template_parameters;
    if (!components[0].has_arguments) return true;
    if (arguments.size() != parameters.size()) return false;
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        if (arguments[index].text !=
            parameters[index].name + (parameters[index].is_variadic ? "..." : "")) {
            return false;
        }
    }
    return true;
}

// As the public `find_type_declaration`; `followed`: the aliases and using-declarations being followed; one that
// leads back to itself names no type.
auto find_type_declaration(const ir_program& program, const ir_declaration& type_scope,
                           const ir_declaration* parent, const type_id& type, bool keep_alias,
                           chain<const ir_declaration*>& followed) -> const ir_declaration* {
    if (type.kind != type_kind::name || type.components.empty()) return nullptr;
    // A type, or every declaration of a namespace, since a namespace may be reopened.
    using scope = std::vector<const ir_declaration*>;
    // Every namespace declaration with its qualified name, as "::a::b".
    auto namespaces = std::vector<std::pair<std::string, const ir_declaration*>>{};
    const auto collect = [&](const auto& self, const std::vector<ir_declaration>& declarations,
                             const std::string& prefix) -> void {
        for (const auto& declaration : declarations) {
            if (declaration.kind != declaration_kind::namespace_node) continue;
            auto name = prefix + "::" + declaration.name;
            namespaces.emplace_back(name, &declaration);
            self(self, declaration.members, name);
        }
    };
    // The file's own namespaces and its included headers'.
    const auto collect_all = [&] {
        collect(collect, program.declarations, "");
        collect(collect, program.included, "");
    };
    const auto qualified_name_of = [&](const ir_declaration& declaration) -> std::string {
        if (namespaces.empty()) collect_all();
        const auto own = std::find_if(namespaces.begin(), namespaces.end(),
            [&](const auto& entry) { return entry.second == &declaration; });
        return own == namespaces.end() ? std::string{} : own->first;
    };
    const auto declarations_named = [&](const std::string& name) {
        auto result = scope{};
        for (const auto& [qualified, declaration] : namespaces) {
            if (!name.empty() && qualified == name) result.push_back(declaration);
        }
        return result;
    };
    // The qualified name of the namespace that `value` names as read in the
    // namespace `prefix`: its first component found there, then in each
    // enclosing namespace outward, and each namespace alias on the way
    // followed. Empty when not found, or when the aliases lead back to one
    // being followed.
    auto aliases_followed = chain<const ir_declaration*>{};
    const auto namespace_named = [&](const auto& self, std::string_view value, std::string prefix)
        -> std::string {
        if (namespaces.empty()) collect_all();
        // `name` itself, or what it names when it is an alias.
        const auto canonical = [&](const std::string& name) -> std::optional<std::string> {
            for (const auto& [qualified, declaration] : namespaces) {
                if (qualified != name) continue;
                if (declaration->alias.empty()) return name;
                const auto step = chain<const ir_declaration*>::step{aliases_followed, declaration};
                if (!step.entered()) return std::string{};
                return self(self, declaration->alias.source(),
                            name.substr(0, name.size() - declaration->name.size() - 2));
            }
            return std::nullopt;
        };
        auto components = std::vector<std::string>{};
        for (auto rest = value;;) {
            const auto separator = rest.find("::");
            components.emplace_back(rest.substr(0, separator));
            if (separator == std::string_view::npos) break;
            rest.remove_prefix(separator + 2);
        }
        auto found = std::optional<std::string>{};
        if (components.front().empty()) {
            if (components.size() < 2) return {};
            found = canonical("::" + components[1]);
            components.erase(components.begin());
        } else {
            while (!(found = canonical(prefix + "::" + components.front())) && !prefix.empty()) {
                prefix.resize(prefix.rfind("::"));
            }
        }
        for (auto position = std::size_t{1}; found && !found->empty() &&
             position < components.size(); ++position) {
            found = canonical(*found + "::" + components[position]);
        }
        return found.value_or("");
    };
    const auto declares = [](const ir_declaration& candidate, std::string_view name) {
        return candidate.kind == declaration_kind::using_declaration
            ? detail::simple_name(candidate.using_name) == name && !inherits_constructors(candidate)
            : candidate.name == name;
    };
    // `name` as declared in the members of the namespace `prefix` (or of a
    // type), or else as a using-directive among them brings it from the
    // namespace it names, unless the directives lead back to a namespace
    // being searched.
    auto nominated_followed = chain<std::string>{};
    const auto find_among = [&](const auto& self,
        const std::vector<std::pair<const std::vector<ir_declaration>*, std::string>>& blocks,
        std::string_view name) -> scope {
        auto result = scope{};
        for (const auto& [members, prefix] : blocks) {
            for (const auto& candidate : *members) {
                if (!declares(candidate, name)) continue;
                if (candidate.kind == declaration_kind::type ||
                    candidate.kind == declaration_kind::using_declaration) {
                    return {&candidate};
                }
                if (candidate.kind == declaration_kind::namespace_node) result.push_back(&candidate);
            }
        }
        if (!result.empty()) return result;
        // An anonymous namespace among them, in every block, is nominated.
        auto anonymous = std::vector<std::pair<const std::vector<ir_declaration>*, std::string>>{};
        for (const auto& [members, prefix] : blocks) {
            for (const auto& candidate : *members) {
                if (candidate.kind == declaration_kind::namespace_node && candidate.name == "_" &&
                    candidate.alias.empty()) {
                    anonymous.emplace_back(&candidate.members, prefix + "::_");
                }
            }
        }
        if (!anonymous.empty()) {
            result = self(self, anonymous, name);
            if (!result.empty()) return result;
        }
        for (const auto& [members, prefix] : blocks) {
            for (const auto& candidate : *members) {
                if (candidate.kind != declaration_kind::using_declaration ||
                    !candidate.using_name.ends_with("::_")) {
                    continue;
                }
                const auto nominated = namespace_named(namespace_named,
                    std::string_view{candidate.using_name}.substr(0, candidate.using_name.size() - 3),
                    prefix);
                const auto step = chain<std::string>::step{nominated_followed, nominated};
                if (!step.entered()) continue;
                auto inner = std::vector<std::pair<const std::vector<ir_declaration>*, std::string>>{};
                for (const auto* declaration : declarations_named(nominated)) {
                    inner.emplace_back(&declaration->members, nominated);
                }
                result = self(self, inner, name);
                if (!result.empty()) return result;
            }
        }
        return result;
    };
    const auto find_in = [&](const scope& within, std::string_view name) -> scope {
        auto blocks = std::vector<std::pair<const std::vector<ir_declaration>*, std::string>>{};
        for (const auto* declaration : within) {
            blocks.emplace_back(&declaration->members,
                declaration->kind == declaration_kind::namespace_node ? qualified_name_of(*declaration)
                                                                      : std::string{});
        }
        return find_among(find_among, blocks, name);
    };
    // The scopes enclosing `parent`, outermost first, and `parent`'s.
    auto path = std::vector<const ir_declaration*>{};
    const auto find_path = [&](const auto& self, const std::vector<ir_declaration>& declarations)
        -> bool {
        for (const auto& candidate : declarations) {
            path.push_back(&candidate);
            if (&candidate == parent || self(self, candidate.members)) return true;
            path.pop_back();
        }
        return false;
    };
    if (parent != nullptr && !find_path(find_path, program.declarations) &&
        !find_path(find_path, program.included)) {
        path = {parent};
    }
    const auto at_file_scope = [&](std::string_view name) {
        return find_among(find_among,
            {{&program.declarations, std::string{}}, {&program.included, std::string{}}}, name);
    };
    auto enclosing = std::vector<scope>{};
    for (const auto* step : path) {
        auto within = step->kind != declaration_kind::namespace_node ? scope{step}
            : enclosing.empty() ? at_file_scope(step->name) : find_in(enclosing.back(), step->name);
        enclosing.push_back(within.empty() ? scope{step} : std::move(within));
    }
    // The type that an alias's value or a using-declaration's target names,
    // seen from where it is declared.
    const auto named = [&](const ir_declaration& value) -> const ir_declaration* {
        const auto step = chain<const ir_declaration*>::step{followed, &value};
        if (!step.entered()) return nullptr;
        const auto value_path = declaration_path(program, value);
        const auto* value_parent = value_path.size() < 2 ? nullptr : value_path[value_path.size() - 2];
        return find_type_declaration(program,
            value_parent != nullptr && value_parent->kind == declaration_kind::type ? *value_parent
                                                                                    : value,
            value_parent,
            parse_type(value.kind == declaration_kind::using_declaration ? value.using_name
                                                                         : value.alias.source()),
            keep_alias && value.kind == declaration_kind::using_declaration, followed);
    };
    const auto through_using = [&](scope value) {
        if (value.size() != 1) return value;
        if (value.front()->kind == declaration_kind::namespace_node &&
            !value.front()->alias.empty()) {
            const auto* alias = value.front();
            const auto name = qualified_name_of(*alias);
            return declarations_named(namespace_named(namespace_named, alias->alias.source(),
                name.substr(0, name.size() - std::min(name.size(), alias->name.size() + 2))));
        }
        if (value.front()->kind != declaration_kind::using_declaration) return value;
        const auto* target = named(*value.front());
        return target != nullptr ? scope{target} : scope{};
    };
    const auto& first = type.components.front().identifier;
    auto found = type.is_global ? scope{} : find_in({&type_scope}, first);
    for (auto within = enclosing.rbegin(); found.empty() && !type.is_global &&
         within != enclosing.rend(); ++within) {
        found = find_in(*within, first);
    }
    if (found.empty()) found = at_file_scope(first);
    found = through_using(std::move(found));
    for (auto position = std::size_t{1}; !found.empty() && position < type.components.size();
         ++position) {
        found = through_using(find_in(found, type.components[position].identifier));
    }
    if (found.size() != 1 || found.front()->kind != declaration_kind::type) return nullptr;
    const auto& alias = *found.front();
    return alias.alias.empty() || keep_alias ? &alias : named(alias);
}

}

auto inherits_constructors(const ir_declaration& declaration) -> bool {
    if (declaration.kind != declaration_kind::using_declaration ||
        declaration.scope != declaration_scope::type_scope) {
        return false;
    }
    const auto constructor = detail::simple_name(declaration.using_name);
    if (constructor == "operator=") return true;
    auto base = detail::qualifier_name(declaration.using_name);
    if (base.ends_with('>')) base = base.substr(0, base.find('<'));
    return !base.empty() && detail::simple_name(base) == constructor;
}

auto names_own_type(const ir_program& program, const ir_declaration& type,
                    const ir_declaration* parent, const type_id& value) -> bool {
    if (spells_own_type(type, value)) return true;
    if (value.kind != type_kind::name || value.components.empty()) return false;
    if (!value.is_global && value.components.size() == 1 &&
        !value.components.front().has_arguments &&
        std::ranges::any_of(type.members, [&](const ir_declaration& other) {
            return other.kind == declaration_kind::type && !other.alias.empty() &&
                other.name == value.components.front().identifier &&
                spells_own_type(type, parse_type(other.alias.source()));
        })) {
        return true;
    }
    auto last = value;
    last.is_global = false;
    last.components = {value.components.back()};
    return (type.template_parameters.empty() || spells_own_type(type, last)) &&
        find_type_declaration(program, type, parent, value) == &type;
}

auto unassignable_kind(const type_id& type) -> std::string_view {
    if (type.kind == type_kind::constant) return "const";
    const auto names_reference = type.kind == type_kind::name && !type.components.empty() &&
        (type.components.back().identifier == "cpp1_ref" ||
         type.components.back().identifier == "cpp1_rvalue_ref");
    return type.kind == type_kind::reference || names_reference ? "a reference" : "";
}

auto without_aliases(const ir_program& program, const alias_names& aliases,
                     const ir_declaration& type, type_id named) -> type_id {
    const auto* scope = &type;
    auto path = std::vector<const ir_declaration*>{};
    auto followed = chain<const ir_declaration*>{};
    while (true) {
        if (!unassignable_kind(named).empty() || named.kind != type_kind::name ||
            named.components.empty() || !aliases.contains(named.components.back().identifier)) {
            break;
        }
        if (path.empty()) path = declaration_path(program, *scope);
        const auto* parent = path.size() < 2 ? nullptr : path[path.size() - 2];
        const auto* alias = find_type_declaration(program, *scope, parent, named, true);
        if (alias == nullptr || alias->alias.empty() || !followed.add(alias)) break;
        named = parse_type(alias->alias.source());
        path = declaration_path(program, *alias);
        scope = path.size() >= 2 && path[path.size() - 2]->kind == declaration_kind::type
            ? path[path.size() - 2] : alias;
        if (scope != alias) path.pop_back();
    }
    return named;
}

auto unassignable_kind(const ir_program& program, const alias_names& aliases,
                       const ir_declaration& type, const ir_declaration& member)
    -> std::string_view {
    return unassignable_kind(without_aliases(program, aliases, type, member.type));
}

auto find_type_declaration(const ir_program& program, const ir_declaration& type_scope,
                           const ir_declaration* parent, const type_id& type, bool keep_alias)
    -> const ir_declaration* {
    auto followed = chain<const ir_declaration*>{};
    return find_type_declaration(program, type_scope, parent, type, keep_alias, followed);
}

auto declaration_path(const std::vector<ir_declaration>& declarations,
                      const ir_declaration& target) -> std::vector<const ir_declaration*> {
    for (const auto& declaration : declarations) {
        if (&declaration == &target) return {&declaration};
        auto path = declaration_path(declaration.members, target);
        if (!path.empty()) {
            path.insert(path.begin(), &declaration);
            return path;
        }
    }
    return {};
}

auto declaration_path(const ir_program& program, const ir_declaration& target)
    -> std::vector<const ir_declaration*> {
    auto path = declaration_path(program.declarations, target);
    return path.empty() ? declaration_path(program.included, target) : path;
}

}
