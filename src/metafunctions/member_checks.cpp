#include "member_checks.hpp"

#include "../cpp1_text.hpp"
#include "../cpp1_type_renderer.hpp"
#include "../diagnostic_codes.hpp"
#include "../metafunction_names.hpp"
#include "special_members.hpp"
#include "type_lookup.hpp"

#include <algorithm>
#include <cctype>
#include <set>
#include <utility>

namespace cppfrontier::reflection_detail {

namespace {

// The Cpp1 type of `parameter` of a function of `type`, whose enclosing
// declaration is `parent`, through the aliases of this translation unit,
// without a top-level `const` of one passed by value, which does not change
// a signature. An `in` parameter of a fundamental, pointer or function type
// is passed by value, and of a type declared here, a class, by `const`
// reference; of any other type it is `cpp2::impl::in<T>`, which is either.
auto cpp1_parameter_type(const ir_program& program, const alias_names& aliases,
                         const ir_declaration& type, const ir_declaration* parent,
                         const parameter& parameter) -> std::string {
    auto constant = false;
    const auto unqualify = [&](type_id named) {
        if (named.kind != type_kind::constant || named.children.empty()) return named;
        constant = true;
        return named.children.front();
    };
    const auto value = unqualify(without_aliases(program, aliases, type,
                                                 unqualify(parameter.type)));
    const auto unqualified = render_cpp1_type(value, nullptr);
    const auto qualified = constant ? unqualified + " const" : unqualified;
    const auto suffix = parameter.is_variadic ? "..." : "";
    switch (parameter.passing) {
    case passing_style::in:
        if (value.kind == type_kind::fundamental || value.kind == type_kind::pointer ||
            value.kind == type_kind::function) {
            return unqualified + suffix;
        }
        if (const auto* found = value.kind == type_kind::name
                ? find_type_declaration(program, type, parent, value) : nullptr;
            found != nullptr && found->alias.empty()) {
            return unqualified + " const&" + suffix;
        }
        return "cpp2::impl::in<" + unqualified + ">" + suffix;
    case passing_style::copy: return unqualified + suffix;
    case passing_style::in_ref: return unqualified + " const&" + suffix;
    case passing_style::inout: return qualified + "&" + suffix;
    case passing_style::move: return qualified + "&&" + suffix;
    case passing_style::out: return "cpp2::impl::out<" + qualified + ">" + suffix;
    case passing_style::forward: return "forward " + qualified + suffix;
    }
    return qualified + suffix;
}

}

auto check_generated_names(const ir_declaration& type,
                           const std::map<std::string, std::string, std::less<>>& generated_by,
                           std::vector<diagnostic>& diagnostics) -> void {
    const auto clash = [&](const ir_declaration& a, const ir_declaration& b) {
        if (!a.is_generated && !b.is_generated) return false;
        return a.kind != declaration_kind::function || b.kind != declaration_kind::function ||
            (a.name.starts_with('_') && (!a.is_generated || !b.is_generated));
    };
    const auto reserved = [&](source_span span, const std::string& name,
                              const std::string& metafunction) {
        diagnostics.push_back({
            metafunction_reserved_name_code, diagnostic_severity::error, span,
            "in a '@" + metafunction + "' type, the name '" + name + "' is reserved for use "
            "by the '@" + metafunction + "' implementation"});
    };
    for (const auto& [name, metafunction] : generated_by) {
        // The type's constructors overload; another generated member, as a
        // `@union` accessor `set_a` of a type `set_a`, clashes with the type.
        if (name == type.name) {
            if (std::any_of(type.members.begin(), type.members.end(), [&](const auto& member) {
                    return member.name == name && member.is_generated &&
                        (member.kind != declaration_kind::function ||
                         member.parameters.empty() ||
                         !is_this_parameter(member.parameters.front()) ||
                         member.parameters.front().passing != passing_style::out);
                })) {
                reserved(type.span, name, metafunction);
            }
            continue;
        }
        auto named = std::vector<const ir_declaration*>{};
        for (const auto& member : type.members) {
            if (member.name == name) named.push_back(&member);
        }
        // A member the user wrote, or one generated from it where it is written.
        const auto written = [&](const ir_declaration& member) {
            return !member.is_generated || member.span.begin.line != type.span.begin.line ||
                member.span.begin.column != type.span.begin.column;
        };
        const ir_declaration* user = nullptr;
        auto found = false;
        for (std::size_t i = 0; i < named.size(); ++i) {
            for (std::size_t j = i + 1; j < named.size(); ++j) {
                // Two written members are a redeclaration, left to Cpp1.
                if (!clash(*named[i], *named[j]) ||
                    (written(*named[i]) && written(*named[j]))) {
                    continue;
                }
                found = true;
                if (user == nullptr && written(*named[i])) user = named[i];
                if (user == nullptr && written(*named[j])) user = named[j];
            }
        }
        if (found) reserved(user != nullptr ? user->span : type.span, name, metafunction);
    }
}

auto check_virtual_overloads(const ir_program& program, const alias_names& aliases,
                             const ir_declaration& type, const ir_declaration* parent,
                             std::vector<diagnostic>& diagnostics)
    -> void {
    // The names and parameter types of the functions before, with whether virtual.
    auto seen = std::set<std::pair<std::string, bool>>{};
    for (const auto& function : type.members) {
        const auto* self = receiver(function);
        if (function.kind != declaration_kind::function || self == nullptr ||
            function.special_member != ir_declaration::special_member_kind::none ||
            !function.template_parameters.empty()) {
            continue;
        }
        const auto is_virtual = self->this_specifier != virtual_specifier::none;
        auto key = function.name;
        for (const auto& parameter : function.parameters) {
            if (&parameter != self) {
                key += "\n" + cpp1_parameter_type(program, aliases, type, parent, parameter);
            }
        }
        seen.emplace(key, is_virtual);
        if (!seen.contains({key, !is_virtual})) continue;
        diagnostics.push_back({"virtual-this-overload", diagnostic_severity::error,
            self->name_span,
            "'" + function.name + "' has the parameters of " +
                (is_virtual ? "a function" : "a virtual function") + " '" + function.name +
                "' declared before it, and a virtual function cannot be overloaded on its "
                "'this' passing - rename one"});
    }
}

auto check_overrides(const ir_program& program, const alias_names& aliases,
                     const ir_declaration& type, const ir_declaration* parent,
                     std::vector<diagnostic>& diagnostics) -> void {
    const auto candidate = [](const ir_declaration& function) {
        const auto* self = receiver(function);
        return !function.is_generated && self != nullptr &&
            (self->this_specifier == virtual_specifier::none ||
             self->this_specifier == virtual_specifier::virtual_function) &&
            function.special_member == ir_declaration::special_member_kind::none &&
            function.template_parameters.empty();
    };
    if (std::ranges::none_of(type.members, candidate) ||
        std::ranges::none_of(type.members, is_base_member)) {
        return;
    }
    // Each base with its enclosing declaration.
    auto bases = std::vector<std::pair<const ir_declaration*, const ir_declaration*>>{};
    const auto add_bases = [&](const ir_declaration& derived, const ir_declaration* scope) {
        for (const auto& member : derived.members) {
            if (!is_base_member(member)) continue;
            const auto* base = find_type_declaration(program, derived, scope, member.type);
            if (base != nullptr && base != &type &&
                std::ranges::find(bases, base, &decltype(bases)::value_type::first) ==
                    bases.end()) {
                const auto path = declaration_path(program.declarations, *base);
                bases.emplace_back(base, path.size() > 1 ? path[path.size() - 2] : nullptr);
            }
        }
    };
    add_bases(type, parent);
    for (std::size_t index = 0; index < bases.size(); ++index) {
        add_bases(*bases[index].first, bases[index].second);
    }
    // The template parameters of a declaration and of those enclosing it,
    // which may stand for different types in the derived type and a base.
    auto template_names = std::set<std::string, std::less<>>{};
    const auto add_template_names = [&](const ir_declaration& declaration) {
        for (const auto* enclosing : declaration_path(program.declarations, declaration)) {
            for (const auto& parameter : enclosing->template_parameters) {
                template_names.insert(parameter.name);
            }
        }
    };
    add_template_names(type);
    for (const auto& [base, base_parent] : bases) add_template_names(*base);
    // Whether `named`, written alike in `type` and in `base`, names one type
    // from both: every name in it is the same declaration from each, or none
    // in this translation unit, and no name is a template parameter.
    const auto same_type = [&](const auto& self, const type_id& named,
                               const ir_declaration& base,
                               const ir_declaration* base_parent) -> bool {
        switch (named.kind) {
        case type_kind::fundamental:
            return true;
        case type_kind::pointer:
        case type_kind::constant:
        case type_kind::reference:
        case type_kind::pack:
        case type_kind::function:
            return std::ranges::all_of(named.children, [&](const type_id& child) {
                return self(self, child, base, base_parent);
            });
        case type_kind::name:
            if (named.components.empty() ||
                (!named.is_global &&
                 template_names.contains(named.components.front().identifier))) {
                return false;
            }
            for (const auto& component : named.components) {
                for (const auto& argument : component.arguments) {
                    if (!self(self, argument, base, base_parent)) return false;
                }
            }
            return find_type_declaration(program, type, parent, named) ==
                find_type_declaration(program, base, base_parent, named);
        case type_kind::decltype_of:
        case type_kind::expression: {
            // Each name `a::b` in it, but a member after `.`, as a name type.
            const auto& text = named.text;
            for (auto at = std::size_t{0}; at < text.size();) {
                if (!std::isalpha(static_cast<unsigned char>(text[at])) && text[at] != '_') {
                    const auto start = at;
                    ++at;
                    if (std::isdigit(static_cast<unsigned char>(text[start]))) {
                        while (at < text.size() && detail::is_identifier_continue(text[at])) ++at;
                    }
                    continue;
                }
                const auto member = at > 0 && text[at - 1] == '.';
                auto name = type_id{};
                name.kind = type_kind::name;
                while (true) {
                    const auto start = at;
                    while (at < text.size() && detail::is_identifier_continue(text[at])) ++at;
                    name.components.push_back({text.substr(start, at - start), {}});
                    if (text.compare(at, 2, "::") != 0 || at + 2 >= text.size() ||
                        !(std::isalpha(static_cast<unsigned char>(text[at + 2])) ||
                          text[at + 2] == '_')) {
                        break;
                    }
                    at += 2;
                }
                if (!member && !self(self, name, base, base_parent)) return false;
            }
            return true;
        }
        default:
            return false;
        }
    };
    const auto same_parameters = [&](const ir_declaration& function, const ir_declaration& other,
                                     const ir_declaration& base,
                                     const ir_declaration* base_parent) {
        return std::ranges::equal(function.parameters, other.parameters,
            [&](const parameter& a, const parameter& b) {
                if ((a.name == "this") != (b.name == "this")) return false;
                if (a.name == "this") return a.passing == b.passing;
                return a.type.text == b.type.text &&
                    same_type(same_type, a.type, base, base_parent) &&
                    cpp1_parameter_type(program, aliases, type, parent, a) ==
                        cpp1_parameter_type(program, aliases, base, base_parent, b);
            });
    };
    for (const auto& function : type.members) {
        if (!candidate(function)) continue;
        const auto* self = receiver(function);
        for (const auto& [base, base_parent] : bases) {
            const auto overridden = std::ranges::find_if(base->members, [&](const auto& other) {
                const auto* other_self = receiver(other);
                return other.kind == declaration_kind::function && other.name == function.name &&
                    other_self != nullptr &&
                    (other_self->this_specifier != virtual_specifier::none ||
                     (has_metafunction(*base, metafunction_name::interface) && other.special_member ==
                          ir_declaration::special_member_kind::none)) &&
                    same_parameters(function, other, *base, base_parent);
            });
            if (overridden == base->members.end()) continue;
            diagnostics.push_back({"missing-override", diagnostic_severity::error, self->name_span,
                receiver(*overridden)->this_specifier == virtual_specifier::final_function
                    ? "'" + function.name + "' has the parameters of a final function of the "
                      "base '" + base->name + "', which cannot be overridden - rename it"
                    : "'" + function.name + "' overrides a virtual function of the base '" +
                          base->name + "' - write '" +
                          (self->passing == passing_style::inout ? "override inout this"
                           : self->passing == passing_style::move ? "override move this"
                                                                  : "override this") +
                          "' to say so"});
            break;
        }
    }
}

}
