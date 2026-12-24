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

constexpr auto none = scope_point::none;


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
            const auto tokens = expression_tokens(argument.text);
            return std::ranges::any_of(tokens, [&](const expression_token& value) {
                const auto at = &value - tokens.data();
                return value.kind == expression_token_kind::identifier &&
                    !value.text.starts_with("::") &&
                    (at == 0 || (tokens[at - 1].text != "." && tokens[at - 1].text != "..")) &&
                    dependent_name(detail::first_name(value.text));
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
        const auto tokens = expression_tokens(entry->alias);
        const auto point = entry->point();
        return std::ranges::any_of(tokens, [&](const auto& value) {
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
