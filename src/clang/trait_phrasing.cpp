#include "trait_phrasing.hpp"

#include "../diagnostic_codes.hpp"
#include "../trait_names.hpp"

#include <cppfrontier/type.hpp>

#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclTemplate.h>

#include <algorithm>
#include <regex>
#include <vector>

namespace cppfrontier::trait_phrasing {

namespace {

using namespace clang;

struct visible_trait final {
    std::string name;
    // `T, N` for a generic trait.
    std::string parameters;
    // The function takes no `this`.
    bool is_static = false;
};

// The traits of this program that have a function `name`, by the function
// templates `@trait` generates in `Trait_functions`.
auto traits_with(const ASTContext& context, const std::string& name) -> std::vector<visible_trait> {
    auto result = std::vector<visible_trait>{};
    const auto visit = [&](const auto& self, const DeclContext& scope) -> void {
        for (const auto* declaration : scope.noload_decls()) {
            const auto* space = dyn_cast<NamespaceDecl>(declaration);
            if (space == nullptr) continue;
            const auto qualified = space->getQualifiedNameAsString();
            const auto named = trait_names::trait_of_functions(qualified);
            if (!named) {
                self(self, *space);
                continue;
            }
            const auto trait = std::string{*named};
            const auto functions = space->noload_decls();
            const auto function = std::ranges::find_if(functions, [&](const Decl* member) {
                const auto* value = dyn_cast<FunctionTemplateDecl>(member);
                return value != nullptr && value->getNameAsString() == name;
            });
            const auto short_name = space->getName().drop_back(trait_names::functions_suffix.size());
            const auto declared = scope.lookup(&context.Idents.get(short_name));
            const auto found = std::ranges::find_if(declared, [](const NamedDecl* member) { return isa<ConceptDecl>(member); });
            if (function == functions.end() || found == declared.end() ||
                std::ranges::find(result, trait, &visible_trait::name) != result.end()) {
                continue;
            }
            auto parameters = std::string{};
            const auto* list = cast<ConceptDecl>(*found)->getTemplateParameters();
            for (auto index = 1u; index < list->size(); ++index) {
                parameters += (parameters.empty() ? "" : ", ") + list->getParam(index)->getNameAsString();
            }
            const auto taken = cast<FunctionTemplateDecl>(*function)->getTemplatedDecl()->parameters();
            result.push_back({trait, parameters, taken.empty() || taken.front()->getName() != StringRef{trait_names::object}});
        }
    };
    visit(visit, *context.getTranslationUnitDecl());
    return result;
}

// Whether several implementations of a trait match a type.
auto is_implemented_repeatedly(const clang_report_group& group) -> bool {
    return std::ranges::any_of(group.notes, [](const clang_report& note) {
        return note.message.find("call to '__cpp2_implements' is ambiguous") != std::string::npos;
    });
}

}

auto repeated_implementation(const clang_report_group& group, const std::string& text) -> std::optional<phrased> {
    static const auto implementation = std::regex{R"(^an implementation of ('.*' for '.*') must be )"};
    auto match = std::smatch{};
    if (!is_implemented_repeatedly(group) || !std::regex_search(text, match, implementation)) return std::nullopt;
    return phrased{.code = impl_repeated_code,
                   .message = "another implementation of " + match.str(1) + " is declared, and neither goes before the other"};
}

auto redefined_implementation(const clang_report_group& group) -> std::optional<phrased> {
    if (quoted(group.primary.message) != trait_names::implements) return std::nullopt;
    return phrased{.code = impl_repeated_code,
                   .message = "this implements a trait for a type a second time, with arguments that name the same types"};
}

auto recursive_implementation(const clang_report_group& group) -> std::optional<phrased> {
    static const auto trait = std::regex{R"((?:const (\S+)_archetype|'([^'<]+)_implemented<).* depends on itself)"};
    auto match = std::smatch{};
    if (!std::regex_search(group.primary.message, match, trait)) return std::nullopt;
    return phrased{.code = "impl-recursive",
                   .message = "whether a type implements the trait '" + match.str(match[1].matched ? 1 : 2) +
                       "' depends on itself: an implementation for each type that implements a trait needs that one"};
}

auto unimplemented(const clang_report_group& group, const std::string& note) -> std::optional<std::string> {
    static const auto plain = std::regex{R"(('[^']*') does not satisfy '(?:::)?(.*)_implemented')"};
    static const auto generic = std::regex{R"('(?:::)?(.*)_implemented<(.*)>' evaluated to false)"};
    const auto described = [&](const std::string& type, const std::string& trait) {
        return is_implemented_repeatedly(group)
            ? "several implementations of the trait '" + trait + "' match " + type
            : type + " does not implement the trait '" + trait + "'";
    };
    auto match = std::smatch{};
    if (std::regex_search(note, match, plain)) {
        return described(match.str(1), match.str(2));
    }
    if (std::regex_search(note, match, generic)) {
        const auto type = parse_type(match.str(1) + "<" + match.str(2) + ">");
        auto arguments = arguments_of(type);
        if (arguments.size() > 1) {
            const auto implementing = arguments.front();
            arguments.erase(arguments.begin());
            return described("'" + implementing + "'",
                             template_instance(match.str(1), {}, joined_arguments(arguments)));
        }
    }
    return std::nullopt;
}

auto call_suggestion(const ASTContext& context, const std::string& written) -> std::string {
    const auto name = written.substr(0, written.find('<'));
    const auto traits = traits_with(context, name);
    if (const auto found = std::ranges::find_if(traits, &visible_trait::is_static); found != traits.end()) {
        return "; the function '" + name + "' of the trait '" + found->name +
            "' takes no 'this' - call it on the type, as in 'T::" + name + "(...)'";
    }
    if (!traits.empty()) {
        auto names = std::vector<std::string>{};
        for (const auto& trait : traits) names.push_back(trait.name);
        auto result = "; the trait " + quoted_names(names) + " has a function '" + name +
            "', which a call finds where the trait is in scope, as after 'using " + names.front() +
            ";', and the type implements it";
        const auto generic = std::ranges::find_if(traits, [](const visible_trait& trait) { return !trait.parameters.empty(); });
        if (generic != traits.end() && name == written) {
            result += "; for a type that implements '" + generic->name +
                "' several times, write 'obj." + name + "<" + generic->parameters + ">(...)'";
        }
        return result;
    }
    return {};
}

auto member_suggestion(const ASTContext& context, const std::string& name) -> std::string {
    const auto traits = traits_with(context, name);
    const auto found = std::ranges::find_if(traits, &visible_trait::is_static);
    if (found == traits.end()) return {};
    return "; 'T::" + name + "(...)' calls the function '" + name + "' of the trait '" +
        found->name + "' where the trait constrains the template parameter 'T', or is in scope and 'T' is a "
        "fundamental type or declared in Cpp2, as an alias is";
}

}
