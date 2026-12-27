#pragma once

#include "../../src/facts.hpp"

#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cppfrontier::test {

// Facts from tables a test fills in, for checks tested without Clang.
class fake_facts final : public facts {
public:
    using key = std::pair<cpp2_ref, context_id>;

    auto add_type(type_info value, ownership owns = ownership::unknown) -> type_ref {
        types_.push_back({std::move(value), owns});
        return static_cast<type_ref>(types_.size() - 1);
    }
    auto add_decl(decl_info value) -> decl_ref {
        decls_.push_back(std::move(value));
        return static_cast<decl_ref>(decls_.size() - 1);
    }
    // An instantiation of `entity`.
    auto add_instantiation(const cpp2_ref& entity, std::string name) -> context_id {
        context_names_.push_back(std::move(name));
        const auto context = static_cast<context_id>(context_names_.size());
        instantiations_[entity].push_back(context);
        return context;
    }

    std::map<key, type_ref> types_of;
    std::map<key, value_category> categories;
    std::map<key, callee_info> callees;
    std::map<key, decl_ref> declarations;
    std::map<key, std::vector<type_ref>> packs;
    std::map<std::pair<type_ref, std::string>, bool> satisfied;

    [[nodiscard]] auto contexts(const cpp2_ref& entity) const -> std::vector<context_id> override {
        auto result = std::vector<context_id>{pattern_context};
        if (const auto found = instantiations_.find(entity); found != instantiations_.end()) {
            result.insert(result.end(), found->second.begin(), found->second.end());
        }
        return result;
    }
    [[nodiscard]] auto context_name(context_id context) const -> std::string override {
        return context == pattern_context ? std::string{} : context_names_.at(context - 1);
    }
    [[nodiscard]] auto type_of(const cpp2_ref& node, context_id context) const
        -> std::optional<type_ref> override {
        return find(types_of, node, context);
    }
    [[nodiscard]] auto category(const cpp2_ref& node, context_id context) const
        -> std::optional<value_category> override {
        return find(categories, node, context);
    }
    [[nodiscard]] auto callee(const cpp2_ref& call, context_id context) const
        -> std::optional<callee_info> override {
        return find(callees, call, context);
    }
    [[nodiscard]] auto declaration(const cpp2_ref& name, context_id context) const
        -> std::optional<decl_ref> override {
        return find(declarations, name, context);
    }
    [[nodiscard]] auto pack(const cpp2_ref& node, context_id context) const
        -> std::vector<type_ref> override {
        return find(packs, node, context).value_or(std::vector<type_ref>{});
    }
    [[nodiscard]] auto type(type_ref value) const -> const type_info& override {
        return types_.at(value).first;
    }
    [[nodiscard]] auto decl(decl_ref value) const -> const decl_info& override {
        return decls_.at(value);
    }
    [[nodiscard]] auto owns(type_ref value) const -> ownership override {
        return types_.at(value).second;
    }
    [[nodiscard]] auto same(type_ref left, type_ref right) const -> bool override {
        return left == right || type(left).cpp1 == type(right).cpp1;
    }
    [[nodiscard]] auto satisfies(type_ref value, std::string_view concept_name) const
        -> std::optional<bool> override {
        const auto found = satisfied.find({value, std::string{concept_name}});
        if (found == satisfied.end()) return std::nullopt;
        return found->second;
    }

private:
    // A node's fact in `context`, or else its fact in the pattern.
    template <typename Value>
    [[nodiscard]] static auto find(const std::map<key, Value>& table, const cpp2_ref& node,
                                   context_id context) -> std::optional<Value> {
        for (const auto at : {context, pattern_context}) {
            if (const auto found = table.find({node, at}); found != table.end()) return found->second;
        }
        return std::nullopt;
    }

    std::vector<std::pair<type_info, ownership>> types_;
    std::vector<decl_info> decls_;
    std::vector<std::string> context_names_;
    std::map<cpp2_ref, std::vector<context_id>> instantiations_;
};

}
