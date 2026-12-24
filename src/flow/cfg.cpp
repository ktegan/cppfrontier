#include "cfg.hpp"

#include <algorithm>
#include <iterator>
#include <limits>
#include <span>
#include <string>

#include "../cpp1_text.hpp"
#include "../expression_queries.hpp"
#include "../interpolation.hpp"

namespace cppfrontier::flow {
namespace {

// The node of `text` where the mentions at tokens `first` and `second` part,
// with the indices of its children holding each, or a null node.
struct operands_split final {
    const expression* node = nullptr;
    std::size_t first = 0;
    std::size_t second = 0;
};

auto split_of(const expression_text& text, std::size_t first, std::size_t second)
    -> operands_split {
    for (const auto* node = &text.root;;) {
        const auto one = child_holding(*node, first);
        const auto other = child_holding(*node, second);
        if (!one || !other) return {};
        if (*one != *other) return {node, *one, *other};
        node = &node->children[*one];
    }
}

// The operator, `++` or `--`, whose whole operand is the mention at token
// `token` of `text`, or empty.
auto increment_of(const expression_text& text, std::size_t token) -> std::string_view {
    for (const auto* node = &text.root;;) {
        const auto index = child_holding(*node, token);
        if (!index) return {};
        const auto& child = node->children[*index];
        if (node->kind == expression_kind::postfix && child.first == token &&
            child.last == token + 1) {
            const auto& op = text.tokens[node->op].text;
            return op == "++" || op == "--" ? std::string_view{op} : std::string_view{};
        }
        node = &child;
    }
}

// The tokens [first, last) of the text at `prefix`, the token indices of a
// string and an interpolation's ordinal in it from the outermost text, as
// `mention::path`.
struct token_range final {
    std::vector<std::size_t> prefix;
    std::size_t first = 0;
    std::size_t last = 0;

    [[nodiscard]] auto contains(const std::vector<std::size_t>& path) const -> bool {
        return path.size() > prefix.size() &&
            std::equal(prefix.begin(), prefix.end(), path.begin()) &&
            path[prefix.size()] >= first && path[prefix.size()] < last;
    }
};

// The operands of the `?`s of `node`, in the order they are hoisted: those
// within an operand, and in the interpolations of a string, first.
auto question_operands(const expression_text& text, const expression& node,
                       const std::vector<std::size_t>& prefix,
                       std::vector<token_range>& result) -> void {
    for (const auto& child : node.children) question_operands(text, child, prefix, result);
    if (node.kind == expression_kind::literal) {
        for (auto index = node.first; index < node.last; ++index) {
            if (text.tokens[index].kind != expression_token_kind::string) continue;
            const auto nested = interpolated_expressions(text.tokens[index].text);
            for (auto ordinal = std::size_t{0}; ordinal < nested.size(); ++ordinal) {
                auto path = prefix;
                path.insert(path.end(), {index, ordinal});
                const auto parsed = parse_expression_text(nested[ordinal], text.grammar);
                question_operands(parsed, parsed.root, path, result);
            }
        }
    }
    if (node.kind == expression_kind::postfix && text.tokens[node.op].text == "?" &&
        !node.children.empty()) {
        result.push_back({prefix, node.children.front().first, node.children.front().last});
    }
}

}

auto is_short_circuit(const expression_text& text, const expression& node) -> bool {
    if (node.kind != expression_kind::binary || node.children.size() < 2) return false;
    const auto op = node.children.front().last;
    return op < text.tokens.size() &&
        (text.tokens[op].text == "&&" || text.tokens[op].text == "||");
}

auto child_holding(const expression& node, std::size_t token) -> std::optional<std::size_t> {
    // The children are ordered and do not overlap.
    const auto next = std::upper_bound(node.children.begin(), node.children.end(), token,
        [](std::size_t value, const expression& child) { return value < child.first; });
    if (next == node.children.begin() || token >= std::prev(next)->last) return std::nullopt;
    return static_cast<std::size_t>(std::prev(next) - node.children.begin());
}

auto locate_use(const expression_text& text, std::size_t token, local_use& use) -> void {
    for (const auto* parent = &text.root;;) {
        const auto index = child_holding(*parent, token);
        if (!index) break;
        const auto& child = parent->children[*index];
        if (parent->kind == expression_kind::inspect &&
            child.kind == expression_kind::alternative) {
            use.choices.emplace_back(parent, *index);
            use.in_values.push_back(token >= child.children.back().first);
        }
        else if (*index > 0 && is_short_circuit(text, *parent)) {
            use.choices.emplace_back(parent, *index);
            use.in_values.push_back(false);
        }
        if (parent->kind == expression_kind::comprehension && *index > 0) use.repeated = true;
        parent = &child;
    }
}

auto sequenced(const expression_text& text, const expression& node, std::size_t first,
               std::size_t second) -> bool {
    switch (node.kind) {
    case expression_kind::binary: {
        const auto op = binary_operator(text.tokens, node, 1);
        return first < second && (op == "<<" || op == ">>" || op == "&&" || op == "||");
    }
    case expression_kind::assignment:
        return first == 1 && second == 0;
    case expression_kind::group:
        return node.children.size() > 1 && first < second;
    case expression_kind::inspect:
        return first < second && first != 1 && second != 1;
    case expression_kind::alternative:
        return first < second;
    default:
        return false;
    }
}

auto evaluated_before(const expression_text& text, std::size_t first, std::size_t second)
    -> bool {
    const auto split = split_of(text, first, second);
    return split.node != nullptr && sequenced(text, *split.node, split.first, split.second);
}

auto read_before(const expression_text& text, std::size_t first, std::size_t second) -> bool {
    const auto split = split_of(text, first, second);
    if (split.node == nullptr || !sequenced(text, *split.node, split.first, split.second)) {
        return false;
    }
    if (split.node->kind == expression_kind::inspect && split.first == 0) {
        const auto& alternative = split.node->children[split.second];
        const auto parts = inspect_alternative_of(text.tokens, alternative);
        return second >= alternative.children.back().first &&
            parts.destructuring == nullptr && parts.binding == nullptr;
    }
    return is_short_circuit(text, *split.node) ||
        split.node->kind == expression_kind::inspect ||
        split.node->kind == expression_kind::alternative;
}

auto evaluates_out(const expression_text& text, const expression& node,
                   const std::vector<const local_use*>& outs, std::optional<bool> outcome)
    -> bool {
    if (outs.empty()) return false;
    auto operands = std::map<std::size_t, std::vector<const local_use*>>{};
    for (const auto* out : outs) {
        const auto index = child_holding(node, out->token);
        if (!index) return true;
        operands[*index].push_back(out);
    }
    if (node.kind == expression_kind::inspect) {
        auto every = true;
        for (auto index = std::size_t{0}; index < node.children.size() && every; ++index) {
            if (node.children[index].kind != expression_kind::alternative) continue;
            const auto found = operands.find(index);
            every = found != operands.end() &&
                evaluates_out(text, node.children[index], found->second, outcome);
        }
        if (every) return true;
    }
    for (const auto& [index, inside] : operands) {
        const auto& child = node.children[index];
        auto known = std::optional<bool>{};
        if (is_short_circuit(text, node)) {
            const auto conjunction = text.tokens[node.children.front().last].text == "&&";
            if (outcome == conjunction) known = outcome;
            else if (index > 0) continue;
        }
        else if (node.kind == expression_kind::inspect &&
                 child.kind == expression_kind::alternative) {
            continue;
        }
        else if (node.kind == expression_kind::alternative) {
            const auto parts = inspect_alternative_of(text.tokens, node);
            if (node.children.size() > 2 && index == 2) continue;
            if (&child == parts.guard) known = true;
            else if (&child == parts.value) known = outcome;
        }
        else if (outcome && node.kind == expression_kind::prefix) {
            known = outcome;
            for (auto op = node.first; op < child.first && known; ++op) {
                if (text.tokens[op].text == "!") known = !*known;
                else known.reset();
            }
        }
        else if ((node.kind == expression_kind::group ||
                  node.kind == expression_kind::sequence) && node.children.size() == 1) {
            known = outcome;
        }
        if (evaluates_out(text, child, inside, known)) return true;
    }
    return false;
}

auto outs_initialize_before(const expression_text& text, const std::vector<const local_use*>& outs,
                            std::size_t token) -> bool {
    for (const auto* node = &text.root;;) {
        const auto index = child_holding(*node, token);
        if (!index) return false;
        auto operands = std::map<std::size_t, std::vector<const local_use*>>{};
        for (const auto* out : outs) {
            const auto other = child_holding(*node, out->token);
            if (other && *other != *index) operands[*other].push_back(out);
        }
        for (const auto& [other, inside] : operands) {
            const auto& operand = node->children[other];
            if (!sequenced(text, *node, other, *index) ||
                (node->kind == expression_kind::inspect && other > 1) ||
                (node->kind == expression_kind::alternative && node->children.size() > 2 &&
                 other == 2)) {
                continue;
            }
            auto outcome = std::optional<bool>{};
            if (is_short_circuit(text, *node)) {
                outcome = text.tokens[node->children.front().last].text == "&&";
            }
            else if (node->kind == expression_kind::alternative &&
                     inspect_alternative_of(text.tokens, *node).guard == &operand) {
                outcome = true;
            }
            if (evaluates_out(text, operand, inside, outcome)) return true;
        }
        node = &node->children[*index];
    }
}

auto exclusive(const local_use& a, const local_use& b) -> bool {
    const auto depth = std::min(a.choices.size(), b.choices.size());
    for (auto index = std::size_t{0}; index < depth; ++index) {
        if (a.choices[index].first != b.choices[index].first) return false;
        if (a.choices[index].second != b.choices[index].second) {
            return a.choices[index].second < b.choices[index].second
                ? a.in_values[index] : b.in_values[index];
        }
    }
    return false;
}

auto repeated_out(const std::vector<local_use>& uses) -> const local_use* {
    for (auto later = std::size_t{0}; later < uses.size(); ++later) {
        if (uses[later].role != mention_role::out) continue;
        for (auto earlier = std::size_t{0}; earlier < later; ++earlier) {
            if (uses[earlier].role == mention_role::out && !exclusive(uses[earlier], uses[later])) {
                return &uses[later];
            }
        }
    }
    return nullptr;
}

auto unsequenced_increment(const expression_text& text, const std::vector<local_use>& uses)
    -> std::pair<const local_use*, std::string_view> {
    for (const auto& one : uses) {
        const auto op = one.path.size() == 1 ? increment_of(text, one.token) : std::string_view{};
        if (op.empty()) continue;
        for (const auto& other : uses) {
            if (&other == &one || exclusive(one, other) ||
                evaluated_before(text, one.token, other.token) ||
                evaluated_before(text, other.token, one.token)) {
                continue;
            }
            return {one.token < other.token ? &other : &one, op};
        }
    }
    return {};
}

auto evaluation_groups(const parsed_expression& text, local_uses uses,
                       bool try_operator) -> std::vector<local_uses> {
    auto operands = std::vector<token_range>{};
    if (try_operator) question_operands(text.tree(), text.tree().root, {}, operands);
    if (operands.empty()) return {std::move(uses)};
    auto result = std::vector<local_uses>(operands.size() + 1);
    for (const auto& [entry, list] : uses) {
        for (const auto& use : list) {
            const auto operand = std::find_if(operands.begin(), operands.end(),
                [&](const auto& range) { return range.contains(use.path); });
            result[static_cast<std::size_t>(operand - operands.begin())][entry].push_back(use);
        }
    }
    return result;
}

auto is_endless(const statement& statement, const statement::loop_form& loop) -> bool {
    const auto& condition = loop.condition.tree().tokens;
    const auto middle = condition.size() / 2;
    auto endless = statement.kind != statement_kind::for_statement &&
        condition.size() % 2 == 1 && condition[middle].text == "true";
    for (auto at = std::size_t{0}; endless && at < middle; ++at) {
        endless = condition[at].text == "(" && condition[condition.size() - 1 - at].text == ")";
    }
    return endless;
}

auto token_span(const parsed_expression& text, std::size_t token, source_span fallback)
    -> source_span {
    const auto begin = text.position_of(token);
    if (!begin) return fallback;
    auto end = *begin;
    end.column += static_cast<std::uint32_t>(text.tree().tokens[token].text.size());
    return {*begin, end};
}

auto interpolated_span(const parsed_expression& text, const std::vector<std::size_t>& path)
    -> std::optional<source_span> {
    const auto& tokens = text.tree().tokens;
    if (path.size() < 3 || path.front() >= tokens.size() ||
        tokens[path.front()].kind != expression_token_kind::string) {
        return std::nullopt;
    }
    const auto begin = text.position_of(path.front());
    const auto& literal = tokens[path.front()].text;
    auto found = interpolated_path_offset(literal, std::span{path}.subspan(1));
    // A literal that names function expressions or captures is written otherwise.
    const auto* rewritten = text.rewritten(path.front());
    const auto& written = rewritten != nullptr ? rewritten->written : literal;
    if (found && written != literal) {
        const auto at = detail::written_offset(written, literal, found->first);
        if (at) found->first = *at;
        else found.reset();
    }
    if (!begin || !found) return std::nullopt;
    auto result = source_span{*begin, *begin};
    for (const auto value : std::string_view{written}.substr(0, found->first)) {
        result.begin.column = value == '\n' ? 1 : result.begin.column + 1;
        if (value == '\n') ++result.begin.line;
    }
    result.end = result.begin;
    result.end.column += static_cast<std::uint32_t>(found->second);
    return result;
}

auto local_use::where() const -> std::optional<source_span> {
    return interpolated != nullptr ? interpolated_span(*interpolated, path) : span;
}

}
