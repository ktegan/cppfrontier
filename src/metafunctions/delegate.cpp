#include "delegate.hpp"

#include "../chain.hpp"
#include "../name_spelling.hpp"
#include "../trait_names.hpp"
#include "distinct_types.hpp"
#include "generated_text.hpp"
#include "special_members.hpp"
#include "type_lookup.hpp"

#include <algorithm>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cppfrontier::reflection_detail {

namespace {

// The codes that this file reports in several places.
constexpr auto delegate_template_type_code = "delegate-template-type";
constexpr auto delegate_unknown_member_code = "delegate-unknown-member";
constexpr auto delegate_unknown_type_code = "delegate-unknown-type";

// A public member function of a delegated-to type that `@delegate` forwards:
// one called on an object, and not a constructor, assignment, destructor,
// operator or metafunction implementation function, which a generated
// `cpp2_` name, as `cpp2_adt_value`, is.
auto is_delegatable(const ir_declaration& member) -> bool {
    const auto* self = member.kind == declaration_kind::function ? receiver(member) : nullptr;
    return self != nullptr && !member.name.starts_with(operator_name) &&
        !(member.is_generated && member.name.starts_with(escaped_cpp1_prefix)) &&
        member.special_member == ir_declaration::special_member_kind::none &&
        (member.access == access_kind::public_access ||
         member.access == access_kind::default_access) &&
        (self->passing == passing_style::in || self->passing == passing_style::inout);
}

// The name of the last declaration of `path` qualified from the global
// namespace, as `::lib::Point`, a template by its template parameters, as
// `::Outer<T>::Inner`. An anonymous namespace, which has no name, is
// skipped, as qualified lookup in the enclosing namespace finds its names.
auto qualified_name(std::span<const ir_declaration* const> path) -> std::string {
    auto result = std::string{};
    for (const auto* declaration : path) {
        if (declaration->kind == declaration_kind::namespace_node && declaration->name == "_") {
            continue;
        }
        result += "::" + declaration->name;
        for (std::size_t index = 0; index < declaration->template_parameters.size(); ++index) {
            const auto& value = declaration->template_parameters[index];
            result += std::string{index == 0 ? "<" : ", "} + value.name +
                (value.is_variadic ? "..." : "") +
                (index + 1 == declaration->template_parameters.size() ? ">" : "");
        }
    }
    return result;
}

// Every block of each declaration of `path`, as a namespace may be reopened.
auto path_blocks(const std::vector<ir_declaration>& declarations,
                 const std::vector<const ir_declaration*>& path)
    -> std::vector<std::vector<const ir_declaration*>> {
    auto result = std::vector<std::vector<const ir_declaration*>>{};
    for (std::size_t scope = 0; scope < path.size(); ++scope) {
        auto blocks = std::vector<const ir_declaration*>{};
        const auto add = [&](const std::vector<ir_declaration>& within) {
            for (const auto& candidate : within) {
                if (candidate.kind == declaration_kind::namespace_node &&
                    candidate.name == path[scope]->name) {
                    blocks.push_back(&candidate);
                }
            }
        };
        if (path[scope]->kind != declaration_kind::namespace_node) blocks = {path[scope]};
        else if (scope == 0) add(declarations);
        else for (const auto* parent : result.back()) add(parent->members);
        result.push_back(blocks.empty() ? std::vector{path[scope]} : std::move(blocks));
    }
    return result;
}

// `text` with each unqualified name declared in a declaration of `path`, in
// any of its `blocks`, or at file scope, in `file_scope`, qualified from the
// global namespace, as `::lib::Point` or `::Point`, so it means the same
// outside `path`. The names `hidden` and the template parameters of the
// declarations of `path`, which `qualified_name` names, are not qualified.
auto qualify_names(const std::string& text, const std::vector<const ir_declaration*>& path,
                   const std::vector<std::vector<const ir_declaration*>>& blocks,
                   const std::vector<ir_declaration>& file_scope,
                   const std::vector<std::string>& hidden) -> std::string {
    using members = std::vector<ir_declaration>;
    auto result = std::string{};
    auto previous = std::string_view{};
    for (const auto& token : expression_tokens(text)) {
        result += token.leading;
        const auto qualifies = token.kind == expression_token_kind::identifier &&
            previous != "::" && previous != "." && std::ranges::find(hidden, token.text) == hidden.end();
        // Whether `block`, the members of a scope, declares the name, or a
        // using-declaration in it names it, or a using-directive in it names
        // a namespace declared in one of `siblings`, the blocks of that scope,
        // that does, as qualified lookup in the scope finds each of these. A
        // constructor, named like its type, does not declare the type's name,
        // which the enclosing scope declares.
        // Through the namespaces `nominating` not yet searched.
        auto nominating = chain<const ir_declaration*>{};
        const auto declares = [&](const auto& self, const members& block,
                                  const std::vector<const members*>& siblings) -> bool {
            return std::any_of(block.begin(), block.end(), [&](const ir_declaration& member) {
                if (member.kind != declaration_kind::using_declaration) {
                    return member.name == token.text && !is_constructor(member);
                }
                if (member.using_name.ends_with("::" + token.text)) return true;
                if (!member.using_name.ends_with(wildcard_suffix)) return false;
                const auto nominated = without_suffix(member.using_name, wildcard_suffix);
                return std::any_of(siblings.begin(), siblings.end(), [&](const members* sibling) {
                    return std::any_of(sibling->begin(), sibling->end(),
                                       [&](const ir_declaration& value) {
                        if (value.kind != declaration_kind::namespace_node || !value.alias.empty() ||
                            value.name != nominated) {
                            return false;
                        }
                        const auto step = chain<const ir_declaration*>::step{nominating, &value};
                        return step.entered() && self(self, value.members, {&value.members});
                    });
                });
            });
        };
        auto found = !qualifies;
        for (auto scope = path.size(); !found && scope-- > 0;) {
            found = std::ranges::any_of(path[scope]->template_parameters,
                [&](const auto& value) { return value.name == token.text; });
            if (found) break;
            auto siblings = std::vector<const members*>{};
            for (const auto* block : blocks[scope]) siblings.push_back(&block->members);
            if (std::any_of(siblings.begin(), siblings.end(), [&](const members* block) {
                    return declares(declares, *block, siblings);
                })) {
                result += qualified_name(std::span{path}.first(scope + 1)) + "::";
                found = true;
            }
        }
        if (!found && declares(declares, file_scope, {&file_scope})) result += "::";
        result += token.text;
        previous = token.text;
    }
    return result;
}

// The forwarding function `name: (this, params...) -> R = { return this.member.name(args...); }`
// of `type` for `function` of `source`, the type of `member` or a base of it,
// at `path`, whose declarations' blocks are `blocks`, in a program whose file
// scope is `file_scope`. Its parameter and return types are qualified to mean
// what they mean in `source`. It takes the first `count` parameters after
// `this`, without their default arguments, which may name what only `source`
// can.
auto make_forwarding_function(const ir_declaration& type, std::string_view member,
                              const ir_declaration& function, std::size_t count,
                              const std::vector<const ir_declaration*>& path,
                              const std::vector<std::vector<const ir_declaration*>>& blocks,
                              const std::vector<ir_declaration>& file_scope) -> ir_declaration {
    const auto kept = std::min(function.parameters.size(), count + 1);
    // `<T, Ts...>`, an unnamed template parameter by the name Cpp1 gives it.
    auto arguments = std::string{};
    for (std::size_t index = 0; index < function.template_parameters.size(); ++index) {
        const auto& value = function.template_parameters[index];
        arguments += std::string{index == 0 ? "<" : ", "} + (value.name.empty()
            ? unnamed_template_parameter(index) + "_" + function.name
            : value.name) + (value.is_variadic ? "..." : "");
    }
    if (!arguments.empty()) arguments += ">";
    auto call = "this." + std::string{member} + "." + function.name + arguments + "(";
    for (std::size_t index = 0; index < kept; ++index) {
        const auto& value = function.parameters[index];
        if (is_this_parameter(value)) continue;
        if (call.back() != '(') call += ", ";
        // An unnamed parameter is named as Cpp1 names it.
        if (value.passing == passing_style::out) call += "out ";
        if (value.passing == passing_style::forward) call += "forward ";
        if (value.passing == passing_style::copy || value.passing == passing_style::move) call += "move ";
        call += value.name == "_" ? unnamed_parameter(index + 1) : value.name;
        if (value.is_variadic) call += "...";
    }
    call += ")";
    // The function's template parameters and parameters hide the names of `path`.
    auto hidden = std::vector<std::string>{};
    for (const auto& value : function.template_parameters) hidden.push_back(value.name);
    for (const auto& value : function.parameters) hidden.push_back(value.name);
    const auto qualify = [&](const std::string& text) {
        return qualify_names(text, path, blocks, file_scope, hidden);
    };
    // A reparsed type takes `typename` where it names a member of a template
    // parameter in scope, of `type` or the function.
    auto in_scope = type.template_names_in_scope;
    for (const auto& value : function.template_parameters) in_scope.push_back(value.name);
    const auto reparsed = [&](const std::string& text) {
        auto result = parse_type(text);
        mark_dependent_names(result, in_scope);
        return result;
    };
    const auto qualified = [&](const type_id& value) {
        auto text = qualify(value.text);
        return text == value.text ? value : reparsed(text);
    };
    auto forwarding = ir_declaration{};
    forwarding.kind = declaration_kind::function;
    forwarding.name = function.name;
    // A function with named return values returns the struct `source`
    // declares, which takes a function template's template parameters.
    if (function.named_returns.empty()) forwarding.type = qualified(function.type);
    else {
        forwarding.type = reparsed(qualified_name(path) + "::" + success_type(function).text + arguments);
        if (!function.error_type.empty()) {
            forwarding.type = expected_type(std::move(forwarding.type), qualified(function.error_type));
        }
    }
    forwarding.deduction = function.deduction;
    const auto qualify_expression = [&](parsed_expression& value) {
        if (auto text = qualify(value.source()); text != value.source()) {
            value = parsed_expression{std::move(text), value.tree().grammar};
        }
    };
    forwarding.template_parameters = function.template_parameters;
    for (auto& value : forwarding.template_parameters) {
        value.type = qualified(value.type);
        value.default_type = qualified(value.default_type);
        value.constraint = qualified(value.constraint);
        qualify_expression(value.default_value);
    }
    forwarding.requires_clause = function.requires_clause;
    qualify_expression(forwarding.requires_clause);
    forwarding.requires_message = function.requires_message;
    forwarding.requires_span = function.requires_span;
    forwarding.parameters.assign(function.parameters.begin(),
                                 function.parameters.begin() + static_cast<std::ptrdiff_t>(kept));
    for (auto& value : forwarding.parameters) {
        value.type = qualified(value.type);
        value.default_value = {};
    }
    forwarding.parameters.front() = parameter{function.parameters.front().passing,
                                              parse_type(type.name), "this"};
    forwarding.scope = declaration_scope::type_scope;
    forwarding.access = access_kind::public_access;
    forwarding.span = type.span;
    forwarding.is_generated = true;
    const auto form = return_form_of(function);
    // An expression body forwards as one, so the return type is deduced alike.
    if (form == return_form::implicit_deduced) {
        forwarding.body = parsed_expression{std::move(call), function.body.tree().grammar};
        return forwarding;
    }
    auto body = std::make_shared<function_body>();
    auto& added = body->statements.emplace_back(std::make_unique<statement>(
        form == return_form::implicit_void ? statement_kind::expression
                                           : statement_kind::return_statement));
    added->span = type.span;
    added->as<statement::expression_form>().text = parsed_expression{std::move(call), function.body.tree().grammar};
    forwarding.function_statements = std::move(body);
    return forwarding;
}

}

auto apply_delegate(metafunction_context& context) -> void {
    if (precedes_distinct_type(context)) return;
    auto& type = context.type;
    const auto error = [&](std::string id, std::string message) {
        context.state.diagnostics.push_back({std::move(id), diagnostic_severity::error, type.span,
                                       std::move(message)});
    };
    auto names = std::vector<std::string>{};
    for (const auto& argument : context.use().arguments) names.push_back(unescaped_names(argument.text));
    if (names.empty()) {
        return error(delegate_unknown_member_code,
                     "@delegate needs the name of a data member, as in @delegate<m>");
    }
    const auto& member_name = names.front();
    const auto member = std::find_if(type.members.begin(), type.members.end(),
        [&](const ir_declaration& candidate) {
            return candidate.kind == declaration_kind::object && candidate.name == member_name &&
                !is_base_member(candidate);
        });
    if (member == type.members.end()) {
        return error(delegate_unknown_member_code,
                     "'" + type.name + "' has no data member named '" + member_name + "'");
    }
    const auto* source = find_type_declaration(context.state.program, type, context.parent, member->type);
    if (source == nullptr) {
        // A trait's `dyn_Trait` is generated after the metafunctions run.
        const auto& name = member->type.kind == type_kind::name && !member->type.components.empty()
            ? member->type.components.back().identifier : std::string{};
        const auto trait = std::find_if(context.state.traits.traits.begin(), context.state.traits.traits.end(),
            [&](const auto& entry) { return name == trait_names::dyn(entry.second.name); });
        if (trait != context.state.traits.traits.end()) {
            return error(delegate_unknown_type_code, "cannot delegate to '" + member_name +
                         "' because its type '" + member->type.text + "' is generated by the "
                         "trait '" + trait->second.name + "'; write the functions that "
                         "forward to it");
        }
        return error(delegate_unknown_type_code, "the type '" + member->type.text + "' of '" +
                     member_name + "' is not declared in this translation unit");
    }
    if (!source->template_parameters.empty()) {
        return error(delegate_template_type_code, "cannot delegate to '" + member_name +
                     "' because its type '" + source->name + "' is a template");
    }
    const auto within = declaration_path(context.state.program.declarations, type);
    // A template enclosing `forwarded` is named by its template parameters,
    // so it must enclose `type` too; the template that does not, or empty.
    const auto foreign_template = [&](const std::vector<const ir_declaration*>& path) {
        for (const auto* enclosing : path) {
            if (!enclosing->template_parameters.empty() &&
                std::find(within.begin(), within.end(), enclosing) == within.end()) {
                return enclosing->name;
            }
        }
        return std::string{};
    };
    // Its metafunctions, applied first, would add members around `type` while it is reflected.
    if (std::find(within.begin(), within.end(), source) != within.end()) {
        return error("delegate-enclosing-type", "cannot delegate to '" + member_name +
                     "' because its type '" + source->name + "' encloses '" + type.name + "'");
    }
    const auto path = declaration_path(context.state.program.declarations, *source);
    if (const auto enclosing = foreign_template(path); !enclosing.empty()) {
        return error(delegate_template_type_code, "cannot delegate to '" + member_name +
                     "' because its type '" + source->name + "' is nested in the template '" +
                     enclosing + "'");
    }
    // A forwarded type is reflected first, so that the functions its
    // metafunctions generate are forwarded wherever it is declared.
    const auto reflect = [&](const std::vector<const ir_declaration*>& at) {
        if (!at.empty() && !context.state.reflected.contains(at.back()->symbol)) {
            // `at` is part of `context.state.program`, which is not const.
            auto* parent = at.size() > 1 ? const_cast<ir_declaration*>(at[at.size() - 2])
                                         : nullptr;
            reflect_nested(context, const_cast<ir_declaration&>(*at.back()), parent);
        }
    };
    reflect(path);
    // The member's type and its bases declared here that are no templates,
    // each with its path, derived before base; a function of a derived type
    // hides a base's of its name.
    auto forwarded_types = std::vector<std::vector<const ir_declaration*>>{path};
    for (std::size_t index = 0; index < forwarded_types.size(); ++index) {
        const auto at = forwarded_types[index];
        for (const auto& base : at.back()->members) {
            if (!is_base_member(base)) continue;
            const auto* found = find_type_declaration(
                context.state.program, *at.back(), at.size() > 1 ? at[at.size() - 2] : nullptr,
                base.type);
            if (found == nullptr || !found->template_parameters.empty()) continue;
            auto base_path = declaration_path(context.state.program.declarations, *found);
            if (base_path.empty() || !foreign_template(base_path).empty() ||
                std::ranges::any_of(forwarded_types, [&](const auto& at) { return at.back() == found; })) {
                continue;
            }
            reflect(base_path);
            forwarded_types.push_back(std::move(base_path));
        }
    }
    const auto selection = std::vector<std::string>{names.begin() + 1, names.end()};
    for (const auto& name : selection) {
        const auto has = [&](auto predicate) {
            return std::any_of(forwarded_types.begin(), forwarded_types.end(),
                [&](const auto& at) {
                    return std::any_of(at.back()->members.begin(), at.back()->members.end(),
                        [&](const ir_declaration& candidate) {
                            return candidate.name == name && predicate(candidate);
                        });
                });
        };
        if (!has([](const ir_declaration& candidate) {
                return candidate.kind == declaration_kind::function;
            })) {
            error("delegate-unknown-function",
                  "'" + source->name + "' has no function named '" + name + "'");
        }
        else if (!has(is_delegatable)) {
            error("delegate-not-forwardable",
                  "'" + source->name + "::" + name + "' is not a public function taking an 'in' "
                  "or 'inout' 'this', so @delegate cannot forward it");
        }
    }
    const auto named = [](const std::vector<std::string>& values, std::string_view name) {
        return std::find(values.begin(), values.end(), name) != values.end();
    };
    auto existing = std::vector<std::string>{};
    for (const auto& value : type.members) {
        if (!named(context.delegated, value.name)) existing.push_back(value.name);
    }
    auto ambiguous = std::vector<std::string>{};
    auto forwarded = std::vector<std::string>{};
    // The names of the forwarded types' members, which hide their bases'.
    auto hiding = std::vector<std::string>{};
    // Added after the loop: `source` may be a member of `type`.
    auto pending = std::vector<ir_declaration>{};
    for (const auto& at : forwarded_types) {
        const auto blocks = path_blocks(context.state.program.declarations, at);
        auto declared = std::vector<std::string>{};
        for (const auto& function : at.back()->members) {
            declared.push_back(function.name);
            if (!is_delegatable(function) ||
                (!selection.empty() && !named(selection, function.name)) ||
                named(existing, function.name) || named(hiding, function.name)) {
                continue;
            }
            if (named(context.delegated, function.name)) {
                if (!named(ambiguous, function.name)) {
                    ambiguous.push_back(function.name);
                    error("delegate-ambiguous", "'" + function.name + "' is forwarded by more "
                          "than one @delegate of '" + type.name + "'");
                }
                continue;
            }
            if (!named(forwarded, function.name)) forwarded.push_back(function.name);
            // One for each number of the trailing parameters with defaults it
            // passes.
            for (auto at_least = function.parameters.size() - 1; ; --at_least) {
                pending.push_back(make_forwarding_function(type, member_name, function,
                                                           at_least, at, blocks,
                                                           context.state.program.declarations));
                if (at_least == 0 || function.parameters[at_least].default_value.empty()) break;
            }
        }
        hiding.insert(hiding.end(), declared.begin(), declared.end());
    }
    for (auto& function : pending) add_member(context.state.program, type, std::move(function));
    context.delegated.insert(context.delegated.end(), forwarded.begin(), forwarded.end());
}

}
