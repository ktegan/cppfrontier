#include "assignment_index.hpp"
#include "dangling.hpp"

#include "../expression_queries.hpp"

#include <algorithm>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>

namespace cppfrontier::safety_detail {

assignment_index::assignment_index(const ir_program& program, const scope_model& scopes,
                                   const known_callees& callees, const holder_types& types)
    : program_{program}, scopes_{scopes}, callees_{callees}, holder_types_{types} {
    for (const auto* declarations : {&program.declarations, &program.included}) {
        ir_detail::visit_declarations(*declarations, [&](const ir_declaration& value) {
            if (value.kind == declaration_kind::function && returns_reference(value)) {
                reference_returns_.insert(value.name);
            }
        });
    }
    // The assignments `x = value;` to each local or statement parameter,
    // or to a member or element of one, `x.m = value;`, `x[i] = value;` or
    // `x.at(i) = value;`, or through `std::tie(x, y) = value;`, in an
    // expression statement or a loop's `next` clause.
    auto bodies = std::set<const function_body*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
        if (!value.function_statements ||
            !bodies.insert(value.function_statements.get()).second) {
            return;
        }
        ir_detail::visit_statements(value.function_statements->statements,
                                    [&](const statement& item) {
            const auto* form = std::get_if<statement::expression_form>(&item.form);
            const auto* loop = std::get_if<statement::loop_form>(&item.form);
            const auto* text = form != nullptr && item.kind == statement_kind::expression
                ? &form->text : loop != nullptr ? &loop->next : nullptr;
            if (text == nullptr || text->empty()) return;
            const auto& tree = text->tree();
            const auto* listed = whole_expression(tree);
            if (listed == nullptr) return;
            // Each item of a `next` list `(a = x, i++)`.
            auto items = std::vector<const expression*>{listed};
            if (loop != nullptr && listed->kind == expression_kind::group &&
                listed->children.size() > 1) {
                items.clear();
                for (const auto& child : listed->children) {
                    items.push_back(&ungrouped(tree.tokens, child));
                }
            }
            for (const auto* whole : items) index_assignment(tree, *whole, scopes.at(item));
        });
    });
    index_insertions(program);
    index_out_arguments(program);
    index_subscripts(program);
    index_closure_calls(program);
    index_element_writes();
    index_aliases();
}

auto assignment_index::of(const scope_entry& entry) const -> std::span<const assigned_value> {
    const auto found = assignments_.find(&entry);
    if (found == assignments_.end()) return {};
    return found->second;
}

auto assignment_index::index_assignment(const expression_text& tree, const expression& whole,
                                        scope_point point) -> void {
    if (whole.kind != expression_kind::assignment || whole.children.size() != 2) return;
    const auto& assigned_part = whole.children.front();
    const auto& assigned = ungrouped(tree.tokens, whole.children.back());
    if (assigned_part.kind == expression_kind::call &&
        name_spelling(tree, assigned_part.children.front()) == "std::tie") {
        for (const auto& tied : element_parts(assigned_part)) {
            const auto& name = ungrouped(tree.tokens, tied);
            if (const auto* target = part_owner(tree, name, point)) {
                assignments_[target].push_back(
                    {&tree, &assigned, point, !is_single_name(name), false, false, false,
                     &name});
            }
        }
        return;
    }
    const auto part = !is_single_name(assigned_part);
    const auto* target = part_owner(tree, assigned_part, point);
    const auto* holder = element_holder(tree, assigned_part, point);
    // A compound assignment to a number or pointer, `n += k;`,
    // makes it refer to nothing.
    const auto arithmetic = [&] {
        const auto type = callees_.types().type_of(tree, assigned_part, point);
        return type && (pointer_depth(type->type) > 0 ||
                        type->type.core().kind == type_kind::fundamental);
    };
    if ((target != nullptr || holder != nullptr) &&
        (tree.tokens[whole.op].text == "=" || !arithmetic())) {
        // `h.v = s;` for a member `v` of a referring type.
        const auto type = part
            ? callees_.types().type_of(tree, whole.children.front(), point)
            : std::nullopt;
        assign(target, holder,
               {&tree, &assigned, point, part, false,
                type && holder_types_.is_holder_type(type->type, type->point), part && holder_types_.observes(type),
                part ? &assigned_part : nullptr});
    }
}

auto assignment_index::moves_ownership(const expression_text& tree, const expression& value,
                                       scope_point point, bool unique_only) const -> bool {
    if (!is_single_name(value)) return false;
    const auto* target = scopes_.lookup(tree.tokens[value.first].text, point);
    const auto type = target != nullptr ? holder_types_.declared_type_of(*target) : std::nullopt;
    if (!type) return false;
    const auto named = unaliased(type->type, scopes_, type->point);
    const auto& core = named.core();
    return core.kind == type_kind::name && pointer_depth(named) == 0 &&
        core.components.size() == 2 && core.components.front().identifier == "std" &&
        (core.components.back().identifier == "unique_ptr" ||
         (!unique_only && core.components.back().identifier == "shared_ptr"));
}

auto assignment_index::made_by_call(const expression_text& tree, const expression& value,
                                    scope_point point) const -> bool {
    const auto* named = is_single_name(value)
        ? scopes_.lookup(tree.tokens[value.first].text, point) : nullptr;
    if (named == nullptr || named->kind != scope_model::entry_kind::object ||
        callees_.types().type_of(*named)) {
        return false;
    }
    const auto* source = copied_local(*named);
    const auto from = callees_.types().initializer_of(source != nullptr ? *source : *named);
    const auto* whole = from && from->text != nullptr ? whole_expression(from->text->tree())
                                                      : nullptr;
    return whole != nullptr &&
        ungrouped(from->text->tree().tokens, *whole).kind == expression_kind::call;
}

template<class Visit>
auto assignment_index::visit_statement_texts(const ir_program& program, const Visit& visit) const -> void {
    auto bodies = std::set<const function_body*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
        if (!value.function_statements ||
            !bodies.insert(value.function_statements.get()).second) {
            return;
        }
        ir_detail::visit_statements(value.function_statements->statements,
                                    [&](const statement& item) {
            const auto point = scopes_.at(item);
            std::visit([&](const auto& form) {
                using form_type = std::remove_cvref_t<decltype(form)>;
                if constexpr (std::is_same_v<form_type, statement::expression_form>) {
                    visit(form.text, point);
                }
                else if constexpr (std::is_same_v<form_type, statement::declaration_form>) {
                    if (form.declaration) visit(form.declaration->initializer, point);
                }
                else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
                    visit(form.initializer, point);
                }
                else if constexpr (std::is_same_v<form_type, statement::if_form>) {
                    visit(form.condition, point);
                }
                else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
                    visit(form.condition, point);
                    visit(form.next, point);
                }
                else if constexpr (std::is_same_v<form_type, statement::block_form>) {
                    for (const auto& parameter : form.parameters) {
                        visit(parameter.initializer, scopes_.at(parameter));
                    }
                }
                else if constexpr (std::is_same_v<form_type, statement::contract_form>) {
                    for (const auto& flag : form.flags) visit(flag, point);
                    visit(form.condition, point);
                    visit(form.message, point);
                }
            }, item.form);
        });
    });
}

auto assignment_index::index_out_arguments(const ir_program& program) -> void {
    visit_statement_texts(program, [&](const parsed_expression& text, scope_point point) {
        index_part_receivers(text.tree(), point);
        index_applied_ties(text.tree(), point);
        for_each_mention(text.tree(), scopes_, [&](const mention& value) {
            // An interpolation's text lives only while it is walked.
            if (value.text != &text.tree() ||
                (value.role != mention_role::out && value.role != mention_role::read)) {
                return;
            }
            // A range `for` parameter that aliases a local (`aliased_local`)
            // has no declaring statement.
            const auto* target = scopes_.lookup(value.name(), point);
            if (target == nullptr ||
                (target->declaring_statement == nullptr && aliased_local(*target) == nullptr)) {
                return;
            }
            const auto& tree = *value.text;
            const auto* call = value.role == mention_role::out
                ? out_call(tree, tree.root, value.token) : value.call;
            if (call == nullptr) return;
            const auto operation = call->kind == expression_kind::binary ||
                call->kind == expression_kind::subscript;
            if (call->kind != expression_kind::call && !operation) return;
            if (operation && value.role != mention_role::read) return;
            if (value.role == mention_role::read) {
                // A local not known to own its data that a candidate,
                // or an unseen function, may take `inout`, or write
                // through (`writes_through`), may be set, as
                // `std::regex_search(s, m, re)` sets the result `m`, or
                // keep in it what the other arguments refer to, as
                // `bus.add(:() = s&$*.size())` may in a `std::function`
                // member; `refers_through` says which, as for an insertion.
                // `std::swap(a, b)` sets both.
                const auto candidates = callees_.candidates(value, point);
                const auto type = callees_.types().type_of(*target);
                if (!((!operation && (candidates.unseen_function || candidates.cpp1_named ||
                                      candidates.functions.empty())) ||
                      candidates.any_binds(value.argument, writes_through) ||
                      swaps(tree, *call) ||
                      pointer_call_writes(tree, *call, value.argument, point) ||
                      cpp1_call_writes(tree, *call, value.argument, point) ||
                      (type && known_types::is_standard_match(
                                   unaliased(type->type, scopes_, type->point)) &&
                       sets_match(tree, *call)))) {
                    return;
                }
            }
            // A `std::span` local passed so its elements may be written
            // writes into what it views (`pointed_local`), `fill(sp, s)`.
            const auto* viewed = value.role == mention_role::read &&
                    mutable_span(*target)
                ? pointed_local(*target) : nullptr;
            const auto assign_value = [&](const expression& assigned) {
                assignments_[target].push_back({&tree, &assigned, point, false, true});
                if (viewed != nullptr) {
                    assignments_[viewed].push_back({&tree, &assigned, point, false, true});
                }
            };
            if (operation) {
                const auto operands = call->kind == expression_kind::binary
                    ? std::min<std::size_t>(call->children.size(), 2) : call->children.size();
                for (auto index = std::size_t{0}; index < operands; ++index) {
                    if (index == value.argument) continue;
                    assign_value(ungrouped(tree.tokens, call->children[index]));
                }
                return;
            }
            const auto other = [&](const expression& argument) {
                return value.token < argument.first || value.token >= argument.last;
            };
            const auto& callee = call->children.front();
            if (callee.kind == expression_kind::member && callee.children.size() == 2 &&
                other(callee.children.front())) {
                assign_value(callee.children.front());
            }
            for (auto index = std::size_t{1}; index < call->children.size(); ++index) {
                const auto& argument = call->children[index];
                if (!other(argument)) continue;
                assign_value(ungrouped(tree.tokens, argument));
            }
        }, &program_.function_expressions);
    });
}

auto assignment_index::index_applied_ties(const expression_text& tree, scope_point point) -> void {
    const auto visit = [&](const auto& self, const expression& node) -> void {
        for (const auto& child : node.children) self(self, child);
        if (std_function_name(tree, node, point) != "apply" || node.children.size() != 3) {
            return;
        }
        const auto& tie = ungrouped(tree.tokens, node.children[2]);
        if (std_function_name(tree, tie, point) != "tie") return;
        auto applied = node;
        applied.children = {ungrouped(tree.tokens, node.children[1])};
        applied.children.insert(applied.children.end(), tie.children.begin() + 1,
                                tie.children.end());
        const auto candidates = callees_.types().callees(tree, applied, point);
        for (auto index = std::size_t{1}; index < tie.children.size(); ++index) {
            const auto& element = ungrouped(tree.tokens, tie.children[index]);
            const auto* owner = part_owner(tree, element, point);
            const auto* holder = element_holder(tree, element, point);
            if (owner == nullptr && holder == nullptr) continue;
            const auto inout = candidates.any_binds(index, writes_through);
            if (!(inout || candidates.unseen_function || candidates.cpp1_named ||
                  candidates.functions.empty())) {
                continue;
            }
            const auto whole = is_single_name(element);
            const auto observing = holder_types_.observes(callees_.types().type_of(tree, element, point));
            for (auto other = std::size_t{1}; other < tie.children.size(); ++other) {
                if (other == index) continue;
                const auto& value = ungrouped(tree.tokens, tie.children[other]);
                assign(owner, holder,
                       {&tree, &value, point, !whole, true, false, observing,
                        whole ? nullptr : &element});
            }
        }
    };
    visit(visit, tree.root);
}

auto assignment_index::index_part_receivers(const expression_text& tree, scope_point point) -> void {
    // The captures of the function expressions in `tree`, found once.
    auto tree_captures = std::optional<std::vector<closure_capture>>{};
    const auto visit = [&](const auto& self, const expression& node) -> void {
        for (const auto& child : node.children) self(self, child);
        if (node.kind != expression_kind::call || tree.tokens[node.op].text != "(") return;
        const auto& callee = node.children.front();
        const auto* receiver = callee.kind == expression_kind::member &&
                tree.tokens[callee.op].text == "." && callee.children.size() == 2
            ? &ungrouped(tree.tokens, callee.children.front()) : nullptr;
        auto candidates = std::optional<call_candidates>{};
        // The part passed as argument `index`, the receiver being 0, `out`
        // with `out`.
        const auto passes = [&](const expression& part, std::size_t index, bool out) {
            if (is_single_name(part)) return;
            const auto* owner = part_owner(tree, part, point);
            const auto* holder = element_holder(tree, part, point);
            if (owner == nullptr && holder == nullptr) return;
            if (!candidates) candidates = callees_.types().callees(tree, node, point);
            // A member call that may take an unseen function, on what a
            // held pointer or wrapper points to, `v[0]*.add(s)`, may write into it.
            const auto inout = out || (index == 0 && holder != nullptr &&
                                       candidates->unseen_function) ||
                candidates->any_binds(index, writes_through) ||
                pointer_call_writes(tree, node, index, point) ||
                cpp1_call_writes(tree, node, index, point);
            const auto observing = holder_types_.observes(callees_.types().type_of(tree, part, point));
            if (!(candidates->unseen_function || candidates->cpp1_named ||
                  candidates->functions.empty() || inout || swaps(tree, node))) {
                return;
            }
            const auto other = [&](const expression& value) {
                return &value != &part && !(part.first >= value.first && part.last <= value.last);
            };
            if (receiver != nullptr && other(*receiver)) {
                assign(owner, holder,
                       {&tree, receiver, point, true, true, false, observing, &part});
            }
            for (auto argument = std::size_t{1}; argument < node.children.size(); ++argument) {
                const auto& value = ungrouped(tree.tokens, node.children[argument]);
                if (other(value)) {
                    assign(owner, holder,
                           {&tree, &value, point, true, true, false, observing, &part});
                }
            }
        };
        // An argument `iterator` that iterates or inserts into `object`, a
        // local or a part of one that may refer, `views.begin()` or
        // `std::back_inserter(views)`, through which the call may write.
        const auto writes = [&](const expression& object, const expression& iterator) {
            const auto* owner = part_owner(tree, object, point);
            if (owner == nullptr) return;
            for (auto argument = std::size_t{1}; argument < node.children.size(); ++argument) {
                const auto& value = ungrouped(tree.tokens, node.children[argument]);
                if (&value != &iterator) {
                    assignments_[owner].push_back(
                        {&tree, &value, point, true, true, false, false, &object});
                }
            }
        };
        // A receiver or argument `value` that is the address of a part of
        // a local, `add(reg&, s)`, or a local whose whole initializer is
        // one, `add(p, s)` for `p := reg&;` or `h.add(s)` for
        // `h: handle = (reg&);`, through which the call may write into
        // that local whatever the passing, or else an argument that holds
        // pointers or `std::reference_wrapper`s (`holds_pointers`),
        // `add(v[0], s)` or `std::ranges::for_each(v, f)`, through which
        // it may write into what they point to (`pointer_holder`).
        // An argument `value` that is a function expression or a binder,
        // or a local initialized with one, whose captures give it access to other
        // locals (`captured_locals`), `run(:() = b&$*.add(s&$*))` or
        // `run(f, s)` for `f := :(x) = b&$*.add(x);`, which the call may
        // call: as a call of that local does, it may write into them,
        // and through the pointers they hold, its other captures and the
        // call's other arguments.
        const auto closure_argument = [&](const expression& value) {
            const auto* entry = is_single_name(value)
                ? scopes_.lookup(tree.tokens[value.first].text, point) : nullptr;
            if (entry != nullptr && entry->kind != scope_model::entry_kind::object) return;
            auto found = entry != nullptr ? local_captures_.find(entry) : local_captures_.end();
            if (entry != nullptr && found == local_captures_.end()) {
                found = local_captures_.emplace(entry, captured_locals(*entry)).first;
            }
            if (entry == nullptr && !tree_captures) {
                tree_captures = closure_captures(tree, {0, tree.tokens.size()}, point, nullptr);
            }
            auto captures = entry != nullptr ? found->second : std::vector<closure_capture>{};
            if (entry == nullptr) {
                std::ranges::copy_if(*tree_captures, std::back_inserter(captures),
                                     [&](const closure_capture& capture) {
                    return capture.at >= value.first && capture.at < value.last;
                });
                bound_captures(tree, value, point, nullptr, captures);
            }
            for (const auto& capture : captures) {
                const auto* owner = capture.owner;
                if (owner == nullptr) continue;
                // A captured local that may hold pointers is written through them too.
                const auto type = callees_.types().type_of(*owner);
                const auto* holder = !type || holder_types_.holds_pointers(type->type, type->point)
                    ? owner : nullptr;
                const auto add = [&](const assigned_value& assigned) {
                    assign(owner, owner, assigned);
                    if (holder != nullptr) element_writes_[holder].push_back(assigned);
                };
                for (auto argument = std::size_t{1}; argument < node.children.size(); ++argument) {
                    const auto& other = ungrouped(tree.tokens, node.children[argument]);
                    if (&other != &value) add({&tree, &other, point, true, true});
                }
                for (const auto& other : captures) {
                    if (other.owner != owner) add({other.tree, other.value, other.point, true});
                }
            }
        };
        const auto points = [&](const expression& value) {
            const auto* owner = static_cast<const scope_entry*>(nullptr);
            const auto* holder = static_cast<const scope_entry*>(nullptr);
            if (value.kind == expression_kind::postfix && tree.tokens[value.op].text == "&") {
                owner = part_owner(tree, value.children.front(), point);
            }
            else if (is_single_name(value)) {
                const auto* entry = scopes_.lookup(tree.tokens[value.first].text, point);
                owner = entry != nullptr ? pointed_local(*entry) : nullptr;
            }
            if (owner == nullptr && &value != receiver) {
                const auto type = callees_.types().type_of(tree, value, point);
                if (!type || holder_types_.holds_pointers(type->type, type->point)) {
                    holder = pointer_holder(tree, value, point);
                }
            }
            if (owner == nullptr) closure_argument(value);
            if (owner == nullptr && holder == nullptr) return;
            if (receiver != nullptr && receiver != &value) {
                assign(owner, holder, {&tree, receiver, point, true, true});
            }
            for (auto argument = std::size_t{1}; argument < node.children.size(); ++argument) {
                const auto& other = ungrouped(tree.tokens, node.children[argument]);
                if (&other != &value) assign(owner, holder, {&tree, &other, point, true, true});
            }
        };
        if (receiver != nullptr) {
            passes(*receiver, 0, false);
            points(*receiver);
        }
        // An algorithm of `std::ranges` may write through a range as
        // through its iterators, `std::ranges::fill(views, s)`.
        const auto spelling = name_spelling(tree, callee);
        const auto ranges_algorithm = spelling.starts_with("std::ranges::") &&
            !spelling.starts_with("std::ranges::views::");
        for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
            const auto& argument = node.children[index];
            if (argument.kind == expression_kind::argument) {
                if (tree.tokens[argument.op].text == "out") {
                    passes(ungrouped(tree.tokens, argument.children.front()), index, true);
                }
            }
            else {
                const auto& value = ungrouped(tree.tokens, argument);
                passes(value, index, false);
                points(value);
                if (const auto* object = iterated_object(tree, value)) writes(*object, value);
                else if (ranges_algorithm) writes(value, value);
            }
        }
    };
    visit(visit, tree.root);
}

auto assignment_index::sets_match(const expression_text& tree, const expression& call)
    -> bool {
    const auto& callee = call.children.front();
    if (callee.kind != expression_kind::name) return false;
    const auto type = parse_type(tree.tokens, callee.first, callee.last);
    const auto& names = type.core().components;
    return type.core().kind == type_kind::name && names.size() == 2 &&
        names[0].identifier == "std" &&
        (names[1].identifier == "regex_search" || names[1].identifier == "regex_match");
}

auto assignment_index::swaps(const expression_text& tree, const expression& call) -> bool {
    const auto& callee = call.children.front();
    if (callee.kind == expression_kind::member && callee.children.size() == 2 &&
        tree.tokens[callee.op].text == "." && is_single_name(callee.children.back())) {
        return tree.tokens[callee.children.back().first].text == "swap";
    }
    if (callee.kind != expression_kind::name) return false;
    const auto type = parse_type(tree.tokens, callee.first, callee.last);
    const auto& names = type.core().components;
    return type.core().kind == type_kind::name && names.front().identifier == "std" &&
        ((names.size() == 2 &&
          (names[1].identifier == "swap" || names[1].identifier == "exchange")) ||
         (names.size() == 3 && names[1].identifier == "ranges" &&
          names[2].identifier == "swap"));
}

auto assignment_index::out_call(const expression_text& tree, const expression& node,
                                std::size_t token) -> const expression* {
    if (token < node.first || token >= node.last) return nullptr;
    if (node.kind == expression_kind::call) {
        for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
            const auto& argument = node.children[index];
            if (argument.kind == expression_kind::argument &&
                tree.tokens[argument.op].text == "out" && argument.first <= token &&
                token < argument.last && argument.children.front().first == token) {
                return &node;
            }
        }
    }
    for (const auto& child : node.children) {
        if (const auto* found = out_call(tree, child, token)) return found;
    }
    return nullptr;
}

auto assignment_index::std_element_argument(const expression_text& tree, const expression& node,
                                            scope_point point, std::string_view function) const
    -> const expression* {
    if (node.kind != expression_kind::call || tree.tokens[node.op].text != "(" ||
        node.children.size() != 2 || node.children.front().kind != expression_kind::name ||
        scopes_.lookup("std", point) != nullptr) {
        return nullptr;
    }
    const auto& callee = node.children.front();
    const auto written =
        in_std(parse_type(tree.tokens, callee.first, callee.last), scopes_, point);
    const auto& names = written.components;
    return written.kind == type_kind::name && names.size() == 2 &&
            names[0].identifier == "std" && names[1].identifier == function &&
            names[1].arguments.size() == 1
        ? &ungrouped(tree.tokens, node.children[1]) : nullptr;
}

auto assignment_index::element_call_object(const expression_text& tree, const expression& node,
                                           scope_point point) const -> const expression* {
    if (node.kind != expression_kind::call || tree.tokens[node.op].text != "(") return nullptr;
    const auto& callee = node.children.front();
    if (callee.kind == expression_kind::name) {
        return std_element_argument(tree, node, point, "get");
    }
    if (callee.kind != expression_kind::member || tree.tokens[callee.op].text != "." ||
        callee.children.size() != 2 || !is_single_name(callee.children.back())) {
        return nullptr;
    }
    const auto& name = tree.tokens[callee.children.back().first].text;
    return name == "at" || name == "front" || name == "back" || name == "value" ||
            name == "emplace_back" || name == "emplace_front"
        ? &callee.children.front() : nullptr;
}

auto assignment_index::returns_reference(const ir_declaration& function) const -> bool {
    return function.deduction == return_deduction::by_forwarding ||
        function.deduction == return_deduction::by_forwarding_ref ||
        function.deduction == return_deduction::by_forwarding_typed ||
        is_reference_type(function.type, scopes_, scopes_.inside(function.symbol));
}

auto assignment_index::cpp1_call_writes(const expression_text& tree, const expression& call,
                                        std::size_t argument, scope_point point,
                                        bool every) const -> bool {
    if (call.kind != expression_kind::call || tree.tokens[call.op].text != "(") return false;
    const auto& callee = ungrouped(tree.tokens, call.children.front());
    const auto ufcs = callee.kind == expression_kind::member &&
        tree.tokens[callee.op].text == "." && callee.children.size() == 2;
    if (!ufcs && argument == 0) return false;
    const auto name = name_spelling(tree, ufcs ? callee.children.back() : callee);
    const auto index = ufcs ? argument : argument - 1;
    if (name.empty()) return false;
    auto members = std::vector<const cpp1_model::declaration::member_function*>{};
    if (const auto* type = ufcs && program_.cpp1.holds(name)
            ? holder_types_.receiver_cpp1_class(tree, callee.children.front(), point) : nullptr) {
        for (const auto& function : type->functions) {
            if (function.name == name) members.push_back(&function);
        }
    }
    const auto member_writes = [&](const cpp1_model::declaration::member_function* function) {
        return argument != 0 &&
            std::ranges::find(function->writable, argument - 1) != function->writable.end();
    };
    const auto found = scopes_.lookup_cpp1(name, point);
    const auto writes = [&](const scope_entry* entry) {
        return entry->cpp1->kind == cpp1_model::declaration_kind::function &&
            std::ranges::find(entry->cpp1->writable, index) != entry->cpp1->writable.end();
    };
    if (every && !members.empty()) return std::ranges::all_of(members, member_writes);
    return every ? !found.empty() && std::ranges::all_of(found, writes)
                 : std::ranges::any_of(members, member_writes) ||
            std::ranges::any_of(found, writes);
}

auto assignment_index::pointer_call_writes(const expression_text& tree, const expression& call,
                                           std::size_t argument, scope_point point) const
    -> bool {
    if (call.kind != expression_kind::call || tree.tokens[call.op].text != "(" ||
        argument == 0) {
        return false;
    }
    const auto& callee = ungrouped(tree.tokens, call.children.front());
    const auto* entry = is_single_name(callee)
        ? scopes_.lookup(tree.tokens[callee.first].text, point) : nullptr;
    const auto type = entry != nullptr ? callees_.types().type_of(*entry) : std::nullopt;
    if (!type) return false;
    const auto named = unaliased(type->type, scopes_, type->point);
    const auto* function = &named;
    while ((function->kind == type_kind::pointer || function->kind == type_kind::constant) &&
           !function->children.empty()) {
        function = &function->children.front();
    }
    if (function->kind != type_kind::function || argument > function->parameters.size()) {
        return false;
    }
    const auto passing = function->parameters[argument - 1].passing;
    return passing == passing_style::inout || passing == passing_style::forward;
}

auto assignment_index::forwarded_object(const expression_text& tree, const expression& node,
                                        scope_point point) const -> const expression* {
    if (node.kind != expression_kind::call || tree.tokens[node.op].text != "(") return nullptr;
    const auto& callee = node.children.front();
    const auto member = callee.kind == expression_kind::member &&
        tree.tokens[callee.op].text == "." && callee.children.size() == 2;
    const auto& name = member ? callee.children.back() : callee;
    if (!is_single_name(name) || !reference_returns_.contains(tree.tokens[name.first].text)) {
        return nullptr;
    }
    const auto candidates = callees_.types().callees(tree, node, point);
    if (candidates.constructs ||
        !std::ranges::any_of(candidates.functions, [&](const ir_declaration* function) {
            return returns_reference(*function);
        })) {
        return nullptr;
    }
    if (member) return &ungrouped(tree.tokens, callee.children.front());
    for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
        if (node.children[index].kind != expression_kind::argument &&
            candidates.any_binds(index, writes_through)) {
            return &ungrouped(tree.tokens, node.children[index]);
        }
    }
    return nullptr;
}

auto assignment_index::part_owner(const expression_text& tree, const expression& value,
                                  scope_point point) const -> const scope_entry* {
    const auto* part = &value;
    for (;;) {
        if (part->kind == expression_kind::member && tree.tokens[part->op].text == ".") {
            part = &part->children.front();
        }
        else if (part->kind == expression_kind::subscript) {
            // An element of a pointer or iterator is one of what it points
            // into, `x.data()[0]` or `p[0]` for `p := x.data();`.
            const auto& base = ungrouped(tree.tokens, part->children.front());
            if (const auto* object = iterated_object(tree, base)) {
                part = object;
                continue;
            }
            if (is_single_name(base)) {
                if (const auto* entry = scopes_.lookup(tree.tokens[base.first].text, point)) {
                    if (const auto* pointed = pointed_local(*entry)) return pointed;
                }
            }
            part = &base;
        }
        else if (part->kind == expression_kind::postfix && tree.tokens[part->op].text == "*") {
            // A local pointer to a local points to a part of that, `p*` for
            // `p := v&;` or `p := std::addressof(v);`. The object a smart
            // pointer owns is a part of it, and of the local it is a copy
            // of, which shares it, `q*` for `q := p;`, as is the object of
            // a local of unknown type made by a call, `sp*` for
            // `sp := std::make_shared<T>();`.
            const auto& pointer = part->children.front();
            const auto* named = is_single_name(pointer)
                ? scopes_.lookup(tree.tokens[pointer.first].text, point) : nullptr;
            if (const auto* pointed = named != nullptr ? pointed_local(*named) : nullptr) {
                return pointed;
            }
            if (moves_ownership(tree, pointer, point) || made_by_call(tree, pointer, point)) {
                if (const auto* source = copied_local(
                        *scopes_.lookup(tree.tokens[pointer.first].text, point))) {
                    return source;
                }
                part = &pointer;
                continue;
            }
            if (const auto* object = iterated_object(tree, pointer)) {
                part = object;
                continue;
            }
            // The value of a `std::optional` or `std::expected` is a part of it, `o*`.
            if (holds_value(tree, pointer, point)) {
                part = &pointer;
                continue;
            }
            // `std::get_if<i>(x&)` points to an element of `x`.
            if (const auto* address =
                    std_element_argument(tree, ungrouped(tree.tokens, pointer), point, "get_if");
                address != nullptr && address->kind == expression_kind::postfix &&
                tree.tokens[address->op].text == "&") {
                part = &address->children.front();
                continue;
            }
            // So does a pointer member of such a local, `h.reg*` for
            // `h: handle = (v&);`.
            const auto* entry = is_single_name(pointer)
                ? scopes_.lookup(tree.tokens[pointer.first].text, point)
                : part_owner(tree, pointer, point);
            return entry != nullptr ? pointed_local(*entry) : nullptr;
        }
        else if (const auto* element = element_call_object(tree, *part, point)) {
            // An element of a `std::span` local is one of what it views,
            // `sp.front()` for `sp := std::span(v);` (`pointed_local`).
            const auto& object = ungrouped(tree.tokens, *element);
            if (is_single_name(object)) {
                if (const auto* entry = scopes_.lookup(tree.tokens[object.first].text, point)) {
                    if (const auto* pointed = pointed_local(*entry)) return pointed;
                }
            }
            part = element;
        }
        else if (const auto* wrapper = wrapper_get_object(tree, *part)) {
            // The object a local `std::reference_wrapper` refers to, `r.get()`
            // for `r := std::ref(b);` (`wrapped_local`).
            const auto* entry = scopes_.lookup(tree.tokens[wrapper->first].text, point);
            return entry != nullptr ? wrapped_local(*entry) : nullptr;
        }
        else if (const auto* object = forwarded_object(tree, *part, point)) {
            part = object;
        }
        else {
            break;
        }
    }
    if (!is_single_name(*part)) return nullptr;
    const auto* target = scopes_.lookup(tree.tokens[part->first].text, point);
    using enum scope_model::entry_kind;
    return target != nullptr && target->cpp1 == nullptr &&
            (target->kind == object || target->kind == parameter ||
             target->kind == statement_parameter)
        ? target : nullptr;
}

auto assignment_index::holds_value(const expression_text& tree, const expression& value,
                                   scope_point point) const -> bool {
    const auto type = callees_.types().type_of(tree, value, point);
    if (!type) return false;
    const auto named = unaliased(type->type, scopes_, type->point);
    const auto& core = named.core();
    return core.kind == type_kind::name && pointer_depth(named) == 0 &&
        core.components.size() == 2 && core.components.front().identifier == "std" &&
        (core.components.back().identifier == "optional" ||
         core.components.back().identifier == "expected");
}

auto assignment_index::copied_local(const scope_entry& entry) const -> const scope_entry* {
    const auto* source = &entry;
    auto followed = chain<const scope_entry*>{};
    while (followed.add(source)) {
        const auto* form = source->declaring_statement != nullptr
            ? std::get_if<statement::declaration_form>(&source->declaring_statement->form)
            : nullptr;
        if (form == nullptr || !form->declaration ||
            form->declaration->kind != declaration_kind::object ||
            form->declaration->initializer.empty()) {
            break;
        }
        const auto& tree = form->declaration->initializer.tree();
        const auto* whole = whole_expression(tree);
        if (whole == nullptr || !is_single_name(ungrouped(tree.tokens, *whole))) break;
        const auto* named = scopes_.lookup(
            tree.tokens[ungrouped(tree.tokens, *whole).first].text,
            scopes_.at(*source->declaring_statement));
        using enum scope_model::entry_kind;
        if (named == nullptr || named == source || named->cpp1 != nullptr ||
            (named->kind != object && named->kind != parameter &&
             named->kind != statement_parameter)) {
            break;
        }
        source = named;
    }
    return source != &entry ? source : nullptr;
}

auto assignment_index::wrapper_get_object(const expression_text& tree,
                                          const expression& node) -> const expression* {
    if (node.kind != expression_kind::call || tree.tokens[node.op].text != "(" ||
        node.children.size() != 1) {
        return nullptr;
    }
    const auto& callee = node.children.front();
    return callee.kind == expression_kind::member && tree.tokens[callee.op].text == "." &&
            callee.children.size() == 2 && is_single_name(callee.children.back()) &&
            tree.tokens[callee.children.back().first].text == "get" &&
            is_single_name(ungrouped(tree.tokens, callee.children.front()))
        ? &ungrouped(tree.tokens, callee.children.front()) : nullptr;
}

auto assignment_index::wrapped_local(const scope_entry& entry) const -> const scope_entry* {
    auto followed = chain<const scope_entry*>{};
    return wrapped_local(entry, followed);
}

auto assignment_index::wrapped_local(const scope_entry& entry, chain<const scope_entry*>& followed) const
    -> const scope_entry* {
    const auto step = chain<const scope_entry*>::step{followed, &entry};
    const auto* form = entry.declaring_statement != nullptr
        ? std::get_if<statement::declaration_form>(&entry.declaring_statement->form)
        : nullptr;
    if (!step.entered() || form == nullptr || !form->declaration ||
        form->declaration->kind != declaration_kind::object ||
        form->declaration->initializer.empty()) {
        return nullptr;
    }
    const auto point = scopes_.at(*entry.declaring_statement);
    const auto& tree = form->declaration->initializer.tree();
    const auto* whole = whole_expression(tree);
    if (whole == nullptr) return nullptr;
    const auto* object = ref_argument(tree, *whole, point);
    if (object == nullptr) {
        object = whole;
        const auto type = holder_types_.declared_type_of(entry);
        if (!type) return nullptr;
        const auto named = unaliased(type->type, scopes_, type->point);
        const auto& names = named.core().components;
        if (named.core().kind != type_kind::name || pointer_depth(named) != 0 ||
            names.size() != 2 || names[0].identifier != "std" ||
            names[1].identifier != "reference_wrapper") {
            return nullptr;
        }
    }
    const auto* owner = part_owner(tree, *object, point);
    if (owner == nullptr || owner == &entry) return nullptr;
    const auto* wrapped = is_single_name(*object) ? wrapped_local(*owner, followed) : nullptr;
    return wrapped != nullptr ? wrapped : owner;
}

auto assignment_index::mutable_span(const scope_entry& entry) const -> bool {
    const auto type = callees_.types().type_of(entry);
    if (type) return holder_types_.mutable_span(type);
    const auto* form = entry.declaring_statement != nullptr
        ? std::get_if<statement::declaration_form>(&entry.declaring_statement->form)
        : nullptr;
    if (form == nullptr || !form->declaration || form->declaration->initializer.empty()) {
        return false;
    }
    const auto& tree = form->declaration->initializer.tree();
    const auto* whole = whole_expression(tree);
    if (whole == nullptr) return false;
    const auto* value = &ungrouped(tree.tokens, *whole);
    while (value->kind == expression_kind::call && tree.tokens[value->op].text == "(") {
        const auto& callee = value->children.front();
        if (name_spelling(tree, callee) == "std::span") return true;
        if (callee.kind != expression_kind::member || callee.children.size() != 2 ||
            !is_single_name(callee.children.back())) {
            return false;
        }
        const auto& name = tree.tokens[callee.children.back().first].text;
        if (name != "first" && name != "last" && name != "subspan") return false;
        value = &ungrouped(tree.tokens, callee.children.front());
    }
    return false;
}

auto assignment_index::spanned_object(const expression_text& tree, const expression& node)
    -> const expression* {
    const auto* value = &ungrouped(tree.tokens, node);
    for (;;) {
        if (value->kind != expression_kind::call || tree.tokens[value->op].text != "(") {
            return value;
        }
        const auto& callee = value->children.front();
        if (callee.kind == expression_kind::member && callee.children.size() == 2 &&
            is_single_name(callee.children.back())) {
            const auto& name = tree.tokens[callee.children.back().first].text;
            if (name != "first" && name != "last" && name != "subspan") return nullptr;
            value = &ungrouped(tree.tokens, callee.children.front());
            continue;
        }
        if (!name_spelling(tree, callee).starts_with("std::span") ||
            value->children.size() < 2) {
            return nullptr;
        }
        const auto* object = &ungrouped(tree.tokens, value->children[1]);
        const auto* iterated = iterated_object(tree, *object);
        return iterated != nullptr ? iterated : object;
    }
}

auto assignment_index::pointed_local(const scope_entry& entry) const -> const scope_entry* {
    if (const auto* wrapped = wrapped_local(entry)) return wrapped;
    const auto span = mutable_span(entry);
    if (const auto* source = span ? nullptr : copied_local(entry)) return pointed_local(*source);
    const auto* form = entry.declaring_statement != nullptr
        ? std::get_if<statement::declaration_form>(&entry.declaring_statement->form)
        : nullptr;
    if (form == nullptr || !form->declaration ||
        form->declaration->kind != declaration_kind::object ||
        form->declaration->initializer.empty()) {
        return nullptr;
    }
    const auto& tree = form->declaration->initializer.tree();
    const auto point = scopes_.at(*entry.declaring_statement);
    const auto* whole = whole_expression(tree);
    // `std::get_if<i>(x&)` points to an element of `x`, as `x&` points to `x`.
    if (const auto* address = whole == nullptr ? nullptr
            : std_element_argument(tree, ungrouped(tree.tokens, *whole), point, "get_if")) {
        whole = address;
    }
    // `std::addressof(x)` points to `x`, as `x&` does.
    if (whole != nullptr) {
        const auto& value = ungrouped(tree.tokens, *whole);
        if (value.kind == expression_kind::call && tree.tokens[value.op].text == "(" &&
            value.children.size() == 2 &&
            name_spelling(tree, value.children.front()) == "std::addressof") {
            const auto* owner = part_owner(tree, value.children[1], point);
            return owner != &entry ? owner : nullptr;
        }
    }
    // A `std::span` whose elements may be written views what it is made from.
    const auto* object = whole == nullptr ? nullptr
        : whole->kind == expression_kind::postfix && tree.tokens[whole->op].text == "&"
        ? &whole->children.front()
        : span ? spanned_object(tree, *whole) : iterated_object(tree, *whole);
    if (object == nullptr) return nullptr;
    const auto* owner = part_owner(tree, *object, point);
    if (owner == &entry) return nullptr;
    // A span made from a span views what that one does.
    const auto* further = span && owner != nullptr ? pointed_local(*owner) : nullptr;
    return further != nullptr ? further : owner;
}

auto assignment_index::std_function_name(const expression_text& tree, const expression& node,
                                         scope_point point) const -> std::string {
    if (node.kind != expression_kind::call || tree.tokens[node.op].text != "(" ||
        node.children.front().kind != expression_kind::name ||
        scopes_.lookup("std", point) != nullptr) {
        return {};
    }
    const auto& callee = node.children.front();
    const auto written =
        in_std(parse_type(tree.tokens, callee.first, callee.last), scopes_, point);
    const auto& names = written.components;
    return written.kind == type_kind::name && names.size() == 2 &&
            names[0].identifier == "std"
        ? names[1].identifier : std::string{};
}

auto assignment_index::binder_call(const expression_text& tree, const expression& node,
                                   scope_point point) const -> bool {
    const auto name = std_function_name(tree, node, point);
    return node.children.size() >= 2 &&
        (name == "bind_front" || name == "bind_back" || name == "bind");
}

auto assignment_index::ref_argument(const expression_text& tree, const expression& node,
                                    scope_point point) const -> const expression* {
    const auto name = std_function_name(tree, node, point);
    return node.children.size() == 2 && (name == "ref" || name == "cref")
        ? &ungrouped(tree.tokens, node.children[1]) : nullptr;
}

auto assignment_index::pointer_holder(const expression_text& tree, const expression& pointer,
                                      scope_point point) const -> const scope_entry* {
    const auto& value = ungrouped(tree.tokens, pointer);
    if (const auto* object = value_or_object(tree, value, point)) {
        return pointer_holder(tree, *object, point);
    }
    if (!is_single_name(value)) return part_owner(tree, value, point);
    const auto* entry = scopes_.lookup(tree.tokens[value.first].text, point);
    const auto* loop = entry != nullptr && entry->declared_parameter != nullptr
        ? scopes_.loop_of(*entry->declared_parameter) : nullptr;
    if (loop == nullptr) return part_owner(tree, value, point);
    const auto& range = std::get<statement::loop_form>(loop->form).condition;
    const auto* whole = range.empty() ? nullptr : whole_expression(range.tree());
    return whole != nullptr ? part_owner(range.tree(), *whole, scopes_.at(*loop)) : nullptr;
}

auto assignment_index::element_holder(const expression_text& tree, const expression& value,
                                      scope_point point) const -> const scope_entry* {
    const auto* part = &ungrouped(tree.tokens, value);
    for (;;) {
        if ((part->kind == expression_kind::member && tree.tokens[part->op].text == ".") ||
            part->kind == expression_kind::subscript) {
            part = &ungrouped(tree.tokens, part->children.front());
        }
        else if (const auto* element = element_call_object(tree, *part, point)) {
            part = &ungrouped(tree.tokens, *element);
        }
        else if (const auto* object = forwarded_object(tree, *part, point)) {
            part = object;
        }
        else {
            break;
        }
    }
    if (part->kind == expression_kind::postfix && tree.tokens[part->op].text == "*") {
        return pointer_holder(tree, part->children.front(), point);
    }
    if (part->kind == expression_kind::call && tree.tokens[part->op].text == "(" &&
        part->children.size() == 1) {
        const auto& callee = part->children.front();
        if (callee.kind == expression_kind::member && tree.tokens[callee.op].text == "." &&
            callee.children.size() == 2 && is_single_name(callee.children.back()) &&
            tree.tokens[callee.children.back().first].text == "get") {
            return pointer_holder(tree, callee.children.front(), point);
        }
    }
    return nullptr;
}

auto assignment_index::value_or_object(const expression_text& tree, const expression& node,
                                       scope_point point) const -> const expression* {
    if (node.kind != expression_kind::call || tree.tokens[node.op].text != "(" ||
        node.children.size() != 2) {
        return nullptr;
    }
    const auto& callee = node.children.front();
    if (callee.kind != expression_kind::member || tree.tokens[callee.op].text != "." ||
        callee.children.size() != 2 || !is_single_name(callee.children.back()) ||
        tree.tokens[callee.children.back().first].text != "value_or") {
        return nullptr;
    }
    const auto& object = ungrouped(tree.tokens, callee.children.front());
    return holds_value(tree, object, point) ? &object : nullptr;
}

auto assignment_index::element_pointees(const scope_entry& entry) const
    -> const std::vector<const scope_entry*>& {
    if (const auto known = element_pointees_.find(&entry); known != element_pointees_.end()) {
        return known->second;
    }
    struct visit final {
        std::size_t index;
        std::size_t low;
        element_sources sources;
    };
    auto visits = std::unordered_map<const scope_entry*, visit>{};
    auto component = std::vector<const scope_entry*>{};
    auto pending = std::vector<std::pair<const scope_entry*, std::size_t>>{};
    const auto open = [&](const scope_entry* local) {
        visits.emplace(local, visit{visits.size(), visits.size(), element_sources_of(*local)});
        component.push_back(local);
        pending.emplace_back(local, 0);
    };
    open(&entry);
    while (!pending.empty()) {
        const auto* local = pending.back().first;
        auto& next = pending.back().second;
        auto& current = visits.at(local);
        if (next < current.sources.holders.size()) {
            const auto* from = current.sources.holders[next++];
            if (element_pointees_.contains(from)) continue;
            if (const auto found = visits.find(from); found != visits.end()) {
                current.low = std::min(current.low, found->second.low);
            }
            else {
                open(from);
            }
            continue;
        }
        pending.pop_back();
        if (!pending.empty()) {
            auto& parent = visits.at(pending.back().first).low;
            parent = std::min(parent, current.low);
        }
        if (current.low != current.index) continue;
        const auto first = std::ranges::find(component, local);
        auto pointees = std::vector<const scope_entry*>{};
        auto present = std::unordered_set<const scope_entry*>{};
        const auto add = [&](const scope_entry* found) {
            if (present.insert(found).second) pointees.push_back(found);
        };
        for (auto member = first; member != component.end(); ++member) {
            const auto& sources = visits.at(*member).sources;
            for (const auto* found : sources.pointees) add(found);
            for (const auto* from : sources.holders) {
                if (const auto known = element_pointees_.find(from);
                    known != element_pointees_.end()) {
                    for (const auto* found : known->second) add(found);
                }
            }
        }
        for (auto member = first; member != component.end(); ++member) {
            auto& result = element_pointees_[*member];
            for (const auto* found : pointees) {
                if (found != *member) result.push_back(found);
            }
        }
        component.erase(first, component.end());
    }
    return element_pointees_.at(&entry);
}

auto assignment_index::element_sources_of(const scope_entry& entry) const -> element_sources {
    const auto type = callees_.types().type_of(entry);
    const auto wrappers = !type || holder_types_.holds_pointers(type->type, type->point, true);
    auto result = element_sources{};
    const auto add = [&](const scope_entry* found) {
        if (found != nullptr) result.pointees.push_back(found);
    };
    const auto visit = [&](const auto& self, const expression_text& tree,
                           const expression& node, scope_point point) -> void {
        const auto& value = ungrouped(tree.tokens, node);
        if (value.kind == expression_kind::group) {
            for (const auto& child : value.children) self(self, tree, child, point);
        }
        else if (value.kind == expression_kind::postfix && tree.tokens[value.op].text == "&") {
            add(part_owner(tree, value.children.front(), point));
        }
        else if (const auto* object = ref_argument(tree, value, point)) {
            add(part_owner(tree, *object, point));
        }
        else if (value.kind == expression_kind::typed_value && value.children.size() == 2) {
            self(self, tree, value.children.back(), point);
        }
        else if (value.kind == expression_kind::call && tree.tokens[value.op].text == "(" &&
                 value.children.front().kind == expression_kind::name) {
            for (auto index = std::size_t{1}; index < value.children.size(); ++index) {
                self(self, tree, value.children[index], point);
            }
        }
        else if (is_single_name(value)) {
            const auto* named = part_owner(tree, value, point);
            if (named == nullptr || named == &entry) return;
            if (const auto* pointed = pointed_local(*named)) {
                add(pointed);
                return;
            }
            result.holders.push_back(named);
            if (wrappers || moves_ownership(tree, value, point) ||
                made_by_call(tree, value, point)) {
                add(named);
            }
        }
        else if (const auto* named = part_owner(tree, value, point);
                 named != nullptr && named != &entry) {
            result.holders.push_back(named);
        }
    };
    const auto* form = entry.declaring_statement != nullptr
        ? std::get_if<statement::declaration_form>(&entry.declaring_statement->form)
        : nullptr;
    if (form != nullptr && form->declaration && !form->declaration->initializer.empty()) {
        const auto& tree = form->declaration->initializer.tree();
        if (const auto* whole = whole_expression(tree)) {
            visit(visit, tree, *whole, scopes_.at(*entry.declaring_statement));
        }
    }
    if (const auto found = assignments_.find(&entry); found != assignments_.end()) {
        for (const auto& assigned : found->second) {
            visit(visit, *assigned.tree, *assigned.value, assigned.point);
        }
    }
    return result;
}

auto assignment_index::aliased_local(const scope_entry& entry) const -> const scope_entry* {
    const auto owner = [&](const parsed_expression& text, scope_point point) {
        const auto* whole = text.empty() ? nullptr : whole_expression(text.tree());
        return whole != nullptr ? part_owner(text.tree(), *whole, point) : nullptr;
    };
    const auto* declared = entry.declared_parameter;
    if (declared == nullptr || (declared->passing != passing_style::inout &&
                                declared->passing != passing_style::forward)) {
        return nullptr;
    }
    if (const auto* loop = scopes_.loop_of(*declared)) {
        const auto& form = std::get<statement::loop_form>(loop->form);
        return owner(form.condition, scopes_.at(*loop));
    }
    const auto* block = entry.declaring_statement != nullptr
        ? std::get_if<statement::block_form>(&entry.declaring_statement->form) : nullptr;
    if (block == nullptr) return nullptr;
    for (const auto& parameter : block->parameters) {
        if (&parameter.value == declared) {
            return owner(parameter.initializer, scopes_.at(parameter));
        }
    }
    return nullptr;
}

auto assignment_index::captured_locals(const scope_entry& entry) const -> std::vector<closure_capture> {
    auto followed = chain<const scope_entry*>{};
    return captured_locals(entry, followed);
}

auto assignment_index::captured_locals(const scope_entry& entry, chain<const scope_entry*>& followed) const
    -> std::vector<closure_capture> {
    const auto step = chain<const scope_entry*>::step{followed, &entry};
    const auto* form = entry.declaring_statement != nullptr
        ? std::get_if<statement::declaration_form>(&entry.declaring_statement->form)
        : nullptr;
    if (!step.entered() || form == nullptr || !form->declaration ||
        form->declaration->kind != declaration_kind::object ||
        form->declaration->initializer.empty()) {
        return {};
    }
    const auto point = scopes_.at(*entry.declaring_statement);
    const auto& initializer = form->declaration->initializer.tree();
    const auto* whole = whole_expression(initializer);
    const auto* source = whole != nullptr && is_single_name(*whole)
        ? scopes_.lookup(initializer.tokens[whole->first].text, point) : nullptr;
    if (source != nullptr && source != &entry && source->cpp1 == nullptr &&
        source->kind == scope_model::entry_kind::object) {
        return captured_locals(*source, followed);
    }
    auto result = closure_captures(initializer, {0, initializer.tokens.size()}, point,
                                   &entry);
    if (whole != nullptr) bound_captures(initializer, *whole, point, &entry, result);
    return result;
}

auto assignment_index::bound_captures(const expression_text& tree, const expression& node, scope_point point,
                                      const scope_entry* self, std::vector<closure_capture>& result) const
    -> void {
    const auto& binder = ungrouped(tree.tokens, node);
    if (!binder_call(tree, binder, point)) return;
    for (auto index = std::size_t{2}; index < binder.children.size(); ++index) {
        const auto& argument = ungrouped(tree.tokens, binder.children[index]);
        const auto* object = ref_argument(tree, argument, point);
        const auto* owner = object != nullptr ? part_owner(tree, *object, point) : nullptr;
        result.push_back({&tree, object != nullptr ? object : &argument, point,
                          owner != self ? owner : nullptr, argument.first});
    }
}

auto assignment_index::closure_captures(const expression_text& tree,
                                        std::pair<std::size_t, std::size_t> tokens,
                                        scope_point point, const scope_entry* self) const
    -> std::vector<closure_capture> {
    auto result = std::vector<closure_capture>{};
    const parsed_expression* last = nullptr;
    for_each_mention(tree, scopes_, [&](const mention& value) {
        const auto at = value.path.front();
        if (value.capture == nullptr || value.capture == last || at < tokens.first ||
            at >= tokens.second) {
            return;
        }
        last = value.capture;
        const auto& captured = value.capture->tree();
        const auto* whole = whole_expression(captured);
        if (whole == nullptr) return;
        const scope_entry* owner = nullptr;
        // The function writes from the object a captured address points to.
        const auto* object = whole;
        if (whole->kind == expression_kind::postfix && captured.tokens[whole->op].text == "&") {
            object = &whole->children.front();
            owner = part_owner(captured, *object, point);
        }
        else if (is_single_name(*whole)) {
            const auto* pointer = scopes_.lookup(captured.tokens[whole->first].text, point);
            owner = pointer != nullptr ? pointed_local(*pointer) : nullptr;
        }
        result.push_back({&captured, object, point, owner != self ? owner : nullptr, at});
    }, &program_.function_expressions);
    return result;
}

auto assignment_index::index_closure_calls(const ir_program& program) -> void {
    auto captured = std::unordered_map<const scope_entry*, std::vector<closure_capture>>{};
    visit_statement_texts(program, [&](const parsed_expression& text, scope_point point) {
        const auto& tree = text.tree();
        const auto visit = [&](const auto& self, const expression& node) -> void {
            for (const auto& child : node.children) self(self, child);
            if (node.kind != expression_kind::call || tree.tokens[node.op].text != "(") {
                return;
            }
            // A binder called directly, `std::bind_front(f, std::ref(v))(s)`.
            auto bound = std::vector<closure_capture>{};
            bound_captures(tree, node.children.front(), point, nullptr, bound);
            const auto* captures = &bound;
            if (bound.empty()) {
                if (!is_single_name(node.children.front())) return;
                const auto* callee =
                    scopes_.lookup(tree.tokens[node.children.front().first].text, point);
                if (callee == nullptr || callee->kind != scope_model::entry_kind::object) {
                    return;
                }
                auto found = captured.find(callee);
                if (found == captured.end()) {
                    found = captured.emplace(callee, captured_locals(*callee)).first;
                }
                captures = &found->second;
            }
            for (const auto& capture : *captures) {
                const auto* owner = capture.owner;
                if (owner == nullptr) continue;
                for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
                    assign(owner, owner, {&tree, &ungrouped(tree.tokens, node.children[index]),
                                          point, true});
                }
                for (const auto& other : *captures) {
                    if (other.owner != owner) {
                        assign(owner, owner, {other.tree, other.value, other.point, true});
                    }
                }
            }
        };
        visit(visit, tree.root);
    });
}

auto assignment_index::assign(const scope_entry* owner, const scope_entry* holder, const assigned_value& value)
    -> void {
    if (owner != nullptr) assignments_[owner].push_back(value);
    if (holder != nullptr && holder != owner) element_writes_[holder].push_back(value);
}

auto assignment_index::index_element_writes() -> void {
    auto pointees = std::vector<std::vector<const scope_entry*>>{};
    for (const auto& [holder, values] : element_writes_) {
        pointees.push_back(element_pointees(*holder));
    }
    auto next = pointees.begin();
    for (const auto& [holder, values] : element_writes_) {
        for (const auto* pointee : *next++) {
            auto& assigned = assignments_[pointee];
            for (auto value : values) {
                value.part = true;
                assigned.push_back(value);
            }
        }
    }
}

auto assignment_index::index_aliases() -> void {
    auto aliases = std::vector<std::pair<const scope_entry*, const scope_entry*>>{};
    for (const auto& [target, values] : assignments_) {
        if (const auto* owner = aliased_local(*target)) aliases.emplace_back(target, owner);
    }
    for (auto [target, owner] : aliases) {
        const auto values = assignments_[target];
        auto followed = chain<const scope_entry*>{};
        while (owner != nullptr && owner != target && followed.add(owner)) {
            auto& assigned = assignments_[owner];
            for (auto value : values) {
                value.part = true;
                assigned.push_back(value);
            }
            owner = aliased_local(*owner);
        }
    }
}

auto assignment_index::index_subscripts(const ir_program& program) -> void {
    const auto inserts = [&](const expression_text& tree, const expression& object,
                             scope_point point) {
        const auto type = callees_.types().type_of(tree, object, point);
        if (!type) return true;
        const auto named = unaliased(type->type, scopes_, type->point);
        const auto& core = named.core();
        if (pointer_depth(named) > 0 || core.kind == type_kind::fundamental) return false;
        return core.kind != type_kind::name || core.components.size() != 2 ||
            core.components.front().identifier != "std" ||
            core.components.back().identifier == "map" ||
            core.components.back().identifier == "unordered_map";
    };
    const auto index = [&](const parsed_expression& text, scope_point point) {
        const auto& tree = text.tree();
        const auto visit = [&](const auto& self, const expression& node) -> void {
            if (node.kind == expression_kind::subscript &&
                inserts(tree, node.children.front(), point)) {
                if (const auto* target = part_owner(tree, node, point)) {
                    for (auto key = std::size_t{1}; key < node.children.size(); ++key) {
                        assignments_[target].push_back(
                            {&tree, &ungrouped(tree.tokens, node.children[key]), point,
                             true, false, false, false, &node.children.front()});
                    }
                }
            }
            for (const auto& child : node.children) self(self, child);
        };
        visit(visit, tree.root);
    };
    visit_statement_texts(program, index);
}

auto assignment_index::index_insertions(const ir_program& program) -> void {
    static constexpr auto inserting = std::array<std::string_view, 28>{
        "push_back", "push_front", "push", "emplace_back", "emplace_front", "emplace",
        "emplace_hint", "insert", "insert_or_assign", "try_emplace", "assign", "resize",
        "append_range", "prepend_range", "insert_range", "assign_range", "push_range",
        "emplace_after", "insert_after", "insert_range_after", "fill",
        "store", "exchange", "compare_exchange_strong", "compare_exchange_weak", "set_value",
        "set_value_at_thread_exit", "reset"};
    const auto index = [&](const expression_text& tree, const expression& call,
                           scope_point point) {
        if (call.kind != expression_kind::call || tree.tokens[call.op].text != "(" ||
            call.children.front().kind != expression_kind::member ||
            tree.tokens[call.children.front().op].text != "." ||
            call.children.front().children.size() != 2) {
            return;
        }
        const auto& object = call.children.front().children.front();
        const auto& member = call.children.front().children.back();
        // Also with template arguments, `a.emplace<std::string_view>(s)`.
        if (std::ranges::find(inserting, name_spelling(tree, member)) == inserting.end()) {
            return;
        }
        const auto* container = part_owner(tree, object, point);
        const auto* holder = element_holder(tree, object, point);
        if (container == nullptr && holder == nullptr) return;
        const auto observing = holder_types_.observes(callees_.types().type_of(tree, object, point));
        // A template argument of a holder type makes the value one,
        // `a.emplace<std::string_view>(s)` for a `std::any`.
        const auto named = parse_type(tree.tokens, member.first, member.last);
        const auto& components = named.core().components;
        const auto referring = !components.empty() &&
            std::ranges::any_of(components.back().arguments, [&](const type_id& argument) {
                return holder_types_.is_holder_type(argument, point);
            });
        for (const auto& argument : element_parts(call)) {
            assign(container, holder,
                   {&tree, &ungrouped(tree.tokens, argument), point, true, false, referring,
                    observing, &object});
        }
    };
    visit_statement_texts(program, [&](const parsed_expression& text, scope_point point) {
        if (text.empty()) return;
        const auto& tree = text.tree();
        const auto visit = [&](const auto& self, const expression& node) -> void {
            index(tree, node, point);
            for (const auto& child : node.children) self(self, child);
        };
        visit(visit, tree.root);
    });
}

}  // namespace cppfrontier::safety_detail
