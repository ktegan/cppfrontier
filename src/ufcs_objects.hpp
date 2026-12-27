#pragma once

#include <cppfrontier/cpp1_model.hpp>
#include <cppfrontier/ir.hpp>

#include <compare>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "layout.hpp"
#include "lowering.hpp"

// The function objects that UFCS calls outside function bodies call, for the
// order of the output (piece_graph.cpp).

namespace cppfrontier {

// Where a piece of the output is declared.
struct piece_place final {
    // The declaration at namespace scope that holds the piece.
    const ir_declaration* outer = nullptr;
    // The namespaces that enclose it.
    const std::vector<const ir_declaration*>& path;
    std::uint32_t line = 0;
};

// The qualified name of the namespace of the first `size` of `path`, ending in `::`.
[[nodiscard]] auto qualified_space(const std::vector<const ir_declaration*>& path, std::size_t size)
    -> std::string;

// A UFCS call of a piece whose binding calls a function object
// (`declaration_binding::function_object`), which the renderer marks
// `CPP2_UFCS_OBJECT(f)`, calls one for `f` of the piece's namespace and
// conditional regions, so that each declaration of a template names the same
// one, unless `f` names a member of a type of the piece's outermost
// declaration. A namespace is by its qualified name, the same in each of its
// blocks.
class ufcs_objects final {
public:
    struct id final {
        std::string space;
        const std::vector<std::size_t>* chain = nullptr;
        std::string callee;
        auto operator<=>(const id&) const = default;
    };

    // The names of the objects of a header end in `header_guard`.
    ufcs_objects(const directive_regions& regions, const region_chains& chains,
                 std::string_view header_guard)
        : regions_{regions}, chains_{chains}, header_guard_{header_guard} {}
    ufcs_objects(const ufcs_objects&) = delete;
    auto operator=(const ufcs_objects&) -> ufcs_objects& = delete;

    // The object that a call of `callee` at `place` calls, if any.
    [[nodiscard]] auto called(const piece_place& place, std::string_view callee) const
        -> std::optional<id>;
    // The node of `object`, `node` if it had none, and whether it was added.
    auto add(const id& object, std::size_t node) -> std::pair<std::size_t, bool> {
        const auto [found, added] = nodes_.try_emplace(object, node);
        return {found->second, added};
    }
    // The declaration of `object`.
    [[nodiscard]] auto declaration(const id& object) const -> std::string;
    // `text` at `place` with its calls of the objects added.
    auto call_objects(const piece_place& place, line_text& text) const -> void;

private:
    [[nodiscard]] auto name_of(const id& object) const -> std::string;

    const directive_regions& regions_;
    const region_chains& chains_;
    std::string_view header_guard_;
    std::map<id, std::size_t> nodes_;
    // The names of the members of each outermost type asked about.
    mutable std::unordered_map<const ir_declaration*, std::set<std::string, std::less<>>>
        member_names_;
};

// Makes each `CPP2_UFCS_OBJECT(f)` left in `text`, which calls no function
// object, a lambda, `CPP2_UFCS_NONLOCAL(f)`.
auto call_ufcs_lambdas(line_text& text) -> void;

}
