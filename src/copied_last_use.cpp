#include "copied_last_use.hpp"

#include "mentions.hpp"
#include "source_nodes.hpp"

#include <algorithm>

namespace cppfrontier::safety_detail {

namespace {

// The nodes of `text` that hold token `token`, outermost first.
auto nodes_at(const expression_text& text, std::size_t token) -> std::vector<const expression*> {
    auto result = std::vector<const expression*>{&text.root};
    while (const auto next = flow::child_holding(*result.back(), token)) {
        result.push_back(&result.back()->children[*next]);
    }
    return result;
}

// Whether `x` in `parent` needs parentheses to become `(move x)`: the
// operand of an operator, as in `x + y`, or the object of a call, `x.f()`.
auto needs_group(const expression_text& text, const expression& parent) -> bool {
    switch (parent.kind) {
    case expression_kind::binary:
    case expression_kind::prefix:
    case expression_kind::postfix:
    case expression_kind::subscript:
    case expression_kind::member:
    case expression_kind::is_as: return true;
    case expression_kind::group: return false;
    default: return text.tokens[parent.first].text == "$";
    }
}

}

auto copied_last_uses::place::overlaps(const place& other) const -> bool {
    const auto shared = std::min(members.size(), other.members.size());
    return entry == other.entry && std::equal(members.begin(), members.begin() + static_cast<std::ptrdiff_t>(shared),
                                              other.members.begin());
}

auto copied_last_uses::place::spelled() const -> std::string {
    auto result = entry->name;
    for (const auto& member : members) result += "." + member;
    return result;
}

auto copied_last_uses::follow(const ir_declaration& function) -> void {
    const auto point = scopes_.inside(function.symbol);
    for (const auto& contract : function.contracts) {
        if (!contract.is_post || contract.is_unevaluated()) continue;
        const auto group = contract.group_expression();
        auto texts = std::vector<const parsed_expression*>{&contract.condition, &contract.message, &group};
        for (const auto& flag : contract.flags) texts.push_back(&flag);
        for (const auto* text : texts) {
            for_each_mention(text->tree(), scopes_, [&](const mention& value) {
                read_on_return_.insert(typed_detail::name_at(names_, scopes_, *value.text, value.token, point));
            }, &expressions_);
        }
    }
}

auto copied_last_uses::movable(const scope_model::entry& entry) const -> bool {
    if (entry.is_static_or_alias || entry.is_expression_binding || read_on_return_.contains(&entry)) return false;
    const auto* form = entry.declaring_statement == nullptr ? nullptr
        : std::get_if<statement::declaration_form>(&entry.declaring_statement->form);
    return form == nullptr || !form->declaration || !form->declaration->is_named_return;
}

auto copied_last_uses::place_of(const mention& value, const scope_model::entry& entry) const -> place {
    const auto& text = *value.text;
    const auto nodes = nodes_at(text, value.token);
    auto result = place{&entry, {}, &text, value.token, false};
    for (auto at = nodes.size() - 1; at > 0; --at) {
        const auto& parent = *nodes[at - 1];
        const auto calls = at > 1 && nodes[at - 2]->kind == expression_kind::call &&
            &nodes[at - 2]->children.front() == &parent;
        if (parent.kind != expression_kind::member || text.tokens[parent.op].text != "." ||
            &parent.children.front() != nodes[at] || !is_single_name(parent.children[1]) || calls) {
            result.grouped = needs_group(text, parent);
            break;
        }
        result.last = parent.children[1].first;
        result.members.push_back(text.tokens[result.last].text);
    }
    return result;
}

auto copied_last_uses::read(const parsed_expression& text, scope_point point, bool contract, const referred& refers,
                            pending& values) -> void {
    const auto& tree = text.tree();
    struct candidate final {
        std::size_t index;
        flow::local_use where;
    };
    auto uses = std::vector<use>{};
    auto candidates = std::vector<candidate>{};
    for_each_mention(tree, scopes_, [&](const mention& value) {
        if (value.compile_time || value.function_name) return;
        const auto* entry = typed_detail::name_at(names_, scopes_, *value.text, value.token, point);
        if (entry == nullptr) return;
        const auto into = refers(*entry);
        if (!into) return;
        auto where = flow::local_use{value.role, value.path.front()};
        flow::locate_use(tree, where.token, where);
        const auto part = place_of(value, *entry);
        uses.push_back({part, where});
        // Assigning a local that refers into another reads nothing of that one.
        if (value.role != mention_role::assigned) {
            for (const auto* object : *into) uses.push_back({{object, {}, nullptr, 0, false}, where, true});
        }
        if (contract || value.role != mention_role::read || value.operand || value.expanded || where.repeated ||
            !movable(*entry)) {
            return;
        }
        const auto name = expression_node(*value.text, part.last, part.last + 1, node_kind::name);
        const auto kind = name ? code_.known().unmoved(*name, code_.context()) : unmoved_argument::none;
        if (kind == unmoved_argument::none) return;
        const auto [found, added] = known_.try_emplace({value.text, value.token}, arguments_.size());
        if (added) {
            auto at = name->span;
            if (const auto begin = value.text->position_of(value.token)) at.begin = *begin;
            arguments_.push_back({entry, part, kind, value.capture, at});
        }
        candidates.push_back({found->second, where});
    }, &expressions_);
    // What the text reads of the arguments before it.
    std::erase_if(values, [&](std::size_t index) {
        auto& before = arguments_[index];
        auto replaced = false;
        for (const auto& each : uses) {
            if (!each.part.overlaps(before.part)) continue;
            const auto whole = each.where.role == mention_role::assigned || each.where.role == mention_role::out;
            if (!whole) before.read_later = true;
            else if (each.where.choices.empty()) replaced = true;
        }
        return before.read_later || replaced;
    });
    // An argument is not the last use when another use in the text may come after it.
    for (const auto& each : candidates) {
        const auto& part = arguments_[each.index].part;
        const auto later = [&](const use& other) {
            if (!other.part.overlaps(part) || (other.part.text == part.text && other.part.last == part.last)) return false;
            return other.where.token == each.where.token ||
                (!flow::exclusive(other.where, each.where) &&
                 !flow::read_before(tree, other.where.token, each.where.token));
        };
        auto replaced = false;
        auto reads = false;
        for (const auto& other : uses) {
            if (!later(other)) continue;
            // `x = f(x)` gives `x` its new value after the call.
            if (other.where.role == mention_role::assigned) replaced = true;
            else reads = true;
        }
        if (reads) arguments_[each.index].read_later = true;
        else if (!replaced) join(values, {each.index});
    }
}

auto copied_last_uses::read(const scope_model::entry& entry, pending& values) -> void {
    std::erase_if(values, [&](std::size_t index) {
        if (arguments_[index].entry == &entry) arguments_[index].read_later = true;
        return arguments_[index].read_later;
    });
}

auto copied_last_uses::join(pending& values, const pending& other) -> void {
    auto result = pending{};
    std::ranges::set_union(values, other, std::back_inserter(result));
    values = std::move(result);
}

auto copied_last_uses::report(std::vector<diagnostic>& diagnostics) const -> void {
    for (const auto& value : arguments_) {
        if (value.read_later) continue;
        const auto name = value.part.spelled();
        const auto* parameter = value.entry->declared_parameter;
        const auto keyword = std::string{parameter != nullptr && parameter->passing == passing_style::forward
                                             ? "forward " : "move "};
        const auto marked = [&](std::string_view with) {
            const auto written = std::string{with} + name;
            return "'" + (value.capture != nullptr ? "(" + written + ")$" : value.part.grouped ? "(" + written + ")" : written) + "'";
        };
        auto message = value.kind == unmoved_argument::copied
            ? "'" + name + "' is copied at its last use - write " + marked(keyword) + " to move it, or " +
                marked("copy ") + " if a copy is meant"
            : "this last use of '" + name + "' does not call the overload that takes it moved - write " +
                marked(keyword) + " to call that one, or " + marked("copy ") + " if a copy is meant";
        if (value.capture != nullptr && value.capture->repeated) message += ", at each mention of the capture";
        diagnostics.push_back({std::string{copied_last_use_code}, diagnostic_severity::warning, value.at, message});
    }
}

}
