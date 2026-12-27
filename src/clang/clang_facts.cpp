#include "binder.hpp"
#include "body_summary.hpp"
#include "fact_interner.hpp"
#include "type_printer.hpp"

#include <clang/AST/DeclTemplate.h>

#include <algorithm>
#include <set>

namespace cppfrontier {

using namespace clang;

namespace {

// The sources whose bindings answer for a node of `kind`, in order of preference.
auto preferred(node_kind kind) -> std::vector<binding_source> {
    using enum binding_source;
    switch (kind) {
    case node_kind::call: return {ufcs, call, construct, is_as, name, type, expression};
    case node_kind::is_as: return {is_as, call, name};
    case node_kind::inspect: return {inspect};
    case node_kind::parameter:
    case node_kind::local:
    case node_kind::declaration: return {declaration, name, type};
    case node_kind::operator_: return {operator_call};
    // A name that declares an object may also be used in what lowering makes for
    // the declaration, as the postfix form of `operator++`.
    case node_kind::name: return {declaration, name, type, call, construct, operator_call, dereference, expression};
    default: return {name, declaration, type, call, construct, operator_call, dereference, expression, closure};
    }
}

const auto no_bindings = std::vector<binding>{};

}

auto clang_facts::contexts(const cpp2_ref& entity) const -> std::vector<context_id> {
    auto result = std::vector<context_id>{pattern_context};
    const auto found = entity_ranges_.find(entity);
    const auto inside = [](const auto& ranges, std::uint32_t begin, std::uint32_t end) {
        return std::any_of(ranges.begin(), ranges.end(), [&](const auto& range) {
            return range.first <= begin && end <= range.second;
        });
    };
    for (std::size_t index = 1; index < contexts_.size(); ++index) {
        const auto& context = contexts_[index];
        if (!context.entity) continue;
        auto related = *context.entity == entity;
        if (!related && found != entity_ranges_.end()) {
            // An instantiation of a declaration inside the entity.
            related = inside(found->second, context.offset, context.offset + 1);
            // Or of one around it, which instantiates the entity too.
            if (const auto outer = entity_ranges_.find(*context.entity); !related && outer != entity_ranges_.end()) {
                related = std::any_of(found->second.begin(), found->second.end(), [&](const auto& range) {
                    return inside(outer->second, range.first, range.second);
                });
            }
        }
        if (related) result.push_back(static_cast<context_id>(index));
    }
    return result;
}

auto clang_facts::context_name(context_id context) const -> std::string {
    return context < contexts_.size() ? contexts_[context].name : std::string{};
}

auto clang_facts::chosen(const cpp2_ref& node, context_id context) const -> std::vector<const binding*> {
    const auto& all = bindings(node);
    for (const auto at : {context, pattern_context}) {
        for (const auto source : preferred(node.kind)) {
            auto result = std::vector<const binding*>{};
            for (const auto& value : all) {
                if (value.context == at && value.source == source) result.push_back(&value);
            }
            if (!result.empty()) return result;
        }
        if (at == pattern_context) break;
    }
    if (context != pattern_context) return {};
    for (const auto source : preferred(node.kind)) {
        auto result = std::vector<const binding*>{};
        for (const auto& value : all) {
            if (contexts_[value.context].variant && value.source == source) result.push_back(&value);
        }
        if (!result.empty()) return result;
    }
    return {};
}

auto clang_facts::single(const cpp2_ref& node, context_id context) const -> const binding* {
    const auto values = chosen(node, context);
    if (values.empty()) return nullptr;
    for (const auto* value : values) {
        if (value->signature != values.front()->signature) return nullptr;
    }
    return values.front();
}

auto clang_facts::type_of(const cpp2_ref& node, context_id context) const -> std::optional<type_ref> {
    const auto* value = single(node, context);
    if (!value || !value->type || types_[*value->type].info.dependent) return std::nullopt;
    return value->type;
}

auto clang_facts::category(const cpp2_ref& node, context_id context) const -> std::optional<value_category> {
    const auto* value = single(node, context);
    if (!value || (value->type && types_[*value->type].info.dependent)) return std::nullopt;
    return value->category;
}

auto clang_facts::callee(const cpp2_ref& call, context_id context) const -> std::optional<callee_info> {
    const auto* value = single(call, context);
    if (!value || !value->callee || !value->resolved) return std::nullopt;
    return callees_[*value->callee];
}

auto clang_facts::effect(decl_ref function, bool dispatched) const -> body_effect {
    const auto found = functions_.find(function);
    if (found == functions_.end()) return {};
    if (!effects_) return {};
    return dispatched ? effects_->without_body(found->second) : effects_->of(found->second);
}

auto clang_facts::cleared_by_end(type_ref value) const -> std::vector<std::string> {
    const auto* record = QualType::getFromOpaquePtr(types_[value].clang_type).getCanonicalType()->getAsCXXRecordDecl();
    return effects_ && record ? effects_->cleared_by_end(*record) : std::vector<std::string>{};
}

auto clang_facts::declaration(const cpp2_ref& name, context_id context) const -> std::optional<decl_ref> {
    const auto* value = single(name, context);
    if (!value || !value->resolved) return std::nullopt;
    return value->declaration;
}

auto clang_facts::pack(const cpp2_ref& node, context_id context) const -> std::vector<type_ref> {
    const auto values = chosen(node, context);
    auto result = std::vector<type_ref>{};
    if (values.size() < 2) return result;
    const auto from_pack = std::any_of(values.begin(), values.end(), [](const binding* value) { return value->in_pack; });
    const auto one_entity = std::all_of(values.begin(), values.end(), [&](const binding* value) {
        return value->entity == values.front()->entity;
    });
    if (!from_pack && !one_entity) return result;
    for (const auto* value : values) {
        if (!value->type) return {};
        result.push_back(*value->type);
    }
    return result;
}

auto clang_facts::narrowing(const cpp2_ref& node, context_id context) const -> std::optional<narrowing_conversion> {
    for (const auto& value : bindings(node)) {
        if (value.source == binding_source::conversion && value.context == context) {
            return narrowing_conversion{.from = *value.from, .to = *value.type};
        }
    }
    return std::nullopt;
}

auto clang_facts::unmoved(const cpp2_ref& name, context_id context) const -> unmoved_argument {
    for (const auto& value : bindings(name)) {
        if (value.unmoved != unmoved_argument::none && value.context == context) return value.unmoved;
    }
    return unmoved_argument::none;
}

auto clang_facts::type(type_ref value) const -> const type_info& { return types_.at(value).info; }

auto clang_facts::decl(decl_ref value) const -> const decl_info& { return decls_.at(value); }

auto clang_facts::owns(type_ref value) const -> ownership { return types_.at(value).owns; }

auto clang_facts::same(type_ref left, type_ref right) const -> bool {
    return left == right || types_.at(left).unqualified == types_.at(right).unqualified;
}

auto clang_facts::satisfies(type_ref value, std::string_view concept_name) const -> std::optional<bool> {
    const auto found = satisfied_.find({types_.at(value).canonical, std::string{concept_name}});
    if (found == satisfied_.end()) return std::nullopt;
    return found->second;
}

auto clang_facts::bindings(const cpp2_ref& node) const -> const std::vector<binding>& {
    auto found = bindings_.find(node);
    // A name and a type written as the same tokens are one node.
    if (found == bindings_.end() && (node.kind == node_kind::name || node.kind == node_kind::type)) {
        found = bindings_.find({node.file, node.span, node.kind == node_kind::name ? node_kind::type : node_kind::name});
    }
    return found == bindings_.end() ? no_bindings : found->second;
}

auto clang_facts::nodes() const -> std::vector<cpp2_ref> {
    auto result = std::vector<cpp2_ref>{};
    for (const auto& [node, values] : bindings_) result.push_back(node);
    return result;
}

auto clang_facts::report(const cpp2_ref& node) const -> binding_report {
    auto result = binding_report{};
    const auto& all = bindings(node);
    if (all.empty()) return result;
    // The first preferred source with a binding outside a pattern, else with any.
    auto values = std::vector<const binding*>{};
    for (const auto concrete : {true, false}) {
        for (const auto source : preferred(node.kind)) {
            const auto any = std::any_of(all.begin(), all.end(), [&](const binding& value) {
                return value.source == source && (!concrete || !value.dependent);
            });
            if (!any) continue;
            for (const auto& value : all) {
                if (value.source == source) values.push_back(&value);
            }
            break;
        }
        if (!values.empty()) break;
    }
    if (values.empty()) return result;
    auto signatures = std::map<std::pair<context_id, bool>, std::set<std::string>>{};
    auto entities = std::map<std::pair<context_id, bool>, std::set<std::string>>{};
    auto concrete = false;
    auto resolved = false;
    for (const auto* value : values) {
        signatures[{value->context, value->dependent}].insert(value->signature);
        entities[{value->context, value->dependent}].insert(value->entity);
        if (!value->dependent) {
            concrete = true;
            resolved = resolved || value->resolved;
        }
        if (!value->entity.empty()) result.names.push_back(value->entity);
        const auto line = "[" + (value->context == pattern_context ? std::string{value->dependent ? "pattern" : "file"}
                                                                    : contexts_[value->context].name) +
            "] " + value->text;
        if (std::find(result.detail.begin(), result.detail.end(), line) == result.detail.end()) {
            result.detail.push_back(line);
        }
    }
    auto ambiguous = false;
    for (const auto& [context, set] : signatures) {
        // Patterns matter only where nothing is instantiated.
        if (set.size() < 2 || (concrete && context.second)) continue;
        // One name, several nodes: the elements of an expanded pack.
        if (entities[context].size() == 1 && values.front()->source == binding_source::name) result.pack = true;
        else ambiguous = true;
    }
    const auto from_pack = std::any_of(values.begin(), values.end(), [](const binding* value) { return value->in_pack; });
    if (ambiguous && from_pack) {
        ambiguous = false;
        result.pack = true;
    }
    std::sort(result.names.begin(), result.names.end());
    result.names.erase(std::unique(result.names.begin(), result.names.end()), result.names.end());
    if (ambiguous) result.state = binding_state::ambiguous;
    else if (!concrete) result.state = binding_state::dependent_only;
    else if ((node.kind == node_kind::call || node.kind == node_kind::is_as) && !resolved) {
        result.state = binding_state::callee_unresolved;
    }
    else result.state = binding_state::bound;
    return result;
}

auto clang_facts::class_key(type_ref value) const -> const std::string& { return types_.at(value).class_key; }

auto clang_facts::members(type_ref value) const -> std::vector<class_member> {
    auto result = std::vector<class_member>{};
    const auto& entry = types_.at(value);
    if (context_ == nullptr || entry.class_key.empty()) return result;
    const auto type = QualType::getFromOpaquePtr(entry.clang_type).getCanonicalType().getNonReferenceType();
    const auto* record = type->getAsCXXRecordDecl();
    if (record == nullptr || !record->hasDefinition()) return result;
    // A base's member of a name the class or a nearer base declares is hidden.
    auto hidden = std::set<std::string>{};
    auto searched = std::vector<std::pair<const CXXRecordDecl*, bool>>{{record->getDefinition(), true}};
    auto seen = std::set<const CXXRecordDecl*>{};
    const auto spelled = [&](QualType written) { return cpp2_type_name(written, *context_); };
    const auto describe = [&](const FunctionDecl& function, class_member& member) {
        constexpr std::string_view names[] = {"in", "inout", "out", "move", "forward", "copy"};
        member.detail = "(";
        for (const auto* parameter : function.parameters()) {
            const auto passing = std::string{names[static_cast<std::size_t>(passing_of(parameter))]};
            const auto type = spelled(parameter->getType());
            if (member.detail.size() > 1) member.detail += ", ";
            member.detail += passing + " " + type;
            // A library's reserved name reads without its underscores: `n` for `__n`.
            const auto name = parameter->getName().ltrim('_');
            member.parameters.push_back(passing + " " + (name.empty() ? "_" : name.str()) +
                                        (parameter->isParameterPack() ? "...: " : ": ") + type);
        }
        member.detail += ")";
        if (function.getReturnType()->isVoidType()) return;
        member.result = spelled(function.getReturnType());
        member.detail += " -> " + member.result;
    };
    for (auto index = std::size_t{0}; index < searched.size(); ++index) {
        const auto [current, accessible] = searched[index];
        if (!seen.insert(current).second) continue;
        auto names = std::set<std::string>{};
        for (const auto* declaration : current->decls()) {
            const auto* named = dyn_cast<NamedDecl>(declaration);
            if (named == nullptr || named->isImplicit()) continue;
            const auto* function = dyn_cast<FunctionDecl>(named);
            if (const auto* pattern = dyn_cast<FunctionTemplateDecl>(named)) function = pattern->getTemplatedDecl();
            if (isa_and_nonnull<CXXConstructorDecl>(function)) {
                if (index > 0 || function->isDeleted()) continue;
                auto member = class_member{.name = record->getName().str(), .of = class_member::kind::constructor};
                member.is_public = named->getAccess() == AS_public;
                describe(*function, member);
                member.result.clear();
                result.push_back(std::move(member));
                continue;
            }
            if (named->getIdentifier() == nullptr) continue;
            auto member = class_member{.name = named->getName().str()};
            if (hidden.contains(member.name)) continue;
            if (const auto* field = dyn_cast<FieldDecl>(named)) member.detail = spelled(field->getType());
            else if (const auto* variable = dyn_cast<VarDecl>(named)) {
                member.detail = spelled(variable->getType());
                member.is_static = true;
            }
            else if (const auto* method = dyn_cast_or_null<CXXMethodDecl>(function)) {
                member.of = class_member::kind::function;
                describe(*method, member);
                member.is_static = method->isStatic();
            }
            else if (isa<TypeDecl, TypeAliasTemplateDecl, ClassTemplateDecl>(named)) {
                if (isa<CXXRecordDecl>(named) && cast<CXXRecordDecl>(named)->isInjectedClassName()) continue;
                member.of = class_member::kind::type;
            }
            else continue;
            member.is_public = accessible && named->getAccess() == AS_public;
            names.insert(member.name);
            result.push_back(std::move(member));
        }
        hidden.insert(names.begin(), names.end());
        for (const auto& base : current->bases()) {
            const auto* found = base.getType()->getAsCXXRecordDecl();
            if (found != nullptr && found->hasDefinition()) {
                searched.emplace_back(found->getDefinition(), accessible && base.getAccessSpecifier() == AS_public);
            }
        }
    }
    return result;
}

}
