#include "holder_reach.hpp"

#include "../chain.hpp"
#include "../expression_queries.hpp"

namespace cppfrontier::safety_detail {

auto holder_reach::taken_over(const scope_entry& decider) const -> const scope_entry* {
    const auto found = taken_.find(&decider);
    return found != taken_.end() ? found->second : nullptr;
}

auto holder_reach::taker(const scope_entry& name) const -> const scope_entry* {
    auto& made = takers_[&name];
    if (!made) {
        made = std::make_unique<scope_entry>(name);
        taken_.emplace(made.get(), &name);
    }
    return made.get();
}

auto holder_reach::may_move_ownership(const expression_text& tree, const expression& value,
                                      scope_point point) const -> const scope_entry* {
    if (!is_single_name(value)) return nullptr;
    const auto* target = scopes_.lookup(tree.tokens[value.first].text, point);
    return target != nullptr && target->cpp1 == nullptr && !holder_types_.declared_type_of(*target) &&
            !callees_.types().type_of(*target)
        ? target : nullptr;
}

auto holder_reach::unknown_takes(const scope_entry& entry) const -> bool {
    const auto known = callees_.types().type_of(entry);
    if (!known) return true;
    const auto& type = known->type;
    return type.kind != type_kind::pointer && type.kind != type_kind::reference &&
        !known_types::is_standard_view(type);
}

auto holder_reach::reachable(const scope_entry& root) -> const reachable_list& {
    if (const auto found = reachable_.find(&root); found != reachable_.end()) {
        return *found->second;
    }
    struct visit final {
        std::size_t index;
        std::size_t low;
    };
    auto visits = std::unordered_map<const scope_entry*, visit>{};
    auto component = std::vector<const scope_entry*>{};
    auto pending = std::vector<std::pair<const scope_entry*, std::size_t>>{};
    const auto open = [&](const scope_entry* binding) {
        visits.emplace(binding, visit{visits.size(), visits.size()});
        component.push_back(binding);
        pending.emplace_back(binding, 0);
    };
    open(&root);
    while (!pending.empty()) {
        const auto* binding = pending.back().first;
        auto& next = pending.back().second;
        auto& current = visits.at(binding);
        const auto& list = referents(*binding);
        if (next < list.size()) {
            const auto* target = list[next++].target;
            if (target == nullptr || reachable_.contains(target)) continue;
            if (const auto found = visits.find(target); found != visits.end()) {
                current.low = std::min(current.low, found->second.low);
            }
            else {
                open(target);
            }
            continue;
        }
        pending.pop_back();
        if (!pending.empty()) {
            auto& parent = visits.at(pending.back().first).low;
            parent = std::min(parent, current.low);
        }
        if (current.low != current.index) continue;
        const auto first = std::ranges::find(component, binding);
        // A mention reached through several bindings is used once: a
        // value written through a holder's elements is assigned to each
        // of its pointees (`index_element_writes`).
        const auto before = [](const referent* a, const referent* b) {
            return std::tie(a->path, a->name, a->target, a->via_loop) <
                std::tie(b->path, b->name, b->target, b->via_loop);
        };
        // An item reached along several paths is held unless one of the
        // deciders of each path owns its data: each set is kept but one
        // that includes another, so an empty one, of a path that surely
        // holds, is kept alone, as it is for more than a few paths.
        using decider_set = std::vector<const scope_entry*>;
        auto present =
            std::map<const referent*, std::vector<decider_set>, decltype(before)>{before};
        auto order = std::vector<const referent*>{};
        // In declaration order, a stand-in (`taker`) after its name, since
        // the holders are written in this order and a stand-in's address
        // varies by run.
        const auto declared_before = [this](const scope_entry* a, const scope_entry* b) {
            const auto key = [this](const scope_entry* value) {
                const auto* taken = taken_over(*value);
                const auto* named = taken != nullptr ? taken : value;
                return std::tuple{named->included, named->span, named->name, named->scope,
                                  named->ordinal, taken != nullptr};
            };
            const auto left = key(a);
            const auto right = key(b);
            return left != right ? left < right : std::less<>{}(a, b);
        };
        const auto add = [&](const referent* item, decider_set deciders) {
            std::ranges::sort(deciders, declared_before);
            deciders.erase(std::ranges::unique(deciders).begin(), deciders.end());
            const auto [found, added] = present.try_emplace(item);
            if (added) order.push_back(item);
            auto& sets = found->second;
            const auto within = [&](const decider_set& outer, const decider_set& inner) {
                return std::ranges::includes(outer, inner, declared_before);
            };
            if (std::ranges::any_of(sets, [&](const auto& set) { return within(deciders, set); })) {
                return;
            }
            std::erase_if(sets, [&](const auto& set) { return within(set, deciders); });
            // Past a few paths, whose sets grow with their number, it is held surely.
            if (sets.size() == max_decider_sets) {
                sets.assign(1, decider_set{});
                return;
            }
            sets.push_back(std::move(deciders));
        };
        // Each path through bindings that reach each other is followed
        // from each of them, up to a few; past that they share one list
        // of the last steps' deciders.
        const auto members = std::set<const scope_entry*>(first, component.end());
        const auto exact = members.size() <= 6;
        auto visiting = std::vector<const scope_entry*>{};
        const auto walk = [&](const auto& self, const scope_entry* binding,
                              const decider_set& path) -> void {
            for (const auto& item : referents(*binding)) {
                auto through = path;
                if (item.decider != nullptr) through.push_back(item.decider);
                // A smart pointer taken over is decided by its own type,
                // what its object refers to by the path's.
                if (item.used) {
                    auto own = through;
                    if (item.taker != nullptr) own.push_back(item.taker);
                    add(&item, std::move(own));
                }
                if (item.target == nullptr) continue;
                if (members.contains(item.target)) {
                    if (exact && std::ranges::find(visiting, item.target) == visiting.end()) {
                        visiting.push_back(item.target);
                        self(self, item.target, through);
                        visiting.pop_back();
                    }
                    continue;
                }
                if (const auto found = reachable_.find(item.target); found != reachable_.end()) {
                    const auto& reached = *found->second;
                    for (auto index = std::size_t{0}; index < reached.items.size(); ++index) {
                        auto deciders = reached.deciders[index];
                        deciders.insert(deciders.end(), through.begin(), through.end());
                        add(reached.items[index], std::move(deciders));
                    }
                }
            }
        };
        const auto finish = [&] {
            auto result = std::make_shared<reachable_list>();
            for (const auto* item : order) {
                for (auto& deciders : present.at(item)) {
                    result->items.push_back(item);
                    result->deciders.push_back(std::move(deciders));
                    if (item->target != nullptr) {
                        result->by_target[item->target].push_back(result->items.size() - 1);
                    }
                }
            }
            present.clear();
            order.clear();
            return result;
        };
        if (exact) {
            for (auto member = first; member != component.end(); ++member) {
                visiting = {*member};
                walk(walk, *member, {});
                reachable_.emplace(*member, finish());
            }
        }
        else {
            for (auto member = first; member != component.end(); ++member) {
                walk(walk, *member, {});
            }
            const auto result = finish();
            for (auto member = first; member != component.end(); ++member) {
                reachable_.emplace(*member, result);
            }
        }
        component.erase(first, component.end());
    }
    return *reachable_.at(&root);
}

auto holder_reach::referents(const scope_entry& binding) -> const std::vector<referent>& {
    if (const auto found = referents_.find(&binding); found != referents_.end()) {
        return found->second;
    }
    auto& output = referents_[&binding];
    // A value assigned to it refers as an initializer does.
    if (const auto values = assignments_.of(binding); !values.empty()) {
        for (const auto& assigned : values) {
            if (!refers_through(assigned, binding)) continue;
            // A smart pointer inserted is taken over, so not used, but
            // what its object refers to is.
            // A member of unknown type, `c.w` of a Cpp1 class, may
            // observe, so it is decided by its object's type, unless the
            // value is a `std::unique_ptr`, which nothing observes.
            const auto unknown_member = assigned.into != nullptr &&
                assigned.into->kind == expression_kind::member &&
                !callees_.types().type_of(*assigned.tree, *assigned.into, assigned.point) &&
                !assignments_.moves_ownership(*assigned.tree, *assigned.value, assigned.point, true);
            const auto may_own = !holder_types_.observes(binding) && !assigned.observing_part && !unknown_member;
            const auto takes = assigned.part && may_own;
            const auto taken_over =
                takes && assignments_.moves_ownership(*assigned.tree, *assigned.value, assigned.point);
            // One of unknown type is when it is a smart pointer (`taker`),
            // also passed whole to a call that may keep it.
            const auto* may_take = (assigned.part || assigned.out) && may_own && !taken_over &&
                    unknown_takes(binding)
                ? may_move_ownership(*assigned.tree, ungrouped(assigned.tree->tokens,
                                                               *assigned.value),
                                     assigned.point)
                : nullptr;
            const auto& value = *assigned.value;
            for_each_mention(*assigned.tree, scopes_, [&](const mention& mentioned) {
                const auto at = mentioned.path.front();
                if (at < value.first || at >= value.last || mentioned.compile_time) return;
                const auto* target = scopes_.lookup(mentioned.name(), assigned.point);
                const auto type = assigned.into != nullptr
                    ? callees_.types().type_of(*assigned.tree, *assigned.into, assigned.point)
                    : holder_types_.declared_type_of(binding);
                output.push_back({mentioned.path, std::string{mentioned.name()}, target,
                                  !taken_over && held(mentioned, target, assigned.point) &&
                                      !captured_whole(mentioned) &&
                                      !copied_whole(*assigned.tree, value, mentioned, target,
                                                    type),
                                  nullptr, decider(binding),
                                  may_take != nullptr && target == may_take &&
                                          mentioned.path.size() == 1
                                      ? taker(*may_take) : nullptr});
            }, &program_.function_expressions);
        }
    }
    const auto* declaring = binding.declaring_statement;
    const auto* condition = declaring != nullptr ? condition_of(*declaring) : nullptr;
    const auto* initializer = declaring != nullptr ? let_else_initializer(*declaring)
                                                   : nullptr;
    const auto* parameter = declaring != nullptr
        ? referring_parameter(*declaring, binding) : nullptr;
    if (const auto* loop = referring_loop(binding)) {
        const auto& range = loop->as<statement::loop_form>().condition;
        for_each_mention(range.tree(), scopes_, [&](const mention& value) {
            const auto* target = scopes_.lookup(value.name(), scopes_.at(*loop));
            output.push_back({value.path, std::string{value.name()}, target, true, loop,
                              binding.declared_parameter->passing == passing_style::copy
                                  ? decider(binding) : nullptr});
        }, &program_.function_expressions);
        return output;
    }
    const auto* reference = declaring != nullptr && initializer == nullptr
        ? reference_initializer(*declaring, binding) : nullptr;
    const auto [address, address_point] =
        declaring != nullptr && condition == nullptr && initializer == nullptr &&
                parameter == nullptr && reference == nullptr
            ? address_initializer(*declaring, binding)
            : std::pair<const parsed_expression*, scope_point>{};
    if (condition == nullptr && initializer == nullptr && parameter == nullptr &&
        reference == nullptr && address == nullptr) {
        return output;
    }
    const auto& tree = (condition != nullptr ? condition
                        : initializer != nullptr ? initializer
                        : reference != nullptr ? reference
                        : address != nullptr ? address
                                             : &parameter->initializer)->tree();
    // A let-else name refers into the value its initializer casts.
    const auto* subject = condition != nullptr
        ? bound_subject(tree, tree.root, binding.name).first
        : initializer != nullptr ? &tree.root.children.front().children[0]
                                 : &tree.root;
    if (subject == nullptr) return output;
    const auto point = parameter != nullptr ? scopes_.at(*parameter)
        : address != nullptr ? address_point : scopes_.at(*declaring);
    // A smart pointer named whole by the initializer or an element or
    // argument of it, `n: node = (owner)`, is taken over, as by an insertion,
    // but not by a reference holder, `r := std::ref(owner)`, nor by
    // `p := std::to_address(owner)`, which points at its object, nor by a
    // `std::weak_ptr` (`observes`), nor by a local of unknown type made
    // by a call, `h := observe(o)`, whose type decides.
    const auto* whole = reference != nullptr && !holder_types_.observes(binding) ? whole_expression(tree)
                                                                   : nullptr;
    const auto typed = whole == nullptr || whole->kind != expression_kind::call ||
        callees_.types().type_of(binding).has_value();
    if (whole != nullptr && whole->kind == expression_kind::call) {
        static constexpr auto references = std::array<std::string_view, 9>{
            "std::ref", "std::cref", "std::tie", "std::forward_as_tuple", "std::minmax",
            "std::ranges::minmax", "std::make_format_args", "std::make_wformat_args",
            "std::to_address"};
        if (std::ranges::find(references, name_spelling(tree, whole->children.front())) !=
            references.end()) {
            whole = nullptr;
        }
    }
    // An argument that every candidate takes by reference, `in` or
    // `inout`, `view_of(owner)` for `view_of: (in o: std::unique_ptr<T>) -> *T`,
    // stays with its owner.
    const auto by_reference = [&](const mention& value) {
        if (value.call == nullptr || value.call != whole) return false;
        const auto candidates = callees_.candidates(value, point);
        return !candidates.unseen_function && !candidates.cpp1_named &&
            candidates.all_bind(value.argument, [](const auto& found) {
                return found.passing == passing_style::in ||
                    found.passing == passing_style::inout;
            });
    };
    // With `unknown`, whether it is so put in but of unknown type, so
    // taken over when it is a smart pointer (`taker`), unless the local
    // is a pointer, a reference or a standard view, which cannot own it.
    const auto takes_unknown = unknown_takes(binding);
    const auto taken_over = [&](const mention& value, bool unknown = false) {
        if (unknown && !takes_unknown) return false;
        const auto is_owner = [&](const expression& item) {
            const auto& named = ungrouped(tree.tokens, item);
            return is_single_name(named) && named.first == value.token &&
                (unknown ? may_move_ownership(tree, named, point) != nullptr
                         : assignments_.moves_ownership(tree, named, point)) &&
                !by_reference(value);
        };
        return whole != nullptr && typed && value.path.size() == 1 &&
            (is_owner(*whole) ||
             ((whole->kind == expression_kind::group || whole->kind == expression_kind::call) &&
              std::ranges::any_of(element_parts(*whole), is_owner)));
    };
    // A local made from what it refers to, or a `copy`, `move` or `out`
    // statement parameter, refers to it as its type decides.
    const auto* made = reference != nullptr ||
            (parameter != nullptr && owning_passing(parameter->value.passing))
        ? decider(binding) : nullptr;
    // A local deduced from a whole local, `y := x`, is of its type.
    const auto* declared = reference != nullptr
        ? std::get_if<statement::declaration_form>(&declaring->form) : nullptr;
    const auto deduced = declared != nullptr && declared->declaration &&
        declared->declaration->type.is_wildcard();
    for_each_mention(tree, scopes_, [&](const mention& value) {
        const auto at = value.path.front();
        if (at < subject->first || at >= subject->last ||
            (address != nullptr && (!value.addressed || value.compile_time))) {
            return;
        }
        const auto* target = scopes_.lookup(value.name(), point);
        // A smart pointer taken over is not used, but what its object refers to is.
        output.push_back({value.path, std::string{value.name()}, target,
                          !taken_over(value) && held(value, target, point) &&
                              !captured_whole(value) &&
                              (whole == nullptr ||
                               !copied_whole(tree, *whole, value, target,
                                             holder_types_.declared_type_of(binding), deduced)),
                          nullptr, made,
                          target != nullptr && taken_over(value, true) ? taker(*target)
                                                                       : nullptr});
    }, &program_.function_expressions);
    return output;
}

auto holder_reach::captured_whole(const mention& value) -> bool {
    if (value.capture == nullptr || value.addressed ||
        value.text != &value.capture->tree()) {
        return false;
    }
    const auto& tree = value.capture->tree();
    const auto* whole = whole_expression(tree);
    return whole != nullptr && is_single_name(ungrouped(tree.tokens, *whole)) &&
        ungrouped(tree.tokens, *whole).first == value.token;
}

auto holder_reach::copied_whole(const expression_text& tree, const expression& value,
                                const mention& mentioned, const scope_entry* target,
                                const std::optional<known_type>& made,
                                bool same_type) const -> bool {
    const auto& named = ungrouped(tree.tokens, value);
    if (target == nullptr || mentioned.path.size() != 1 || mentioned.addressed ||
        !is_single_name(named) || named.first != mentioned.token) {
        return false;
    }
    if (same_type) return true;
    if (!made) return false;
    const auto type = holder_types_.declared_type_of(*target);
    if (!type) return false;
    if (holder_types_.same_class_type(*type, *made)) return true;
    const auto container = unaliased(made->type, scopes_, made->point);
    const auto& components = container.core().components;
    if (container.core().kind != type_kind::name || pointer_depth(container) != 0 ||
        components.size() != 2 || components.front().identifier != "std" ||
        known_types::is_standard_view(container) ||
        known_types::is_standard_match(container)) {
        return false;
    }
    const auto& arguments = components.back().arguments;
    const auto holds = [&](const type_id& argument) {
        return holder_types_.same_class_type(*type, {argument, made->point});
    };
    const auto element = components.back().identifier.ends_with("map")
        ? map_element(tree, mentioned) : std::nullopt;
    if (element) return *element < arguments.size() && holds(arguments[*element]);
    return std::ranges::any_of(arguments, holds) &&
        std::ranges::all_of(arguments, [&](const type_id& argument) {
            return holds(argument) || !holder_types_.is_holder_type(argument, made->point);
        });
}

auto holder_reach::map_element(const expression_text& tree, const mention& mentioned)
    -> std::optional<std::size_t> {
    const auto* call = mentioned.call;
    if (call == nullptr) return std::nullopt;
    if (call->kind == expression_kind::subscript) {
        return mentioned.argument == 1 ? std::optional<std::size_t>{0} : std::nullopt;
    }
    if (call->kind != expression_kind::call || tree.tokens[call->op].text != "(") {
        return std::nullopt;
    }
    const auto& callee = call->children.front();
    if (callee.kind != expression_kind::member || tree.tokens[callee.op].text != "." ||
        callee.children.size() != 2 || !is_single_name(callee.children.back())) {
        return std::nullopt;
    }
    const auto member = tree.tokens[callee.children.back().first].text;
    const auto arguments = call->children.size() - 1;
    const auto hinted = member == "emplace_hint" ||
        (member == "insert_or_assign" && arguments == 3);
    if (!hinted && !(arguments == 2 && (member == "emplace" || member == "try_emplace" ||
                                        member == "insert_or_assign"))) {
        return std::nullopt;
    }
    const auto key = std::size_t{hinted ? 2u : 1u};
    if (arguments != key + 1 || mentioned.argument < key) return std::nullopt;
    return mentioned.argument - key;
}

auto holder_reach::held(const mention& mentioned, const scope_entry* target,
                        scope_point point) const -> bool {
    if (mentioned.role == mention_role::moved) return false;
    if (!mentioned.addressed && mentioned.call != nullptr && mentioned.argument > 1 &&
        mentioned.call->kind == expression_kind::call && mentioned.text != nullptr &&
        mentioned.text->tokens[mentioned.call->op].text == "(") {
        const auto name = name_spelling(*mentioned.text, mentioned.call->children.front());
        if (name == "std::format_to" || name == "std::format_to_n") return false;
    }
    const auto type = target != nullptr ? callees_.types().type_of(*target) : std::nullopt;
    if (!type || mentioned.addressed) return true;
    const auto named = unaliased(type->type, scopes_, type->point);
    const auto& core = named.core();
    if (core.kind == type_kind::reference) return true;
    if (pointer_depth(named) > 0) return false;
    if (core.kind != type_kind::fundamental &&
        !(core.kind == type_kind::name && is_standard_integer_alias(core.text)) &&
        !callees_.types().enumeration({named, type->point}) &&
        !known_types::is_standard_view(named)) {
        if (mentioned.call == nullptr || mentioned.call->kind != expression_kind::call) {
            return true;
        }
        const auto candidates = callees_.candidates(mentioned, point);
        return candidates.unseen_function || candidates.cpp1_named ||
            !candidates.all_bind(mentioned.argument, [&](const parameter& found) {
                const auto* entry = scopes_.declared_as(found);
                return (found.passing == passing_style::copy ||
                        found.passing == passing_style::move) &&
                    entry != nullptr &&
                    holder_types_.same_class_type(*type, {found.type, entry->point()});
            });
    }
    if (mentioned.call == nullptr) return true;
    const auto by_value = [](const parameter& found) {
        return found.passing == passing_style::in || found.passing == passing_style::copy;
    };
    const auto candidates = callees_.candidates(mentioned, point);
    if (mentioned.call->kind != expression_kind::call) {
        return candidates.any_binds(mentioned.argument, [&](const parameter& found) {
            return !by_value(found);
        });
    }
    return candidates.unseen_function || candidates.cpp1_named ||
        !candidates.all_bind(mentioned.argument, by_value);
}

auto holder_reach::address_initializer(const statement& value,
                                       const scope_entry& entry) const
    -> std::pair<const parsed_expression*, scope_point> {
    const auto [found, added] = addresses_.try_emplace(&entry);
    if (added) found->second = find_address_initializer(value, entry);
    return found->second;
}

auto holder_reach::takes_address(const parsed_expression& text) const -> bool {
    auto found = false;
    for_each_mention(text.tree(), scopes_, [&](const mention& mentioned) {
        found = found || (mentioned.addressed && !mentioned.compile_time);
    }, &program_.function_expressions);
    return found;
}

auto holder_reach::find_address_initializer(const statement& value,
                                            const scope_entry& entry) const
    -> std::pair<const parsed_expression*, scope_point> {
    if (const auto* form = std::get_if<statement::declaration_form>(&value.form)) {
        if (form->declaration && form->declaration->kind == declaration_kind::object &&
            !form->declaration->is_alias && !form->declaration->initializer.empty() &&
            takes_address(form->declaration->initializer)) {
            return {&form->declaration->initializer, scopes_.at(value)};
        }
    }
    else if (const auto* block = std::get_if<statement::block_form>(&value.form)) {
        for (const auto& parameter : block->parameters) {
            if (&parameter.value == entry.declared_parameter &&
                takes_address(parameter.initializer)) {
                return {&parameter.initializer, scopes_.at(parameter)};
            }
        }
    }
    return {};
}

auto holder_reach::reference_initializer(const statement& value,
                                         const scope_entry& entry) const
    -> const parsed_expression* {
    if (const auto* names = std::get_if<statement::destructuring_form>(&value.form)) {
        return !owning_local(entry) ? &names->initializer : nullptr;
    }
    const auto* form = std::get_if<statement::declaration_form>(&value.form);
    if (form == nullptr || !form->declaration) return nullptr;
    const auto& data = *form->declaration;
    return data.kind == declaration_kind::object && !data.is_alias &&
            !data.initializer.empty() &&
            !owning_local(entry)
        ? &data.initializer : nullptr;
}

auto holder_reach::refers_through(const assigned_value& assigned, const scope_entry& entry) const
    -> bool {
    const auto& tree = *assigned.tree;
    const auto& value = *assigned.value;
    // A value of an owning type other than a number, converted into a local
    // that may refer, `views.push_back(std::get<1>(t))`, may refer to what it
    // is a part of.
    const auto type = callees_.types().type_of(tree, value, assigned.point);
    const auto object = type && unaliased(type->type, scopes_, type->point).core().kind !=
        type_kind::fundamental;
    return !owning_local(entry) && (object || !owning_result(tree, value, assigned.point));
}

auto holder_reach::referring_parameter(const statement& block,
                                       const scope_entry& entry) const
    -> const initialized_parameter* {
    const auto* form = std::get_if<statement::block_form>(&block.form);
    if (form == nullptr || entry.kind != scope_model::entry_kind::statement_parameter) {
        return nullptr;
    }
    for (const auto& parameter : form->parameters) {
        if (&parameter.value != entry.declared_parameter) continue;
        return owning_passing(parameter.value.passing) && owning_local(entry) ? nullptr
                                                                              : &parameter;
    }
    return nullptr;
}

auto holder_reach::referring_loop(const scope_entry& entry) const -> const statement* {
    const auto* declared = entry.declared_parameter;
    const auto* loop = declared != nullptr && entry.declaring_statement == nullptr
        ? scopes_.loop_of(*declared) : nullptr;
    if (loop == nullptr) return nullptr;
    return declared->passing != passing_style::copy ||
            !owning_local(entry)
        ? loop : nullptr;
}

auto holder_reach::owning_passing(passing_style passing) -> bool {
    return passing == passing_style::copy || passing == passing_style::move ||
        passing == passing_style::out;
}

auto holder_reach::decider(const scope_entry& entry) const -> const scope_entry* {
    if (entry.name.empty() || entry.name == "_" ||
        entry.name.starts_with(generated_name_prefix)) {
        return nullptr;
    }
    if (const auto type = callees_.types().type_of(entry)) {
        const auto named = unaliased(type->type, scopes_, type->point);
        if (pointer_depth(named) > 0 || is_reference_type(type->type, scopes_, type->point) ||
            known_types::contains_standard_view(named)) {
            return nullptr;
        }
    }
    const auto* declaring = entry.declaring_statement;
    const auto* form = declaring != nullptr
        ? std::get_if<statement::declaration_form>(&declaring->form) : nullptr;
    if (form != nullptr && form->declaration && form->declaration->type.is_wildcard() &&
        !form->declaration->initializer.empty()) {
        const auto& tree = form->declaration->initializer.tree();
        const auto* whole = whole_expression(tree);
        if (whole != nullptr) {
            const auto& value = ungrouped(tree.tokens, *whole);
            if (is_single_name(value) &&
                is_function_expression_name(tree.tokens[value.first].text)) {
                return nullptr;
            }
            if (value.kind == expression_kind::call) {
                const auto name = name_spelling(tree, value.children.front());
                if (name == "std::make_format_args" || name == "std::make_wformat_args") {
                    return nullptr;
                }
            }
        }
    }
    return &entry;
}

auto holder_reach::owning_local(const scope_entry& entry) const -> bool {
    const auto type = callees_.types().type_of(entry);
    if (type && holder_types_.owns_data(*type)) return true;
    const auto* declaring = entry.declaring_statement;
    const auto* form = declaring != nullptr
        ? std::get_if<statement::declaration_form>(&declaring->form) : nullptr;
    if (form == nullptr || !form->declaration || !form->declaration->type.is_wildcard() ||
        form->declaration->initializer.empty()) {
        return false;
    }
    const auto& tree = form->declaration->initializer.tree();
    const auto* whole = whole_expression(tree);
    if (whole == nullptr) return false;
    // A deduced number, `x := a[0]` for `operator[]` returning `forward int`.
    const auto point = scopes_.at(*declaring);
    const auto value = callees_.types().type_of(tree, ungrouped(tree.tokens, *whole), point);
    if (value && pointer_depth(value->type) == 0 &&
        (value->type.core().kind == type_kind::fundamental ||
         callees_.types().enumeration(*value))) {
        return true;
    }
    return owning_result(tree, *whole, point) || owning_closure(tree, *whole);
}

auto holder_reach::owning_closure(const expression_text& tree, const expression& value) const
    -> bool {
    const auto& whole = ungrouped(tree.tokens, value);
    if (!is_single_name(whole)) return false;
    const auto& name = tree.tokens[whole.first].text;
    const auto* found = is_function_expression_name(name)
        ? find_function_expression(program_.function_expressions, name) : nullptr;
    return found != nullptr &&
        std::ranges::all_of(found->captures, [&](const function_expression::capture& captured) {
            const auto* entry = scopes_.declared_as(captured);
            const auto type = entry != nullptr ? callees_.types().type_of(*entry)
                                               : std::nullopt;
            return type && holder_types_.owns_data(*type);
        });
}

auto holder_reach::owning_result(const expression_text& tree, const expression& value,
                                 scope_point point) const -> bool {
    const auto& whole = ungrouped(tree.tokens, value);
    if (whole.kind != expression_kind::call || tree.tokens[whole.op].text != "(") return false;
    if (const auto type = callees_.types().type_of(tree, whole, point);
        type && holder_types_.owns_data(*type)) {
        return true;
    }
    const auto& callee = whole.children.front();
    if (callee.kind != expression_kind::member || callee.children.size() != 2 ||
        (tree.tokens[callee.op].text != "." && tree.tokens[callee.op].text != "..") ||
        !is_single_name(callee.children.back())) {
        return false;
    }
    static constexpr auto sizes = std::array<std::string_view, 7>{
        "size", "ssize", "length", "empty", "count", "contains", "capacity"};
    const auto member = tree.tokens[callee.children.back().first].text;
    const auto object = callees_.types().type_of(tree, callee.children.front(), point);
    if (!object) return false;
    const auto named = unaliased(object->type, scopes_, object->point);
    const auto& names = named.core().components;
    if (pointer_depth(named) != 0 || named.core().kind != type_kind::name ||
        names.size() != 2 || names.front().identifier != "std") {
        return false;
    }
    const auto& kind = names.back().identifier;
    return std::ranges::find(sizes, member) != sizes.end() ||
        (member == "find" && (kind.ends_with("string") || kind.ends_with("string_view")));
}

}  // namespace cppfrontier::safety_detail
