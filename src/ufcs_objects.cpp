#include "ufcs_objects.hpp"

#include <algorithm>

#include "ir_walk.hpp"

namespace cppfrontier {

namespace {

// `text` with each `CPP2_UFCS_OBJECT(f)` (see `render_ufcs`) replaced by the
// function object that `object(f)` names, or by `CPP2_UFCS_NONLOCAL(f)` where
// that is empty.
auto replace_objects(line_text& text, const auto& object) -> void {
    static constexpr auto marker = std::string_view{"CPP2_UFCS_OBJECT("};
    text.replace_each([&](const std::string& piece, std::vector<line_text::replacement>& result) {
        for (auto at = piece.find(marker); at != std::string::npos; at = piece.find(marker, at + 1)) {
            const auto begin = at + marker.size();
            const auto end = piece.find(')', begin);
            if (end == std::string::npos) break;
            const auto callee = std::string_view{piece}.substr(begin, end - begin);
            auto name = object(callee);
            result.push_back({at, end + 1 - at, name.empty()
                ? "CPP2_UFCS_NONLOCAL(" + std::string{callee} + ")" : std::move(name)});
        }
    });
}

}

auto qualified_space(const std::vector<const ir_declaration*>& path, std::size_t size)
    -> std::string {
    auto result = std::string{};
    for (std::size_t level = 0; level < size; ++level) result += path[level]->name + "::";
    return result;
}

auto ufcs_objects::called(const piece_place& place, std::string_view callee) const
    -> std::optional<id> {
    auto [names, added] = member_names_.try_emplace(place.outer);
    if (added && is_type(*place.outer)) {
        ir_detail::visit_declarations(place.outer->members, [&](const ir_declaration& member) {
            names->second.insert(member.name);
        });
    }
    if (names->second.contains(callee)) return std::nullopt;
    return id{qualified_space(place.path, place.path.size()), &chains_.chain_at(place.line),
              std::string{callee}};
}

auto ufcs_objects::name_of(const id& object) const -> std::string {
    auto name = std::string{ufcs_object_prefix} + object.callee;
    // An anonymous namespace's names are found in the namespace enclosing it,
    // so its object's name is suffixed by its count of anonymous namespaces.
    auto anonymous = 0;
    for (auto rest = std::string_view{object.space}; !rest.empty();) {
        const auto end = std::min(rest.find("::"), rest.size());
        if (rest.substr(0, end) == "_") ++anonymous;
        rest.remove_prefix(std::min(end + 2, rest.size()));
    }
    if (anonymous != 0) name += "_anon" + std::to_string(anonymous);
    if (!header_guard_.empty()) name += "_" + std::string{header_guard_};
    if (object.chain != &chains_.ambient()) {
        name += "_" + std::to_string(object.chain - regions_.chains.data());
    }
    return name;
}

auto ufcs_objects::declaration(const id& object) const -> std::string {
    return (header_guard_.empty() ? "constexpr auto " : "inline constexpr auto ") +
        name_of(object) + " = CPP2_UFCS_NONLOCAL(" + object.callee + ");";
}

auto ufcs_objects::call_objects(const piece_place& place, line_text& text) const -> void {
    replace_objects(text, [&](std::string_view callee) {
        const auto object = called(place, callee);
        return object && nodes_.contains(*object) ? name_of(*object) : std::string{};
    });
}

auto call_ufcs_lambdas(line_text& text) -> void {
    replace_objects(text, [](std::string_view) { return std::string{}; });
}

}
