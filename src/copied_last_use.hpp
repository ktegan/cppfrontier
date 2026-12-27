#pragma once

#include <cppfrontier/diagnostic.hpp>
#include <cppfrontier/ir.hpp>

#include "check/code_facts.hpp"
#include "facts.hpp"
#include "flow/cfg.hpp"
#include "scope_model.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

// The `copied-last-use` warning: an argument or initializer `x` or `x.m`, of a
// local or parameter, that is copied, or that calls another overload than
// `move x` would, where no path reads the value afterwards.

namespace cppfrontier::safety_detail {

inline constexpr auto copied_last_use_code = std::string_view{"copied-last-use"};

// Follows such arguments in one function body, as the flow analysis that
// knows what each local refers into walks it.
class copied_last_uses final {
public:
    // The arguments of a path that nothing has read since, in order.
    using pending = std::vector<std::size_t>;
    // What a local refers into, or none for a name that is no local of the path.
    using referred = std::function<std::optional<std::vector<const scope_model::entry*>>(const scope_model::entry&)>;

    copied_last_uses(const name_table& names, const scope_model& scopes, const typed_detail::code_facts& code,
                     const std::vector<function_expression>& expressions)
        : names_{names}, scopes_{scopes}, code_{code}, expressions_{expressions} {}

    // The checked postconditions of `function` read the names they mention when it returns.
    auto follow(const ir_declaration& function) -> void;

    // Reads `text`, evaluated at `point`, whose arguments join `values` unless it is of a contract.
    auto read(const parsed_expression& text, scope_point point, bool contract, const referred& refers, pending& values)
        -> void;
    // Whatever `entry` names is read.
    auto read(const scope_model::entry& entry, pending& values) -> void;

    // The arguments of either path.
    static auto join(pending& values, const pending& other) -> void;

    [[nodiscard]] auto declared_by(std::size_t argument) const -> const scope_model::entry* {
        return arguments_[argument].entry;
    }

    // Reports the arguments that no path reads afterwards.
    auto report(std::vector<diagnostic>& diagnostics) const -> void;

private:
    // `x`, or its part `x.m.n`.
    struct place final {
        const scope_model::entry* entry = nullptr;
        std::vector<std::string> members;
        const expression_text* text = nullptr;
        // The token of its last name.
        std::size_t last = 0;
        // It needs parentheses to be written `(move x)`.
        bool grouped = false;

        [[nodiscard]] auto overlaps(const place& other) const -> bool;
        [[nodiscard]] auto spelled() const -> std::string;
    };
    struct argument final {
        const scope_model::entry* entry = nullptr;
        place part;
        unmoved_argument kind{};
        const function_expression::capture* capture = nullptr;
        source_span at;
        bool read_later = false;
    };
    struct use final {
        place part;
        flow::local_use where;
        // What the local refers into, not the local itself.
        bool referred = false;
        const mention* argument = nullptr;
    };

    [[nodiscard]] auto place_of(const mention& value, const scope_model::entry& entry) const -> place;
    [[nodiscard]] auto movable(const scope_model::entry& entry) const -> bool;

    const name_table& names_;
    const scope_model& scopes_;
    const typed_detail::code_facts& code_;
    const std::vector<function_expression>& expressions_;
    std::set<const scope_model::entry*> read_on_return_;
    std::vector<argument> arguments_;
    // The arguments by where they are written: a second pass over a loop reads them again.
    std::map<std::pair<const expression_text*, std::size_t>, std::size_t> known_;
};

}
