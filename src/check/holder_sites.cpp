// `holder_sites`, the sites of the definite last uses: what the known callees
// and the holders of each mention make of it.

#include "safety_detail.hpp"
#include "../chain.hpp"

namespace cppfrontier::safety_detail {

namespace {

// A mention of a name in an expression text.

// Whether `node` holds a for-comprehension (experiment `comprehension`).
auto holds_comprehension(const expression& node) -> bool {
    return node.kind == expression_kind::comprehension ||
        std::ranges::any_of(node.children, [](const expression& child) {
            return holds_comprehension(child);
        });
}


auto may_be_reference(const type_id& type, const scope_model& scopes, scope_point point) -> bool;

// The number of types `type` is written with: itself and those it names.
auto type_nodes(const type_id& type) -> std::size_t {
    auto result = std::size_t{1};
    for (const auto& child : type.children) result += type_nodes(child);
    for (const auto& component : type.components) {
        for (const auto& argument : component.arguments) result += type_nodes(argument);
    }
    return result;
}

auto local_type(const known_types& types, const scope_model::entry& entry)
    -> std::optional<type_id>;

// What the last uses learn from the callees and holders of each mention
// (`flow::last_use_sources`): the mentions in each text, the uses through the
// holders mentioned there, and the locals whose destructors join.
class holder_sites final : public flow::last_use_sources {
    // The most sets of deciders an item reached keeps (`reachable`).
    static constexpr std::size_t max_decider_sets = 8;

public:
    holder_sites(const ir_program& program, const scope_model& scopes,
                 const known_callees& callees, const experiment_set& experiments,
                 bool known_lvalue_callees)
        : program_{program}, scopes_{scopes}, callees_{callees},
          known_lvalue_callees_{known_lvalue_callees},
          move_only_to_known_callees_{experiments.enabled("move-only-to-known-callees")},
          comprehension_{experiments.enabled("comprehension")} {
        for (const auto& declaration : program.declarations) {
            function_expressions_.emplace(declaration.name, declaration.symbol);
        }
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
            if (value.kind == declaration_kind::type) types_.emplace(value.symbol, &value);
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
        ir_detail::visit_declarations(program.included, [&](const ir_declaration& value) {
            if (value.kind == declaration_kind::type) types_.emplace(value.symbol, &value);
        });
        index_insertions(program);
        index_out_arguments(program);
        index_subscripts(program);
        index_closure_calls(program);
        index_element_writes();
        index_aliases();
    }

    // Indexes `whole` of `tree`, at `point`, when it is an assignment `v = x`
    // or a compound assignment `v += x`, also `std::tie(a, b) = x`.
    auto index_assignment(const expression_text& tree, const expression& whole,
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
                    type && is_holder_type(type->type, type->point), part && observes(type),
                    part ? &assigned_part : nullptr});
        }
    }


    auto sites(const text_key& key, const parsed_expression& text, scope_point point,
               const type_id* constructed) -> const site_list& override {
        if (const auto found = sites_.find(key); found != sites_.end()) return found->second;
        auto& result = sites_[key];
        collect(text, key, point, result, constructed);
        for (auto index = std::size_t{0}; index < result.sites.size(); ++index) {
            const auto* target = result.sites[index].target;
            if (target != nullptr) result.by_target[target].push_back(index);
        }
        return result;
    }


    // For each declaration that a local declared in `statements` refers to,
    // the index of the last such local whose destructor joins a thread or
    // waits for a task, which uses what the thread or task refers to until
    // the end of its scope: of a `std::jthread` or `std::future`, also in a
    // standard container or `std::optional`, or initialized by a call of
    // `std::jthread` or `std::async`.
    auto joined_in(const statement_list& statements)
        -> const std::unordered_map<const scope_entry*, flow::joined_local>& override {
        const auto [found, added] = joined_.try_emplace(&statements);
        if (!added) return found->second;
        const auto joins = [&](const auto& self, const type_id& type) -> bool {
            const auto& core = type.core();
            if (core.kind != type_kind::name || pointer_depth(type) != 0 ||
                core.components.size() != 2 || core.components.front().identifier != "std") {
                return false;
            }
            const auto& last = core.components.back();
            return last.identifier == "jthread" || last.identifier == "future" ||
                std::ranges::any_of(last.arguments, [&](const type_id& argument) {
                    return self(self, argument);
                });
        };
        for (auto index = std::size_t{0}; index < statements.size(); ++index) {
            const auto* form = std::get_if<statement::declaration_form>(&statements[index]->form);
            if (form == nullptr || !form->declaration ||
                form->declaration->kind != declaration_kind::object) {
                continue;
            }
            const auto& data = *form->declaration;
            const auto point = scopes_.at(*statements[index]);
            const auto* whole = data.initializer.empty() ? nullptr
                                                         : whole_expression(data.initializer.tree());
            const auto callee = whole != nullptr && whole->kind == expression_kind::call
                ? name_spelling(data.initializer.tree(), whole->children.front()) : std::string{};
            const auto* entry = scopes_.declared_by(*statements[index]);
            if (entry == nullptr || (!joins(joins, unaliased(data.type, scopes_, point)) &&
                                     callee != "std::jthread" && callee != "std::async")) {
                continue;
            }
            for (const auto& [target, items] : reachable(*entry).by_target) {
                if (target == nullptr || items.empty()) continue;
                auto& joining = found->second[target];
                joining.index = index;
                joining.site.name = reachable(*entry).items[items.front()]->name;
                joining.site.target = target;
                joining.site.holder = data.name;
                joining.site.holder_at = {0, 0};
            }
        }
        return found->second;
    }

    [[nodiscard]] auto stops(const parsed_expression& text, scope_point point) const
        -> bool override {
        return calls_no_return(text.tree(), callees_.types().no_return_functions(),
            [&](std::string name) -> std::optional<std::string> {
                const auto* found = scopes_.lookup(name, point);
                if (found != nullptr &&
                    scopes_.resolve(*found)->kind != scope_model::entry_kind::using_name) {
                    return std::nullopt;
                }
                return scopes_.without_namespace_aliases(std::move(name), point);
            });
    }

    [[nodiscard]] auto standard_lock(const scope_entry& entry) const -> bool override {
        const auto type = local_type(callees_.types(), entry);
        return type && known_types::is_standard_lock(*type);
    }

    [[nodiscard]] auto immovable_standard(const scope_entry& entry) const -> bool override {
        const auto type = local_type(callees_.types(), entry);
        return type && known_types::is_immovable_standard(*type);
    }

    [[nodiscard]] auto may_be_reference(const type_id& type, scope_point point) const
        -> bool override {
        return safety_detail::may_be_reference(type, scopes_, point);
    }

    // Whether forwarding a name of `type` moves an object: its type is not
    // visibly a reference, nor one that a template argument, `decltype` or a
    // template specialization decides, as `std::vector<T>::reference` or an
    // alias template's `std::add_lvalue_reference_t<int>`; a Cpp1 name such
    // as `std::string` is taken for an object type, as is a specialization of
    // a type template declared here or of a standard class template.
    [[nodiscard]] auto forwards_object(const type_id& type, scope_point point) const
        -> bool override {
        const auto* core = &type;
        while (core->kind == type_kind::constant && !core->children.empty()) {
            core = &core->children.front();
        }
        if (core->kind != type_kind::name || core->components.empty() || core->is_dependent ||
            is_reference_type(*core, scopes_, point)) {
            return false;
        }
        for (auto index = std::size_t{0}; index + 1 < core->components.size(); ++index) {
            if (core->components[index].has_arguments) return false;
        }
        auto name = std::string{core->is_global ? "::" : ""};
        for (auto index = std::size_t{0}; index < core->components.size(); ++index) {
            if (index != 0) name += "::";
            name += core->components[index].identifier;
        }
        const auto* entry = scopes_.lookup(name, point);
        if (entry != nullptr) entry = scopes_.resolve(*entry);
        if (!core->components.back().has_arguments) {
            return entry == nullptr || entry->kind != scope_model::entry_kind::template_parameter;
        }
        if (entry != nullptr) {
            return entry->kind == scope_model::entry_kind::type && entry->alias.empty();
        }
        static const auto standard = std::set<std::string_view>{
            "array", "atomic", "basic_string", "basic_string_view", "bitset", "complex", "deque",
            "expected", "forward_list", "function", "initializer_list", "list", "map",
            "move_only_function", "multimap", "multiset", "optional", "pair", "priority_queue",
            "queue", "set", "shared_ptr", "span", "stack", "tuple", "unique_ptr",
            "unordered_map", "unordered_multimap", "unordered_multiset", "unordered_set",
            "variant", "vector", "weak_ptr"};
        return core->components.size() == 2 && core->components.front().identifier == "std" &&
            standard.contains(core->components.back().identifier);
    }

    [[nodiscard]] auto taken_over(const scope_entry& decider) const -> const scope_entry* override {
        const auto found = taken_.find(&decider);
        return found != taken_.end() ? found->second : nullptr;
    }

    // The stand-in for `name` as a `referent::taker`, made once.
    [[nodiscard]] auto taker(const scope_entry& name) const -> const scope_entry* {
        auto& made = takers_[&name];
        if (!made) {
            made = std::make_unique<scope_entry>(name);
            taken_.emplace(made.get(), &name);
        }
        return made.get();
    }

    // Whether `value` of `tree`, at `point`, names a local or parameter of
    // unknown type, which may be a smart pointer (`moves_ownership`).
    [[nodiscard]] auto may_move_ownership(const expression_text& tree, const expression& value,
                                          scope_point point) const -> const scope_entry* {
        if (!is_single_name(value)) return nullptr;
        const auto* target = scopes_.lookup(tree.tokens[value.first].text, point);
        return target != nullptr && target->cpp1 == nullptr && !declared_type_of(*target) &&
                !callees_.types().type_of(*target)
            ? target : nullptr;
    }

    // Whether `entry` may take over a smart pointer of unknown type: its
    // type is unknown or other than a pointer, a reference or a standard view.
    [[nodiscard]] auto unknown_takes(const scope_entry& entry) const -> bool {
        const auto known = callees_.types().type_of(entry);
        if (!known) return true;
        const auto& type = known->type;
        return type.kind != type_kind::pointer && type.kind != type_kind::reference &&
            !known_types::is_standard_view(type);
    }

    [[nodiscard]] auto forwards_element(const scope_entry& entry) const -> std::optional<bool> override {
        const auto known = callees_.types().type_of(entry);
        if (!known) return std::nullopt;
        return forwards_object(known->type, known->point);
    }

private:
    const ir_program& program_;
    const scope_model& scopes_;
    const known_callees& callees_;
    // Whether a last use is kept unmoved where the callee is known to take a
    // non-const lvalue reference (`binds_lvalue_reference`), which without a
    // compile only the translator can tell; see `analyze_safety`.
    bool known_lvalue_callees_;
    // Experiment `move-only-to-known-callees`: without a compile, a call
    // argument is kept unmoved unless the callee is known to take it by value;
    // with one, the decision round decides that, and the plan keeps unmoved
    // only an argument known to be passed `inout`.
    bool move_only_to_known_callees_;
    bool comprehension_;
    std::unordered_map<std::string, symbol_id> function_expressions_;
    // For each statement list, its joining locals (`joined_in`).
    std::unordered_map<const statement_list*,
                       std::unordered_map<const scope_entry*, flow::joined_local>> joined_;
    // The type declarations by symbol, also of the included `.h2` headers,
    // and whether each type refers to objects; see `holder_members`.
    std::unordered_map<symbol_id, const ir_declaration*> types_;
    // The names of the functions of this program, also of the included `.h2`
    // headers, that return a reference (`forwarded_object`).
    std::set<std::string, std::less<>> reference_returns_;
    mutable std::unordered_map<const scope_entry*, bool> holder_types_;
    // Whether each type of this program holds a container iterator; see
    // `holds_container_iterator`.
    mutable std::unordered_map<const scope_entry*, bool> iterator_types_;
    // Whether each type of this program owns its data; see `owning_members`.
    mutable std::unordered_map<const scope_entry*, bool> owning_types_;
    // Whether each function of a deduced return type returns a holder; see `returns_held`.
    mutable std::unordered_map<const ir_declaration*, bool> held_returns_;
    // Likewise a value that observes; see `returns_observing`.
    mutable std::unordered_map<const ir_declaration*, bool> observing_returns_;
    // Whether each local or statement parameter holds a view; see `holds_view`.
    mutable std::unordered_map<const scope_entry*, bool> views_;
    // Whether each local or statement parameter holds an address or a view;
    // see `holds_referent`.
    mutable std::unordered_map<const scope_entry*, bool> holders_;
    // The value of each assignment `x = value;` to a local or statement
    // parameter, or with `part`, to a member or element of one or an
    // argument that inserts into it (`index_insertions`), or with `out`, an
    // argument of a call that passes it `out` (`index_out_arguments`).
    struct assigned_value final {
        const expression_text* tree;
        const expression* value;
        scope_point point;
        bool part;
        bool out = false;
        // A part whose type refers to objects, as a view does.
        bool referring_part = false;
        // A part that observes a smart pointer given it (`observes`), `h.w`
        // for a member `w: std::weak_ptr<T>`.
        bool observing_part = false;
        // The part the value is made into, `h.m` or `h.items` for
        // `h.items.push_back(s)`, whose type `copied_whole` checks; null for
        // the whole local.
        const expression* into = nullptr;
    };
    std::unordered_map<const scope_entry*, std::vector<assigned_value>> assignments_;
    // The values assigned through the pointers each local holds
    // (`element_holder`), which `index_element_writes` assigns to what they
    // point to.
    std::unordered_map<const scope_entry*, std::vector<assigned_value>> element_writes_;
    // The locals the pointers each local holds point to (`element_pointees`).
    mutable std::unordered_map<const scope_entry*, std::vector<const scope_entry*>>
        element_pointees_;
    // The mentions of names that each binding refers to (`referents`).
    std::unordered_map<const scope_entry*, std::vector<referent>> referents_;
    // Whether each binding observes (`observes`).
    mutable std::unordered_map<const scope_entry*, bool> observes_;
    // The stand-ins for names of unknown type put whole into a part
    // (`taker`), and the name each stands in for.
    mutable std::unordered_map<const scope_entry*, std::unique_ptr<scope_entry>> takers_;
    mutable std::unordered_map<const scope_entry*, const scope_entry*> taken_;
    // For each binding, its reachable list, shared by the bindings of a
    // strongly connected component.
    std::unordered_map<const scope_entry*, std::shared_ptr<const reachable_list>> reachable_;
    // The mentions in each text (`sites`).
    std::map<text_key, site_list> sites_;
    // The initializer of each local or statement parameter that takes an
    // address; see `address_initializer`.
    mutable std::unordered_map<const scope_entry*,
                               std::pair<const parsed_expression*, scope_point>> addresses_;

    // The mentions in a text at `point`, each with the declaration it names.
    // The initializer of a declaration of type `constructed`, `v: T = x` or
    // `v: T = (x, y)`, passes its values to a constructor of `T`.
    auto collect(const parsed_expression& text, const text_key& key, scope_point point,
                 site_list& listed, const type_id* constructed) -> void {
        auto& output = listed.sites;
        // The candidates of each call, which each of its arguments asks for.
        auto calls = std::unordered_map<const expression*, call_candidates>{};
        const auto candidates = [&](const mention& value) -> const call_candidates& {
            const auto* call = value.callee_of != nullptr ? value.callee_of : value.call;
            const auto found = calls.find(call);
            if (found != calls.end()) return found->second;
            return calls.emplace(call, callees_.candidates(value, point)).first->second;
        };
        // The constructor arguments of the initializer by their tokens.
        auto arguments = std::unordered_map<std::size_t, std::size_t>{};
        auto constructors = call_candidates{};
        const auto* whole = constructed != nullptr ? whole_expression(text.tree()) : nullptr;
        if (whole != nullptr) {
            const auto list = whole->kind == expression_kind::group && whole->children.size() != 1;
            const auto count = list ? whole->children.size() : 1;
            for (auto index = std::size_t{0}; index < count; ++index) {
                const auto& item = list ? whole->children[index] : *whole;
                if (is_single_name(item)) arguments.emplace(item.first, index + 1);
            }
            if (!arguments.empty()) {
                constructors = callees_.types().constructors({*constructed, point}, count);
            }
        }
        // A member path `x.m` that is a whole argument passes a part of `x`:
        // the mention as that argument.
        const auto part_argument = [](const mention& value) {
            auto whole = value;
            whole.call = value.member_call;
            whole.argument = value.member_argument;
            return whole;
        };
        const auto passes_inout = [&](const mention& value, const scope_entry* target) {
            // A member path passed `inout` passes a part of `x`, unless a
            // member on it is of unknown type or may be a reference, which
            // refers elsewhere.
            if (value.member_call != nullptr) {
                for (const auto* node = value.member_path;
                     node != nullptr && node->kind == expression_kind::member;
                     node = &node->children.front()) {
                    const auto type = callees_.types().type_of(*value.text, *node, point);
                    if (!type || (safety_detail::may_be_reference(
                                      type->type, callees_.types().scopes(), type->point) &&
                                  !known_types::is_owning_standard(type->type))) {
                        return false;
                    }
                }
                const auto whole = part_argument(value);
                return known_callees::passes_inout(whole, candidates(whole));
            }
            const auto found = arguments.find(value.token);
            const auto declaration = value.text == &text.tree() && found != arguments.end();
            const auto& called = declaration ? constructors : candidates(value);
            auto argument = value;
            if (declaration) argument.argument = found->second;
            if (called.constructed == nullptr) return known_callees::passes_inout(argument, called);
            // A copy or move function takes an argument of the type, and one
            // of another type calls a constructor that takes it as it is.
            if (may_be_of(target, *called.constructed)) {
                return !called.implicitly_copied && known_callees::passes_inout(argument, called);
            }
            auto others = called;
            std::erase_if(others.functions, [](const ir_declaration* function) {
                using enum ir_declaration::special_member_kind;
                const auto kind = function->special_member;
                return kind == copy_constructor || kind == move_constructor ||
                    kind == copy_assignment || kind == move_assignment;
            });
            return known_callees::passes_inout(argument, others);
        };
        // A member path passed `move` is an rvalue only when `x` is moved.
        const auto passes_move = [&](const mention& value) {
            if (value.member_call == nullptr) {
                return known_callees::passes_move(value, candidates(value));
            }
            const auto whole = part_argument(value);
            return known_callees::passes_move(whole, candidates(whole));
        };
        // A lock refers to the mutex it is made from, `std::unique_lock(m)`
        // or `lk: std::lock_guard<M> = (m)`, until its scope ends.
        const auto constructs_lock = [&](const mention& value) {
            if (value.call != nullptr && value.call->kind == expression_kind::call &&
                value.argument != 0 && value.call->children.front().kind == expression_kind::name) {
                const auto& callee = value.call->children.front();
                if (known_types::is_standard_lock(unaliased(
                        parse_type(value.text->tokens, callee.first, callee.last), scopes_, point))) {
                    return true;
                }
            }
            return value.text == &text.tree() && arguments.contains(value.token) &&
                known_types::is_standard_lock(unaliased(*constructed, scopes_, point));
        };
        // A declaration `r: std::atomic_ref<int> = (n);` binds `n` to a
        // non-const lvalue reference.
        const auto constructs_atomic_ref = [&](const mention& value) {
            return value.text == &text.tree() && arguments.contains(value.token) &&
                is_atomic_ref(*constructed, point);
        };
        // The token ranges of the calls of a macro of the file, which may
        // evaluate an argument more than once.
        auto macro_calls = std::vector<std::pair<std::size_t, std::size_t>>{};
        if (!program_.cpp1.macros.empty()) {
            const auto& tree = text.tree();
            const auto visit = [&](const auto& self, const expression& node) -> void {
                if (node.kind == expression_kind::call && tree.tokens[node.op].text == "(" &&
                    is_single_name(node.children.front()) &&
                    program_.cpp1.macros.contains(tree.tokens[node.first].text)) {
                    macro_calls.emplace_back(node.first, node.last);
                }
                for (const auto& child : node.children) self(self, child);
            };
            visit(visit, tree.root);
        }
        // The sites and uses through holders added for a mention.
        const auto added = [&](std::size_t first, std::size_t first_held, const auto& change) {
            for (auto site = first; site < output.size(); ++site) change(output[site]);
            for (auto held = first_held; held < listed.held.size(); ++held) {
                change(listed.held[held].use);
            }
        };
        for_each_mention(text.tree(), scopes_, [&](const mention& value) {
            const auto first = output.size();
            const auto first_held = listed.held.size();
            if (is_function_expression_name(value.name())) {
                add_captures(value.name(), listed);
                // The captures are evaluated in the inspect alternatives holding the expression.
                added(first, first_held, [&](use_site& site) {
                    auto& alternatives = site.alternatives;
                    alternatives.insert(alternatives.begin(), value.alternatives.begin(),
                                        value.alternatives.end());
                    auto& tests = site.tests;
                    tests.insert(tests.begin(), value.tests.begin(), value.tests.end());
                });
            }
            else {
                const auto* target = named_at(scopes_, value.name(), point);
                const auto& tokens = value.text->tokens;
                const auto indexed = value.token + 2 < tokens.size() &&
                    tokens[value.token + 1].text == "..." && tokens[value.token + 2].text == "[";
                const auto inout = passes_inout(value, target);
                output.push_back({key, value.path, value.name(), target, value.expanded,
                                  value.function_name, false,
                                  value.subject || indexed || value.operand ||
                                      ranges_argument(value) ||
                                      (move_only_to_known_callees_ &&
                                       (known_lvalue_callees_ || inout) &&
                                       unmoved(value, target, candidates(value))) ||
                                      (!inout && known_callees::may_take_inout_this(
                                                     value, candidates(value))) ||
                                      binds_holder(value, target, candidates(value)) ||
                                      (known_lvalue_callees_ &&
                                       (binds_lvalue_reference(value, point, candidates(value)) ||
                                        constructs_atomic_ref(value) || constructs_lock(value))),
                                  value.alternatives});
                output.back().subject_of = value.subject_of;
                output.back().tests = value.tests;
                for (const auto& [inspect, alternative] : value.alternatives) {
                    const auto parts = inspect_alternative_of(tokens, *alternative);
                    if (parts.binding == nullptr && parts.destructuring == nullptr) {
                        output.back().after_subject.push_back(inspect);
                    }
                }
                const auto at = text.position_of(value.path.front());
                if (inout && at) {
                    output.back().inout_argument = interpolated_span(text, value.path)
                        .value_or(token_span(text, value.path.front(), {*at, *at}));
                }
                if (at && value.role != mention_role::moved && passes_move(value)) {
                    output.back().move_argument = interpolated_span(text, value.path)
                        .value_or(token_span(text, value.path.front(), {*at, *at}));
                }
                else if (at && value.role != mention_role::moved && value.path.size() == 1 &&
                         value.call != nullptr && value.call->kind == expression_kind::call &&
                         value.callee_of == nullptr && value.argument != 0 &&
                         target != nullptr && move_only(*target) &&
                         may_copy(value, candidates(value))) {
                    output.back().move_only_argument =
                        token_span(text, value.path.front(), {*at, *at});
                }
                // Assigning a name reads none of what it refers to, but
                // assigning an inserter inserts into its container.
                // The mentions of what the holder refers to (`referents`),
                // and of what each name they mention refers to in turn, are
                // unmoved uses.
                if (output.back().target != nullptr &&
                    (value.role != mention_role::assigned || inserter(*output.back().target))) {
                    auto use = use_site{key, {}, {}, nullptr, false, false, false, true};
                    use.holder = value.name();
                    if (at) use.holder_at = *at;
                    listed.held.push_back(
                        {output.size(), &reachable(*output.back().target), std::move(use)});
                }
            }
            if (value.compile_time) {
                added(first, first_held, [](use_site& site) { site.compile_time = true; });
            }
            // A function expression's captures are taken each time it is evaluated.
            if (value.expanded || std::ranges::any_of(macro_calls, [&](const auto& call) {
                    return call.first <= value.path.front() && value.path.front() < call.second;
                })) {
                added(first, first_held, [](use_site& site) { site.expanded = true; });
            }
        });
    }

    // Whether the object `entry` is of a type known to be move-only: a type
    // of this program with a move constructor and no copy constructor,
    // `std::unique_ptr`, `std::move_only_function`, `std::thread`,
    // `std::jthread`, `std::future`, `std::promise` or `std::packaged_task`,
    // also through a type alias.
    [[nodiscard]] auto move_only(const scope_entry& entry) const -> bool {
        const auto type = callees_.types().type_of(entry);
        if (!type) return false;
        const auto named = unaliased(type->type, scopes_, type->point);
        const auto& core = named.core();
        if (core.kind != type_kind::name || pointer_depth(named) != 0) return false;
        if (core.components.size() == 2 && core.components.front().identifier == "std") {
            static constexpr auto standard = std::array<std::string_view, 7>{
                "unique_ptr", "move_only_function", "thread", "jthread", "future", "promise",
                "packaged_task"};
            return std::ranges::find(standard, core.components.back().identifier) !=
                standard.end();
        }
        const auto* declared = callees_.types().declared_type({named, type->point});
        const auto found = declared != nullptr ? types_.find(declared->symbol) : types_.end();
        if (found == types_.end()) return false;
        const auto has = [&](ir_declaration::special_member_kind kind) {
            return std::ranges::any_of(found->second->members, [&](const ir_declaration& member) {
                return member.special_member == kind;
            });
        };
        using enum ir_declaration::special_member_kind;
        return has(move_constructor) && !has(copy_constructor);
    }

    // Whether a candidate of the call that `value` is a whole argument of
    // may copy it: an unseen function, or one that takes it `copy`.
    [[nodiscard]] static auto may_copy(const mention& value, const call_candidates& candidates)
        -> bool {
        return candidates.unseen_function || candidates.cpp1_named ||
            candidates.functions.empty() ||
            candidates.any_binds(value.argument, [](const parameter& found) {
                return found.passing == passing_style::copy;
            });
    }

    // Whether a mention is a whole argument, naming `target`, that a
    // candidate binds to a parameter of a holder type (`is_holder_type`) other
    // than its own, as `std::span<int>`, which refers to the argument, so
    // moving it would leave the parameter referring to an expiring object, or
    // not bind at all.
    [[nodiscard]] auto binds_holder(const mention& value, const scope_entry* target,
                                    const call_candidates& candidates) const -> bool {
        const auto type = target != nullptr ? callees_.types().type_of(*target) : std::nullopt;
        return value.call != nullptr && value.callee_of == nullptr &&
            candidates.any_binds(value.argument, [&](const parameter& found) {
                const auto* entry = scopes_.declared_as(found);
                return entry != nullptr && is_holder_type(found.type, entry->point()) &&
                    !(type && same_class_type(*type, {found.type, entry->point()}));
            });
    }

    // For translation without a compile (`known_lvalue_callees_`), whether a
    // mention is a whole argument, of a call of no function of this program,
    // that binds a parameter known to be a non-const lvalue reference, which
    // an rvalue cannot bind, so that it is not moved: one of
    // every function of its name that Cpp1 lines declare, also the receiver
    // of a UFCS call of one, or of every member function of its name of the
    // Cpp1 class of a UFCS call's receiver (`cpp1_call_writes`); the
    // first argument of `std::exchange`, either of `std::swap`, any of
    // `std::tie` or `std::make_format_args` (also `make_wformat_args`), the
    // string of `std::getline`, that of `std::ref`, `std::cref` or
    // `std::as_const`, whose rvalue overloads are deleted, or of a
    // `std::atomic_ref` constructor, also a typed value
    // `:std::atomic_ref<int> = n`; the argument of a member `swap`, the
    // expected value of a member
    // `compare_exchange_strong` or `compare_exchange_weak`, and the
    // generator of `std::generate_canonical` or of a call `d(gen)` of a
    // standard random number distribution `d`.
    [[nodiscard]] auto binds_lvalue_reference(const mention& value, scope_point point,
                                              const call_candidates& candidates) const -> bool {
        if (value.call == nullptr || value.callee_of != nullptr || value.spread ||
            !candidates.functions.empty()) {
            return false;
        }
        const auto& tree = *value.text;
        const auto& call = *value.call;
        if (call.kind == expression_kind::typed_value) {
            const auto& type = call.children.front();
            return value.argument == 1 &&
                is_atomic_ref(parse_type(tree.tokens, type.first, type.last), point);
        }
        if (call.kind != expression_kind::call) return false;
        if (cpp1_call_writes(tree, call, value.argument, point, true)) return true;
        if (value.argument == 0) return false;
        const auto& callee = ungrouped(tree.tokens, call.children.front());
        if (callee.kind == expression_kind::member && tree.tokens[callee.op].text == "." &&
            callee.children.size() == 2) {
            const auto member = name_spelling(tree, callee.children.back());
            return value.argument == 1 &&
                (member == "swap" || member == "compare_exchange_strong" ||
                 member == "compare_exchange_weak");
        }
        const auto name = std_function_name(tree, call, point);
        if (name == "tie" || name == "make_format_args" || name == "make_wformat_args") {
            return true;
        }
        if (value.argument == 1) {
            const auto object = callees_.types().type_of(tree, callee, point);
            if (object && std_type_name(object->type, object->point).ends_with("_distribution")) {
                return true;
            }
        }
        return (name == "swap" && value.argument <= 2) ||
            (name == "getline" && value.argument == 2) ||
            (value.argument == 1 &&
             (name == "exchange" || name == "ref" || name == "cref" || name == "as_const" || name == "atomic_ref" ||
              name == "generate_canonical"));
    }

    // The name `X` of `type`, at `point`, when it is `std::X` or a
    // specialization of it, also through an alias; else empty.
    [[nodiscard]] auto std_type_name(const type_id& type, scope_point point) const -> std::string {
        const auto named = in_std(unaliased(type, scopes_, point), scopes_, point);
        const auto& names = named.core().components;
        return named.core().kind == type_kind::name && pointer_depth(named) == 0 &&
                names.size() == 2 && names[0].identifier == "std"
            ? names[1].identifier : std::string{};
    }

    // Whether `type`, at `point`, is `std::atomic_ref<T>`, also through an alias.
    [[nodiscard]] auto is_atomic_ref(const type_id& type, scope_point point) const -> bool {
        return std_type_name(type, point) == "atomic_ref";
    }

    // Whether `target` may be of type `constructed`: its type is unknown, that type
    // or a type with bases.
    [[nodiscard]] auto may_be_of(const scope_entry* target, const scope_entry& constructed) const
        -> bool {
        const auto& types = callees_.types();
        const auto type = target != nullptr ? types.type_of(*target) : std::nullopt;
        if (!type) return true;
        if (types.is_scalar(*type)) return false;
        const auto* declared = types.declared_type(*type);
        if (declared != nullptr) declared = scopes_.aliased(*declared);
        return declared == nullptr || declared == &constructed || !declared->bases.empty();
    }

    // Whether a mention is a whole argument of a call of a function of
    // `std::ranges` other than a view type `X_view`: an algorithm, which
    // only reads or rearranges its range, and given an rvalue range returns
    // `std::ranges::dangling` for an iterator into it.
    [[nodiscard]] static auto ranges_argument(const mention& value) -> bool {
        if (value.call == nullptr || value.call->kind != expression_kind::call ||
            value.argument == 0 || value.call->children.front().kind != expression_kind::name) {
            return false;
        }
        const auto& callee = value.call->children.front();
        const auto type = parse_type(value.text->tokens, callee.first, callee.last);
        const auto& names = type.core().components;
        return type.core().kind == type_kind::name && names.size() == 3 &&
            names[0].identifier == "std" && names[1].identifier == "ranges" &&
            !names[2].identifier.ends_with("_view");
    }

    // Whether a mention is a whole argument of a call whose callee is not
    // known to take it by value or rvalue reference: a function or type of
    // this program whose viable overloads or constructors all have a `copy`,
    // `move` or `forward` parameter there. A typed value `:T = x` is not a
    // call. The receiver of a UFCS call `x.f()` is its first
    // argument, which a `move this` member function takes by value, and so
    // is the implicit `this` of an unqualified member call `f()`.
    [[nodiscard]] static auto unmoved(const mention& value, const scope_entry* target,
                                      const call_candidates& candidates) -> bool {
        if (value.callee_of != nullptr) {
            return target != nullptr && target->kind == scope_model::entry_kind::function &&
                !known_callees::passes_by_value(value, candidates);
        }
        return value.call != nullptr && value.call->kind == expression_kind::call &&
            !known_callees::passes_by_value(value, candidates);
    }

    // The used referents reachable from `root` through the names its
    // referents mention, each mention once. Bindings that reach each other,
    // `v.push_back(b&)` where the call may also write `v` into `b`, form a
    // strongly connected component (Tarjan's algorithm, without recursion)
    // that shares one list, built once from their referents and the lists of
    // the names outside it they mention, so a chain of bindings that each
    // refer to the one before costs its length.
    auto reachable(const scope_entry& root) -> const reachable_list& {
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

    // A binding refers to its pattern test's subject, an `in`, `inout` or
    // `forward` statement parameter and a local or statement parameter whose
    // type is visibly a reference or a standard view, or whose initializer is
    // an iterator into a container (`iterates_elements`), to its initializer, and one whose
    // initializer takes an address to the operands of the `&`, so a mention of
    // it is also an unmoved use of the names the subject mentions. The
    // mentions there, each with whether it is such a use.
    auto referents(const scope_entry& binding) -> const std::vector<referent>& {
        if (const auto found = referents_.find(&binding); found != referents_.end()) {
            return found->second;
        }
        auto& output = referents_[&binding];
        // A value assigned to it refers as an initializer does.
        if (const auto found = assignments_.find(&binding); found != assignments_.end()) {
            for (const auto& assigned : found->second) {
                if (!refers_through(assigned, binding)) continue;
                // A smart pointer inserted is taken over, so not used, but
                // what its object refers to is.
                // A member of unknown type, `c.w` of a Cpp1 class, may
                // observe, so it is decided by its object's type, unless the
                // value is a `std::unique_ptr`, which nothing observes.
                const auto unknown_member = assigned.into != nullptr &&
                    assigned.into->kind == expression_kind::member &&
                    !callees_.types().type_of(*assigned.tree, *assigned.into, assigned.point) &&
                    !moves_ownership(*assigned.tree, *assigned.value, assigned.point, true);
                const auto may_own = !observes(binding) && !assigned.observing_part && !unknown_member;
                const auto takes = assigned.part && may_own;
                const auto taken_over =
                    takes && moves_ownership(*assigned.tree, *assigned.value, assigned.point);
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
                        : declared_type_of(binding);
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
        const auto* whole = reference != nullptr && !observes(binding) ? whole_expression(tree)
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
                             : moves_ownership(tree, named, point)) &&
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
                                                 declared_type_of(binding), deduced)),
                              nullptr, made,
                              target != nullptr && taken_over(value, true) ? taker(*target)
                                                                           : nullptr});
        }, &program_.function_expressions);
        return output;
    }

    // Whether `value` is a whole capture `x$` of a function expression,
    // which copies `x` into the closure, so the closure refers to what `x`
    // refers to but not to it.
    [[nodiscard]] static auto captured_whole(const mention& value) -> bool {
        if (value.capture == nullptr || value.addressed ||
            value.text != &value.capture->tree()) {
            return false;
        }
        const auto& tree = value.capture->tree();
        const auto* whole = whole_expression(tree);
        return whole != nullptr && is_single_name(ungrouped(tree.tokens, *whole)) &&
            ungrouped(tree.tokens, *whole).first == value.token;
    }

    // Whether `mentioned`, which names `target`, is the whole value `value`
    // made into, or into a part of, a value of type `made` that copies it:
    // `made` is `target`'s type (`same_type`, as for a local deduced from
    // it), its class type or a standard class template other
    // than a view with it as the argument the value goes into: a map's key
    // or mapped type by the value's position (`map_element`), else one of
    // its arguments when no other argument refers to objects
    // (`is_holder_type`), which the value might convert to instead. The
    // copy refers to what `target` refers to but not to it: `y: node = (x)`,
    // `y = x`, `v.push_back(x)` for a `std::vector<node>` `v`, `o = x` for a
    // `std::optional<node>` `o` and `m.emplace(k, x)` for a
    // `std::map<std::string, node>` `m`, but not `e = s` for a
    // `std::expected<std::string_view, std::string>` `e`.
    [[nodiscard]] auto copied_whole(const expression_text& tree, const expression& value,
                                    const mention& mentioned, const scope_entry* target,
                                    const std::optional<known_type>& made,
                                    bool same_type = false) const -> bool {
        const auto& named = ungrouped(tree.tokens, value);
        if (target == nullptr || mentioned.path.size() != 1 || mentioned.addressed ||
            !is_single_name(named) || named.first != mentioned.token) {
            return false;
        }
        if (same_type) return true;
        if (!made) return false;
        const auto type = declared_type_of(*target);
        if (!type) return false;
        if (same_class_type(*type, *made)) return true;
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
            return same_class_type(*type, {argument, made->point});
        };
        const auto element = components.back().identifier.ends_with("map")
            ? map_element(tree, mentioned) : std::nullopt;
        if (element) return *element < arguments.size() && holds(arguments[*element]);
        return std::ranges::any_of(arguments, holds) &&
            std::ranges::all_of(arguments, [&](const type_id& argument) {
                return holds(argument) || !is_holder_type(argument, made->point);
            });
    }

    // The template argument of a map that the argument `mentioned` of an
    // insertion into it is made into: 0 for its key, `m[k]`, `k` of
    // `m.emplace(k, v)`, `m.try_emplace(k, v)` or `m.insert_or_assign(k, v)`
    // and of their hinted `m.emplace_hint(h, k, v)` and
    // `m.insert_or_assign(h, k, v)`, and 1 for its mapped value `v` there.
    [[nodiscard]] static auto map_element(const expression_text& tree, const mention& mentioned)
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

    // Whether `first` and `second` name one class type, `const` aside.
    [[nodiscard]] auto same_class_type(const known_type& first, const known_type& second) const
        -> bool {
        const auto core = [&](const known_type& known) {
            auto result = unaliased(known.type, scopes_, known.point).core();
            std::erase_if(result.text, [](char c) { return c == ' '; });
            return result;
        };
        const auto from = core(first);
        const auto to = core(second);
        return from.kind == type_kind::name && to.kind == type_kind::name &&
            from.text == to.text &&
            callees_.types().declared_type({from, first.point}) ==
                callees_.types().declared_type({to, second.point});
    }

    // The type of `entry`, and of a type `decltype(p)` that of the local `p`.
    [[nodiscard]] auto declared_type_of(const scope_entry& entry) const
        -> std::optional<known_type> {
        const auto type = callees_.types().type_of(entry);
        return type ? std::optional{undecltyped(*type)} : std::nullopt;
    }

    // `type`, or of a type `decltype(p)` the type of the local `p`.
    [[nodiscard]] auto undecltyped(known_type type) const -> known_type {
        // The locals followed: `decltype(p)` of a `p` that leads back to itself stays.
        auto followed = chain<const scope_entry*>{};
        while (true) {
            const auto named = unaliased(type.type, scopes_, type.point);
            const auto& core = named.core();
            auto operand = std::string_view{core.text};
            if (core.kind != type_kind::decltype_of || !operand.starts_with("decltype(") ||
                !operand.ends_with(")")) {
                break;
            }
            operand = operand.substr(9, operand.size() - 10);
            while (operand.starts_with(' ')) operand.remove_prefix(1);
            while (operand.ends_with(' ')) operand.remove_suffix(1);
            const auto* source = scopes_.lookup(operand, type.point);
            if (source == nullptr || source->cpp1 != nullptr || !followed.add(source)) break;
            const auto next = callees_.types().type_of(*source);
            if (!next || next->type.text == type.type.text) break;
            type = *next;
        }
        return type;
    }

    // Whether `value`, at `point`, is the name of a `std::unique_ptr` or
    // `std::shared_ptr`, which a container or part it is inserted into or
    // assigned to takes over with the object it owns, so what it is put in
    // does not refer to it: `nodes.push_back(n)`; with `unique_only`, of a
    // `std::unique_ptr`.
    [[nodiscard]] auto moves_ownership(const expression_text& tree, const expression& value,
                                       scope_point point, bool unique_only = false) const -> bool {
        if (!is_single_name(value)) return false;
        const auto* target = scopes_.lookup(tree.tokens[value.first].text, point);
        const auto type = target != nullptr ? declared_type_of(*target) : std::nullopt;
        if (!type) return false;
        const auto named = unaliased(type->type, scopes_, type->point);
        const auto& core = named.core();
        return core.kind == type_kind::name && pointer_depth(named) == 0 &&
            core.components.size() == 2 && core.components.front().identifier == "std" &&
            (core.components.back().identifier == "unique_ptr" ||
             (!unique_only && core.components.back().identifier == "shared_ptr"));
    }

    // Whether `value` names a local of unknown type whose initializer, or
    // that of the local it is a copy of (`copied_local`), is a call.
    [[nodiscard]] auto made_by_call(const expression_text& tree, const expression& value,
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

    // Whether what a value makes, at `point`, may refer to `target`, which
    // it mentions as `mentioned`. Moving a number or pointer copies it, so
    // what is made from one refers to it only through its address, `x&`, or,
    // for a number, as an argument that a call may take by reference: not
    // as an operand of an operator that no operator function of this program
    // takes otherwise, nor as an argument that each candidate takes `in` or
    // `copy`. What a pointer points to is a referent of its own. Another
    // value that each candidate of a call takes `copy` or `move` as its own
    // type is copied or moved into the parameter, so what the call makes
    // refers to what it refers to but not to it. An enumeration of this
    // program is a number. With experiment `owning-last-use`, a standard
    // view is held as a number is, and `move x` is not held, since the
    // programmer asked for the move. A whole argument of
    // `std::format_to(out, f, args...)` or `std::format_to_n(out, n, f, args...)`
    // other than `out`, which the result refers to, is formatted, not held.
    [[nodiscard]] auto held(const mention& mentioned, const scope_entry* target,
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
                        same_class_type(*type, {found.type, entry->point()});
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

    // The initializer of the local or statement parameter `entry` that
    // `value` declares, with its point, when it takes an address, `x&`, also
    // in a capture `x&$`.
    [[nodiscard]] auto address_initializer(const statement& value,
                                           const scope_entry& entry) const
        -> std::pair<const parsed_expression*, scope_point> {
        const auto [found, added] = addresses_.try_emplace(&entry);
        if (added) found->second = find_address_initializer(value, entry);
        return found->second;
    }

    // Whether `text` takes an address, `x&` or `std::addressof(x)`, also in a capture `x&$`.
    [[nodiscard]] auto takes_address(const parsed_expression& text) const -> bool {
        auto found = false;
        for_each_mention(text.tree(), scopes_, [&](const mention& mentioned) {
            found = found || (mentioned.addressed && !mentioned.compile_time);
        }, &program_.function_expressions);
        return found;
    }

    [[nodiscard]] auto find_address_initializer(const statement& value,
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

    // The initializer of the local that `value` declares when its type is
    // visibly a reference or a standard view, or it observes smart pointers
    // (`observes`), or the initializer constructs
    // a standard view, holds a comprehension or names a local that holds an
    // address or a view (`copies_holder`), which refers to the objects the
    // initializer names.
    [[nodiscard]] auto reference_initializer(const statement& value,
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

    // Whether a part of `text`, at `point`, refers to objects that the text
    // names: the whole text, an element of a whole list `(a, b)`, an
    // argument of a whole call `std::pair(v, 1)` whose result is not known
    // to be a number or to own its data (`owning_standard_result`), or the capture `x$` of a function expression in it,
    // that holds them (`holds_whole`).
    [[nodiscard]] auto holds_part(const parsed_expression& text, scope_point point) const
        -> bool {
        const auto& tree = text.tree();
        return holds_part(tree, whole_expression(tree), {0, tree.tokens.size()}, point);
    }

    // The same for the value `whole` of `tree`, or, when it is null, for
    // the captures in the tokens [`tokens.first`, `tokens.second`).
    [[nodiscard]] auto holds_part(const expression_text& tree, const expression* whole,
                                  std::pair<std::size_t, std::size_t> tokens,
                                  scope_point point) const -> bool {
        if (whole != nullptr) {
            const auto number = [&] {
                if (whole->kind != expression_kind::call) return false;
                if (owning_standard_result(tree, *whole, point)) return true;
                const auto type = callees_.types().type_of(tree, *whole, point);
                return type && pointer_depth(type->type) == 0 &&
                    (type->type.core().kind == type_kind::fundamental ||
                     callees_.types().enumeration(*type));
            };
            if (holds_whole(tree, *whole, point) ||
                ((whole->kind == expression_kind::group || whole->kind == expression_kind::call) &&
                 !number() &&
                 std::ranges::any_of(element_parts(*whole), [&](const expression& element) {
                     return holds_whole(tree, ungrouped(tree.tokens, element), point);
                 }))) {
                return true;
            }
        }
        // A capture that holds them, or names a local that observes
        // (`observes`), `h$` for `h := std::weak_ptr(o);`.
        auto found = false;
        for_each_mention(tree, scopes_, [&](const mention& value) {
            const auto at = value.path.front();
            const auto* capture = found || value.capture == nullptr || at < tokens.first ||
                    at >= tokens.second
                ? nullptr : whole_expression(value.capture->tree());
            if (capture == nullptr) return;
            const auto& captured = value.capture->tree();
            const auto* named = is_single_name(*capture)
                ? scopes_.lookup(captured.tokens[capture->first].text, point) : nullptr;
            found = holds_whole(captured, *capture, point) ||
                (named != nullptr && observes(*named));
        }, &program_.function_expressions);
        return found;
    }

    // Whether a value assigned to the local or statement parameter `entry`,
    // or to a part of it, refers to the objects it names, as its initializer
    // would: unless `entry` is known to own its data (`owning_local`) or the
    // value is a number or owns its data (`owning_result`).
    [[nodiscard]] auto refers_through(const assigned_value& assigned, const scope_entry& entry) const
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

    // Whether an assignment to `entry` makes it refer to objects (`refers_through`).
    [[nodiscard]] auto assigned_referent(const scope_entry& entry) const -> bool {
        const auto found = assignments_.find(&entry);
        return found != assignments_.end() &&
            std::ranges::any_of(found->second, [&](const assigned_value& assigned) {
                return refers_through(assigned, entry);
            });
    }

    // Whether `whole`, at `point`, constructs a view (`constructs_view`),
    // holds an iterator into a container (`holds_iterator`), copies a
    // holder (`copies_holder`), calls a function that may return one
    // (`returns_holder`) or is an inspect whose result type is a holder
    // (`holder_result`), `inspect b -> std::string_view { ... }`, or one of
    // whose alternative values holds them, `inspect b -> decltype(v) { is _ = v; }`,
    // or is a member of a call's result that does, or a binder with a bound
    // argument that does, or calls a macro of the file.
    [[nodiscard]] auto holds_whole(const expression_text& tree, const expression& whole,
                                   scope_point point) const -> bool {
        if (whole.kind == expression_kind::inspect && whole.children.size() > 1) {
            return holder_result(parse_type(tree.tokens, whole.children[1].first,
                                            whole.children[1].last), point) ||
                std::any_of(whole.children.begin() + 2, whole.children.end(),
                            [&](const expression& alternative) {
                    if (alternative.kind != expression_kind::alternative) return false;
                    const auto* value = inspect_alternative_of(tree.tokens, alternative).value;
                    return value != nullptr &&
                        holds_whole(tree, ungrouped(tree.tokens, *value), point);
                });
        }
        // A member of a call's result that holds them, `f(s).r` for
        // `f: (s: std::string) -> (r: std::string_view, n: int)`, other than
        // a number.
        if (whole.kind == expression_kind::member && whole.children.size() == 2 &&
            tree.tokens[whole.op].text == ".") {
            const auto& object = ungrouped(tree.tokens, whole.children.front());
            if (object.kind == expression_kind::call && holds_whole(tree, object, point)) {
                const auto type = callees_.types().type_of(tree, whole, point);
                if (!type || pointer_depth(type->type) != 0 ||
                    type->type.core().kind != type_kind::fundamental) {
                    return true;
                }
            }
        }
        // A binder holds what its bound arguments hold,
        // `std::bind_front(f, std::ref(s))` (`binder_call`).
        if (binder_call(tree, whole, point) &&
            std::ranges::any_of(element_parts(whole), [&](const expression& argument) {
                return holds_whole(tree, ungrouped(tree.tokens, argument), point);
            })) {
            return true;
        }
        // A macro of the file may expand to anything, `VIEW(s)` to a view of `s`.
        const auto macro_call = whole.kind == expression_kind::call &&
            tree.tokens[whole.op].text == "(" && is_single_name(whole.children.front()) &&
            program_.cpp1.macros.contains(tree.tokens[whole.first].text);
        return macro_call || constructs_view(tree, whole, point) ||
            bit_reference(tree, whole, point) ||
            holds_iterator(tree, whole, point) || copies_holder(tree, &whole, point) ||
            returns_holder(tree, whole, point) || unseen_member_call(tree, whole, point);
    }

    // Whether `whole`, at `point`, is an element of a `std::vector<bool>`,
    // `v[i]`, `v.at(i)`, `v.front()` or `v.back()`, or a slice of a
    // `std::valarray`, `a[std::slice(0, 2, 1)]`: a proxy that refers into
    // the container's storage.
    [[nodiscard]] auto bit_reference(const expression_text& tree, const expression& whole,
                                     scope_point point) const -> bool {
        const expression* object = nullptr;
        if (whole.kind == expression_kind::subscript) {
            object = &whole.children.front();
        } else if (whole.kind == expression_kind::call && tree.tokens[whole.op].text == "(") {
            const auto& callee = ungrouped(tree.tokens, whole.children.front());
            static constexpr auto members = std::array<std::string_view, 3>{"at", "front", "back"};
            if (callee.kind == expression_kind::member && callee.children.size() == 2 &&
                tree.tokens[callee.op].text == "." && is_single_name(callee.children[1]) &&
                std::ranges::find(members, tree.tokens[callee.children[1].first].text) !=
                    members.end()) {
                object = &callee.children.front();
            }
        }
        const auto type = object != nullptr ? callees_.types().type_of(tree, *object, point)
                                            : std::nullopt;
        if (!type) return false;
        const auto named = unaliased(type->type, scopes_, type->point);
        const auto& core = named.core();
        if (pointer_depth(named) != 0 || core.kind != type_kind::name ||
            core.components.size() != 2 || core.components[0].identifier != "std") {
            return false;
        }
        // A `std::valarray` subscripted by a `std::slice`, `std::gslice` or
        // a `std::valarray` mask or index list, or by a value of unknown type,
        // is a slice of it.
        if (core.components[1].identifier == "valarray") {
            if (whole.kind != expression_kind::subscript || whole.children.size() != 2) return false;
            const auto index = callees_.types().type_of(tree, whole.children[1], point);
            if (!index) return true;
            const auto& by = index->type.core();
            return pointer_depth(index->type) == 0 && by.kind == type_kind::name &&
                by.components.size() == 2 && by.components[0].identifier == "std" &&
                (by.components[1].identifier == "slice" ||
                 by.components[1].identifier == "gslice" ||
                 by.components[1].identifier == "valarray");
        }
        return core.components[1].identifier == "vector" &&
            core.components[1].arguments.size() == 1 &&
            core.components[1].arguments.front().text == "bool";
    }

    // Whether `whole`, at `point`, is a member or UFCS call `x.f(...)` of
    // unknown result type on an object of a type the translator cannot see,
    // whose result may refer into it: unknown, as one deduced from a
    // parameter `_` or from Cpp1 code, a template parameter, a `decltype` or
    // a type depending on one, or a class neither of `std` nor declared here
    // or by a Cpp1 line. A known result type refers as `returns_holder` says.
    [[nodiscard]] auto unseen_member_call(const expression_text& tree, const expression& whole,
                                          scope_point point) const -> bool {
        if (whole.kind != expression_kind::call || tree.tokens[whole.op].text != "(") return false;
        const auto& callee = ungrouped(tree.tokens, whole.children.front());
        if (callee.kind != expression_kind::member || callee.children.size() != 2 ||
            tree.tokens[callee.op].text != "." || callees_.types().type_of(tree, whole, point)) {
            return false;
        }
        const auto type = callees_.types().type_of(tree, callee.children.front(), point);
        return !type || unseen_type(type->type, type->point);
    }

    // Whether the translator cannot see the type `type`, at `point`, other
    // than a pointer: a template parameter, a `decltype` or a type depending
    // on one, or a class neither of `std` nor declared here or by a Cpp1 line.
    [[nodiscard]] auto unseen_type(const type_id& type, scope_point point) const -> bool {
        const auto named = unaliased(type, scopes_, point);
        const auto& core = named.core();
        if (pointer_depth(named) != 0) return false;
        if (dependent_type(named, point) || core.is_dependent) return true;
        return core.kind == type_kind::name && !core.components.empty() &&
            core.components.front().identifier != "std" &&
            callees_.types().declared_type({named, point}) == nullptr &&
            cpp1_class(core, point) == nullptr;
    }

    // The call `f(o)` that `whole` makes with a part of `o`: a monadic
    // member, `o.transform(f)`, `o.and_then(f)` or `o.transform_error(f)` of
    // a `std::optional` or `std::expected`, or `std::visit(f, o)`; else none.
    [[nodiscard]] auto applied_call(const expression_text& tree, const expression& whole) const
        -> std::optional<expression> {
        if (whole.kind != expression_kind::call || tree.tokens[whole.op].text != "(" ||
            whole.children.size() < 2) {
            return std::nullopt;
        }
        const auto& callee = ungrouped(tree.tokens, whole.children.front());
        auto result = whole;
        if (callee.kind == expression_kind::member && callee.children.size() == 2 &&
            tree.tokens[callee.op].text == "." && whole.children.size() == 2 &&
            is_single_name(callee.children.back())) {
            const auto& name = tree.tokens[callee.children.back().first].text;
            if (name != "transform" && name != "and_then" && name != "transform_error") {
                return std::nullopt;
            }
            result.children = {ungrouped(tree.tokens, whole.children[1]), callee.children.front()};
        } else if (whole.children.size() >= 3 && name_spelling(tree, callee) == "std::visit") {
            result.children.erase(result.children.begin());
            result.children.front() = ungrouped(tree.tokens, result.children.front());
        } else {
            return std::nullopt;
        }
        result.first = result.children.front().first;
        return result;
    }

    // Whether `whole`, at `point`, is a call of a function of this program
    // that returns a reference, a view (`is_view_type`), a holder
    // (`holder_result`) or a `decltype`, which may be one, also as one of
    // its named return values, or whose deduced return type, `-> _`, or
    // type-erased callable return type (`type_erased_callable`) may be one
    // (`returns_held`), which may refer into its arguments: `first_word(s)`
    // for `first_word: (s: std::string) -> std::string_view`, also an
    // operator function, `b / s`, `b[s]`, `-b` or `b*`; or another call
    // whose known result type is a holder; or a call, subscript or `x*` of
    // unknown result type and no candidate of this program, `f(s)` of a
    // Cpp1 or standard function, whose holder the runtime's trait decides
    // (decision 47); also as the callable that `o.transform(f)` or
    // `std::visit(f, o)` calls (`applied_call`).
    [[nodiscard]] auto returns_holder(const expression_text& tree, const expression& whole,
                                      scope_point point) const -> bool {
        if (const auto applied = applied_call(tree, whole)) {
            return returns_holder(tree, *applied, point);
        }
        // An operator calls its operator functions, `a / b`, `a[i]`, `-a` or `a*`.
        const auto& op = tree.tokens[whole.op].text;
        if (whole.kind != expression_kind::call && whole.kind != expression_kind::binary &&
            whole.kind != expression_kind::prefix && whole.kind != expression_kind::subscript &&
            !(whole.kind == expression_kind::postfix && (op == "*" || op == "~"))) {
            return false;
        }
        if (whole.kind == expression_kind::call && op == "(") {
            const auto type = callees_.types().type_of(tree, whole, point);
            if (type && (holder_result(type->type, type->point) ||
                         is_decltype(type->type, type->point))) {
                return true;
            }
        }
        const auto candidates = callees_.types().callees(tree, whole, point);
        return (!candidates.constructs &&
                std::ranges::any_of(candidates.functions, [&](const ir_declaration* function) {
                    const auto at = scopes_.inside(function->symbol);
                    return function->type.returns_forward ||
                        is_reference_type(function->type, scopes_, at) ||
                        is_view_type(function->type, scopes_, at) ||
                        holder_result(function->type, at) || is_decltype(function->type, at) ||
                        std::ranges::any_of(function->named_returns, [&](const auto& named) {
                            return holder_result(named.value.type, at) ||
                                is_decltype(named.value.type, at);
                        }) ||
                        ((function->deduction == return_deduction::by_value ||
                          type_erased_callable(function->type, at)) &&
                         returns_held(*function));
                })) ||
            (candidates.functions.empty() && !candidates.constructs &&
             (whole.kind != expression_kind::binary && whole.kind != expression_kind::prefix) &&
             !callees_.types().type_of(tree, whole, point));
    }

    // Whether `type`, at `point`, is a standard wrapper of any callable,
    // `std::function`, `std::move_only_function`, `std::copyable_function`
    // or `std::function_ref`, whose callable may hold what it is made from.
    [[nodiscard]] auto type_erased_callable(const type_id& type, scope_point point) const -> bool {
        const auto named = unaliased(type, scopes_, point);
        const auto& names = named.core().components;
        return named.core().kind == type_kind::name && pointer_depth(named) == 0 &&
            names.size() == 2 && names[0].identifier == "std" &&
            (names[1].identifier == "function" || names[1].identifier == "move_only_function" ||
             names[1].identifier == "copyable_function" ||
             names[1].identifier == "function_ref");
    }

    // The class that Cpp1 lines declare of the type of `receiver` of `tree`,
    // at `point`, not a pointer.
    [[nodiscard]] auto receiver_cpp1_class(const expression_text& tree, const expression& receiver,
                                           scope_point point) const
        -> const cpp1_model::declaration* {
        const auto type = callees_.types().type_of(tree, receiver, point);
        if (!type) return nullptr;
        const auto named = unaliased(type->type, scopes_, type->point);
        return pointer_depth(named) == 0 ? cpp1_class(named.core(), type->point) : nullptr;
    }

    // The class that Cpp1 lines declare named by `core`, at `point`, when no
    // declaration of this program has that name.
    [[nodiscard]] auto cpp1_class(const type_id& core, scope_point point) const
        -> const cpp1_model::declaration* {
        if (core.kind != type_kind::name || core.components.empty()) return nullptr;
        auto name = std::string{core.is_global ? "::" : ""};
        for (const auto& component : core.components) {
            name += (name.empty() || name == "::" ? "" : "::") + component.identifier;
        }
        if (scopes_.lookup(name, point) != nullptr) return nullptr;
        for (const auto* declared : cpp1_declarations(name, point)) {
            if (declared->kind == cpp1_model::declaration_kind::type) return declared;
        }
        return nullptr;
    }

    // The declarations that Cpp1 lines make of `name` at namespace scope, at `point`.
    [[nodiscard]] auto cpp1_declarations(std::string_view name, scope_point point) const
        -> std::vector<const cpp1_model::declaration*> {
        auto result = std::vector<const cpp1_model::declaration*>{};
        for (const auto* entry : scopes_.lookup_cpp1(name, point)) result.push_back(entry->cpp1);
        return result;
    }

    // Whether `type` is a `decltype`, also through a type alias.
    [[nodiscard]] auto is_decltype(const type_id& type, scope_point point) const -> bool {
        return unaliased(type, scopes_, point).core().kind == type_kind::decltype_of;
    }

    // Whether `type` is a `decltype` or names a template type parameter.
    [[nodiscard]] auto dependent_type(const type_id& type, scope_point point) const -> bool {
        const auto named = unaliased(type, scopes_, point);
        const auto& core = named.core();
        if (core.kind == type_kind::decltype_of) return true;
        if (core.kind != type_kind::name || core.components.size() != 1) return false;
        const auto* entry = scopes_.lookup(core.components.front().identifier, point);
        return entry != nullptr && entry->kind == scope_model::entry_kind::template_parameter;
    }

    // Whether a value of `type`, at `point`, may refer to objects, also
    // through a type alias: a pointer, a holder type (`is_holder_type`) or a
    // type that holds an iterator into a container (`holds_container_iterator`).
    [[nodiscard]] auto holder_result(const type_id& type, scope_point point) const -> bool {
        const auto named = unaliased(type, scopes_, point);
        return pointer_depth(named) > 0 || is_holder_type(named, point) ||
            holds_container_iterator(named, point);
    }

    // Whether a value of `type`, at `point`, holds an iterator into a
    // container, which refers to it, also through a type alias: a
    // container's iterator type (`container_iterator`), a class template
    // with one among its arguments at any depth, `std::pair<C::iterator,
    // bool>`, or a type of this program with a data member of such a type.
    // Unlike a holder type's, a local of such a type does not refer to what
    // is assigned or inserted into it.
    [[nodiscard]] auto holds_container_iterator(const type_id& type, scope_point point) const
        -> bool {
        const auto named = unaliased(type, scopes_, point);
        const auto& core = named.core();
        if (core.kind != type_kind::name || pointer_depth(named) != 0) return false;
        if (container_iterator(named)) return true;
        for (const auto& component : core.components) {
            for (const auto& argument : component.arguments) {
                if (holds_container_iterator(argument, point)) return true;
            }
        }
        const auto* declared = callees_.types().declared_type({named, point});
        if (declared == nullptr) return false;
        if (const auto known = iterator_types_.find(declared); known != iterator_types_.end()) {
            return known->second;
        }
        iterator_types_[declared] = false;
        const auto declaration = types_.find(declared->symbol);
        const auto result = declaration != types_.end() &&
            std::ranges::any_of(declaration->second->members, [&](const ir_declaration& member) {
                return member.kind == declaration_kind::object && member.alias.empty() &&
                    holds_container_iterator(member.type, scopes_.inside(member.symbol));
            });
        iterator_types_[declared] = result;
        return result;
    }

    // Whether the function `function`, whose return type is deduced, returns
    // a holder: a return statement's value, or its expression body, holds
    // the objects it names (`holds_part`), takes an address (`takes_address`),
    // as `std::tuple(s&, 1)` or `:() = s&$*.size()`, or is of a holder type
    // (`holder_result`).
    [[nodiscard]] auto returns_held(const ir_declaration& function) const -> bool {
        if (const auto known = held_returns_.find(&function); known != held_returns_.end()) {
            return known->second;
        }
        held_returns_[&function] = false;
        const auto held = [&](const parsed_expression& text, scope_point point) {
            if (text.empty()) return false;
            const auto* whole = whole_expression(text.tree());
            const auto type = whole != nullptr
                ? callees_.types().type_of(text.tree(), *whole, point) : std::nullopt;
            return holds_part(text, point) || takes_address(text) ||
                (type && holder_result(type->type, type->point));
        };
        auto result = false;
        if (const auto* body = function.function_statements.get()) {
            ir_detail::visit_statements(body->statements, [&](const statement& value) {
                const auto* returned = std::get_if<statement::expression_form>(&value.form);
                result = result || (returned != nullptr &&
                                    value.kind == statement_kind::return_statement &&
                                    held(returned->text, scopes_.at(value)));
            });
        }
        else {
            result = held(expression_body_text(function.body), scopes_.inside(function.symbol));
        }
        held_returns_[&function] = result;
        return result;
    }

    [[nodiscard]] static auto container_iterator(const type_id& type) -> bool {
        const auto& core = type.core();
        return core.kind == type_kind::name && core.components.size() > 1 &&
            std::set<std::string_view>{"iterator", "const_iterator", "reverse_iterator",
                                       "const_reverse_iterator"}
                .contains(core.components.back().identifier);
    }

    // The elements of a list `(a, b)`, or the arguments of a call `f(a, b)`,
    // which what the call returns may hold.
    [[nodiscard]] static auto element_parts(const expression& whole) -> std::span<const expression> {
        const auto parts = std::span{whole.children};
        return whole.kind == expression_kind::call ? parts.subspan(1) : parts;
    }

    // Calls `visit(text, point)` with each expression text of the statements
    // of the function bodies of `program`, each body once, which outlive the
    // finder: as `visit_texts` does, without the texts it makes, which hold
    // no local.
    template<class Visit>
    auto visit_statement_texts(const ir_program& program, const Visit& visit) const -> void {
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

    // Indexes as values assigned to a local that a call passes `out`, as in
    // `head(s, out view)`, or `inout` when it is a pointer or of a referring
    // type, the call's other arguments and its receiver. An operator, `h << s`
    // or `h[s]`, is such a call when an operator function of this program
    // takes the local `inout`, and its other operands are the arguments. A
    // receiver that is a part of a local (`part_owner`), `b.inner.add(s)`,
    // `up*.add(s)` or `p*.add(s)` for `p := b&;`, is such a part of it.
    auto index_out_arguments(const ir_program& program) -> void {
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

    // Indexes each call `std::apply(f, std::tie(a, b))` in `tree`, at
    // `point`, as the call `f(a, b)` for writes: an element of the tie that
    // a candidate of `f` may write through (`writes_through`), or with
    // experiment `owning-last-use` one not known to own its data that an
    // unseen function may take, is a local or a part of one assigned the
    // tie's other elements.
    auto index_applied_ties(const expression_text& tree, scope_point point) -> void {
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
                const auto observing = observes(callees_.types().type_of(tree, element, point));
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

    // Indexes the other arguments and receiver of each call in `tree`, at
    // `point`, that passes a part of a local, as its receiver or an
    // argument, `b.inner.add(s)`, `set(b.v, s)` or `get(s, out b.v)`, as
    // values assigned to a part of the local when it passes that part `out`
    // or a candidate may take it `inout` (also an unseen one, for a receiver
    // reached through a held pointer), as `index_out_arguments` does for a
    // whole local, or an iterator into it, `std::ranges::copy(words,
    // views.begin())`.
    auto index_part_receivers(const expression_text& tree, scope_point point) -> void {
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
                const auto observing = observes(callees_.types().type_of(tree, part, point));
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
                    const auto* holder = !type || holds_pointers(type->type, type->point)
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
                    if (!type || holds_pointers(type->type, type->point)) {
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

    // Whether `call` is `std::regex_search(...)` or `std::regex_match(...)`,
    // which set a `std::match_results` argument to refer into the string.
    [[nodiscard]] static auto sets_match(const expression_text& tree, const expression& call)
        -> bool {
        const auto& callee = call.children.front();
        if (callee.kind != expression_kind::name) return false;
        const auto type = parse_type(tree.tokens, callee.first, callee.last);
        const auto& names = type.core().components;
        return type.core().kind == type_kind::name && names.size() == 2 &&
            names[0].identifier == "std" &&
            (names[1].identifier == "regex_search" || names[1].identifier == "regex_match");
    }

    // Whether `call` is `std::swap(a, b)`, `std::ranges::swap(a, b)`,
    // `std::exchange(a, b)` or a member call `a.swap(b)`, which set an
    // argument from the others.
    [[nodiscard]] static auto swaps(const expression_text& tree, const expression& call) -> bool {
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

    // The call in `node` that passes the name at `token` as an `out` argument.
    [[nodiscard]] static auto out_call(const expression_text& tree, const expression& node,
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

    // The argument of `node`, at `point`, when it is a call of
    // `std::<function>` with an index or type, `std::get<1>(x)` or
    // `std::get_if<T>(x&)`, also through a namespace alias of `std` (`in_std`).
    [[nodiscard]] auto std_element_argument(const expression_text& tree, const expression& node,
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

    // The object of `node`, at `point`, when it is a call of a member that
    // names an element, `x.at(i)`, `x.front()`, `x.back()` or `x.value()`, or
    // returns the element it inserts, `x.emplace_back()` or
    // `x.emplace_front()`, or of `std::get` with an index or type
    // (`std_element_argument`).
    [[nodiscard]] auto element_call_object(const expression_text& tree, const expression& node,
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

    // Whether `function` returns a reference, as `-> forward T` does.
    [[nodiscard]] auto returns_reference(const ir_declaration& function) const -> bool {
        return function.deduction == return_deduction::by_forwarding ||
            function.deduction == return_deduction::by_forwarding_ref ||
            function.deduction == return_deduction::by_forwarding_typed ||
            is_reference_type(function.type, scopes_, scopes_.inside(function.symbol));
    }

    // Whether `call` of `tree`, at `point`, `f(...)` or the UFCS call
    // `x.f(...)`, may call a function that Cpp1 lines declare whose
    // parameter for argument `argument` is a non-const lvalue reference,
    // which may be written through, as an `inout` one may: a member function
    // `f` of the Cpp1 class of `x` (`receiver_cpp1_class`), whose parameters
    // follow the receiver, or one that lookup finds. With `every`, whether
    // every member function `f` of that class, or when it has none every
    // declaration that lookup finds, and at least one, is such a function.
    [[nodiscard]] auto cpp1_call_writes(const expression_text& tree, const expression& call,
                                        std::size_t argument, scope_point point,
                                        bool every = false) const -> bool {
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
                ? receiver_cpp1_class(tree, callee.children.front(), point) : nullptr) {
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

    // Whether `call` of `tree`, at `point`, calls through a local of function
    // pointer type whose parameter for argument `argument` may be written
    // through, `fp(b, s)` for `fp: *(inout b: box, s: std::string) -> void`.
    [[nodiscard]] auto pointer_call_writes(const expression_text& tree, const expression& call,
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

    // The object `o` of a member call `o.f(...)`, of `tree` at `point`, of
    // a function of this program that returns a reference, `-> forward T`,
    // which may be `o` or a part of it, as a builder's
    // `add: (inout this, s: std::string_view) -> forward builder` returns
    // `this`; or of a call `f(o, ...)` of such a function, the first argument
    // that a candidate may write through (`writes_through`), as
    // `elem: (inout v: std::vector<T>) -> forward T = v[0];` returns a part
    // of `v`; else null.
    [[nodiscard]] auto forwarded_object(const expression_text& tree, const expression& node,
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

    // Whether `value` of `tree` makes an inserting iterator,
    // `std::back_inserter(c)`, `std::front_inserter(c)` or `std::inserter(c, i)`.
    [[nodiscard]] static auto makes_inserter(const expression_text& tree, const expression& value)
        -> bool {
        if (value.kind != expression_kind::call || tree.tokens[value.op].text != "(" ||
            value.children.size() < 2) {
            return false;
        }
        const auto name = name_spelling(tree, value.children.front());
        return name == "std::back_inserter" || name == "std::front_inserter" ||
            name == "std::inserter";
    }

    // Whether the local `entry` is initialized with an inserting iterator
    // (`makes_inserter`), which an assignment `out = x` inserts through.
    [[nodiscard]] auto inserter(const scope_entry& entry) const -> bool {
        const auto* declaring = entry.declaring_statement;
        const auto* form = declaring != nullptr
            ? std::get_if<statement::declaration_form>(&declaring->form) : nullptr;
        if (form == nullptr || !form->declaration || form->declaration->initializer.empty()) {
            return false;
        }
        const auto& tree = form->declaration->initializer.tree();
        const auto* whole = whole_expression(tree);
        return whole != nullptr && makes_inserter(tree, ungrouped(tree.tokens, *whole));
    }

    // The local or statement parameter that `value` of `tree`, at `point`, is
    // a part of, possibly through members, elements, the object a smart
    // pointer owns, a local pointer or iterator to it (`pointed_local`) and
    // a reference a member returns (`forwarded_object`), `x.m[i].at(j)`,
    // `p*.m`, `x.begin()*`, `std::get_if<0>(x&)*` or `b.add(s)`, or that it
    // names; else null.
    [[nodiscard]] auto part_owner(const expression_text& tree, const expression& value,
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

    // Whether `value` of `tree`, at `point`, is of a known `std::optional` or
    // `std::expected` type, whose value it holds.
    [[nodiscard]] auto holds_value(const expression_text& tree, const expression& value,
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

    // The local that the local `entry` is a copy of, through copies, as its
    // whole initializer names it, `q := p;` or `q: P = p;`; else null.
    [[nodiscard]] auto copied_local(const scope_entry& entry) const -> const scope_entry* {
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

    // The name `r` of a call `r.get()` of `tree`, which a local
    // `std::reference_wrapper` answers with the object it refers to; else null.
    [[nodiscard]] static auto wrapper_get_object(const expression_text& tree,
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

    // The local that the local `std::reference_wrapper` `entry` refers to a
    // part of, as its whole initializer is `std::ref(v)` or `std::cref(v)`,
    // also through a namespace alias of `std` (`in_std`), or it is declared
    // `r: std::reference_wrapper<T> = v;`, or a copy of such a local,
    // `r2 := r;`; else null.
    [[nodiscard]] auto wrapped_local(const scope_entry& entry) const -> const scope_entry* {
        auto followed = chain<const scope_entry*>{};
        return wrapped_local(entry, followed);
    }
    // `followed`: the copies being followed, of which one that copies itself
    // through others is null.
    [[nodiscard]] auto wrapped_local(const scope_entry& entry, chain<const scope_entry*>& followed) const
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
            const auto type = declared_type_of(entry);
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

    // Whether the local `entry` is a `std::span` whose elements may be
    // written, `sp: std::span<T> = v;`, `sp := std::span(v);` or
    // `sp := std::span(v).first(2);`.
    [[nodiscard]] auto mutable_span(const scope_entry& entry) const -> bool {
        const auto type = callees_.types().type_of(entry);
        if (type) return mutable_span(type);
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

    // Whether `type` is a `std::span` whose elements may be written,
    // `std::span<T>` or one whose arguments a call deduces, `std::span(v)`.
    [[nodiscard]] auto mutable_span(const std::optional<known_type>& type) const -> bool {
        if (!type) return false;
        const auto named = unaliased(type->type, scopes_, type->point);
        const auto& components = named.core().components;
        return named.core().kind == type_kind::name && pointer_depth(named) == 0 &&
            components.size() == 2 &&
            components.front().identifier == "std" && components.back().identifier == "span" &&
            (components.back().arguments.empty() ||
             components.back().arguments.front().kind != type_kind::constant);
    }

    // What the initializer `value` of `tree` of a `std::span` local views:
    // `v` of `v`, `std::span(v)`, `std::span<T>(v.data(), n)` or
    // `std::span(v).first(2)`.
    [[nodiscard]] static auto spanned_object(const expression_text& tree, const expression& node)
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

    // The local that the local pointer or iterator `entry` points to a part
    // of, as its whole initializer takes the address of one, `p := v.m&;` or
    // `p := std::get_if<0>(v&);`, or is an iterator into one
    // (`iterated_object`), `it := v.begin();`, or is a `std::span` of
    // elements it may write made from one (`spanned_object`), `sp := std::span(v);`,
    // or that a local `std::reference_wrapper` refers to (`wrapped_local`),
    // also through copies (`copied_local`), `q := p;`; else null.
    [[nodiscard]] auto pointed_local(const scope_entry& entry) const -> const scope_entry* {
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

    // The name `f` of a call `std::f(...)` of `tree`, at `point`, also
    // through a namespace alias of `std` (`in_std`); else empty.
    [[nodiscard]] auto std_function_name(const expression_text& tree, const expression& node,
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

    // Whether `node` of `tree`, at `point`, is a binder,
    // `std::bind_front(f, ...)`, `std::bind_back(f, ...)` or
    // `std::bind(f, ...)`, which holds its bound arguments.
    [[nodiscard]] auto binder_call(const expression_text& tree, const expression& node,
                                   scope_point point) const -> bool {
        const auto name = std_function_name(tree, node, point);
        return node.children.size() >= 2 &&
            (name == "bind_front" || name == "bind_back" || name == "bind");
    }

    // The argument `x` of a call `std::ref(x)` or `std::cref(x)` of `tree`,
    // at `point`, also through a namespace alias of `std` (`in_std`); else null.
    [[nodiscard]] auto ref_argument(const expression_text& tree, const expression& node,
                                    scope_point point) const -> const expression* {
        const auto name = std_function_name(tree, node, point);
        return node.children.size() == 2 && (name == "ref" || name == "cref")
            ? &ungrouped(tree.tokens, node.children[1]) : nullptr;
    }

    // Whether `type`, at `point`, is a pointer or a `std::reference_wrapper`,
    // or a template with such a type among its arguments, `std::vector<*T>`;
    // with `wrappers`, a `std::reference_wrapper` or a template with one.
    [[nodiscard]] auto holds_pointers(const type_id& type, scope_point point,
                                      bool wrappers = false) const -> bool {
        const auto named = unaliased(type, scopes_, point);
        if (pointer_depth(named) > 0) return !wrappers;
        const auto& core = named.core();
        if (core.kind != type_kind::name) return false;
        if (core.components.size() == 2 && core.components[0].identifier == "std" &&
            core.components[1].identifier == "reference_wrapper") {
            return true;
        }
        return std::ranges::any_of(core.components, [&](const type_name_component& component) {
            return std::ranges::any_of(component.arguments, [&](const type_id& argument) {
                return holds_pointers(argument, point, wrappers);
            });
        });
    }

    // The local that holds the pointer, iterator or `std::reference_wrapper`
    // `pointer` of `tree`, at `point`: the range `c` of a range `for`
    // parameter, `p` of `for c do (p)`, a local it names, or the local it is
    // a part of, `c[i]`, `h.p` or `c.begin()*`, or the local `o` whose value
    // `o.value_or(d)` copies (`value_or_object`); else null.
    [[nodiscard]] auto pointer_holder(const expression_text& tree, const expression& pointer,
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

    // The local that holds the pointer or `std::reference_wrapper` through
    // which `value` of `tree`, at `point`, is reached, possibly through
    // members and elements (`pointer_holder`): `c` of `c[i]*`,
    // `c.front().get().m`, `c.begin()**` or `p*` for `for c do (p)`, and `p`
    // of `p*`; else null.
    [[nodiscard]] auto element_holder(const expression_text& tree, const expression& value,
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

    // The object `o` of a call `o.value_or(d)` of `tree`, at `point`, of a
    // `std::optional` or `std::expected` (`holds_value`), whose result is a
    // copy of its value; else null.
    [[nodiscard]] auto value_or_object(const expression_text& tree, const expression& node,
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

    // The locals that the pointers, smart pointers or `std::reference_wrapper`s
    // that the local `entry` holds may point to or refer to a part of: for
    // each element of its initializer and of each value assigned or inserted
    // into it, also each argument of a construction or call that makes one,
    // `T(1, x&)`, `:T = (1, x&)` or `std::make_optional(x&)`, the local of an
    // address `x&` or of `std::ref(x)`; for a local
    // `x` it names, what `x` points to (`pointed_local`) or holds pointers
    // to, and `x` itself when `x` is a smart pointer, which shares its
    // object, or when `entry` holds `std::reference_wrapper`s, which `x`
    // converts to; and for a part of a local, `c[i]`, what that local holds
    // pointers to. Locals that hold each other's pointers, `v = w; w = v;`,
    // form a strongly connected component (Tarjan's algorithm, without
    // recursion), and each holds what any of them points to.
    [[nodiscard]] auto element_pointees(const scope_entry& entry) const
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

    // What the local `entry` holds pointers to (`element_pointees`) directly,
    // and the other locals whose pointees it holds too.
    struct element_sources final {
        std::vector<const scope_entry*> pointees;
        std::vector<const scope_entry*> holders;
    };
    [[nodiscard]] auto element_sources_of(const scope_entry& entry) const -> element_sources {
        const auto type = callees_.types().type_of(entry);
        const auto wrappers = !type || holds_pointers(type->type, type->point, true);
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

    // The local that the `inout` or `forward` statement parameter or range
    // `for` parameter `entry` names a part of: the one its initializer, or
    // the loop's range, is a part of (`part_owner`); else null.
    [[nodiscard]] auto aliased_local(const scope_entry& entry) const -> const scope_entry* {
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

    // A capture of a function expression, `v&$` or `s$`, the object it gives
    // the function, `v` or `s`, and the local it gives access to
    // (`captured_locals`).
    struct closure_capture final {
        const expression_text* tree;
        const expression* value;
        scope_point point;
        const scope_entry* owner;
        // The token of the capture's mention in the text it was found in.
        std::size_t at = 0;
    };

    // The `captured_locals` of each local given as an argument.
    std::unordered_map<const scope_entry*, std::vector<closure_capture>> local_captures_;

    // The captures of the initializer of the local `entry`, with the locals
    // they give its function expressions access to: a part of one whose
    // address a capture takes, `v&$` or `v.m&$`, or one that a captured local
    // pointer points to (`pointed_local`), `p$` for `p := v&;`, and the
    // bound arguments of a binder (`bound_captures`). A local initialized by
    // a whole local, `h := g;`, has that local's.
    [[nodiscard]] auto captured_locals(const scope_entry& entry) const -> std::vector<closure_capture> {
        auto followed = chain<const scope_entry*>{};
        return captured_locals(entry, followed);
    }
    // `followed`: the whole locals being followed, of which one that leads
    // back to itself has none.
    [[nodiscard]] auto captured_locals(const scope_entry& entry, chain<const scope_entry*>& followed) const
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

    // Adds to `result` the bound arguments of `node` of `tree`, at `point`,
    // when it is a binder (`binder_call`), as captures: `std::ref(v)` gives
    // the function access to `v`, other than `self`, as `v&$` does.
    auto bound_captures(const expression_text& tree, const expression& node, scope_point point,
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

    // The captures of the function expressions in the tokens [`tokens.first`,
    // `tokens.second`) of `tree`, at `point`, with the locals they give
    // access to (`captured_locals`), other than `self`.
    [[nodiscard]] auto closure_captures(const expression_text& tree,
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

    // Indexes the arguments of each call of a local whose captures give its
    // function expressions access to other locals (`captured_locals`),
    // `g(s)` for `g := :(x) = v&$*.push_back(x);`, or of a binder
    // (`bound_captures`), and its other captures,
    // `g()` for `g := :() = v&$*.push_back(s&$*);`, as values inserted into
    // those locals, and through the pointers they hold, which the function
    // may store them in.
    auto index_closure_calls(const ir_program& program) -> void {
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

    // Records `value` as assigned to `owner`, and through the pointers that
    // `holder` holds (`element_holder`), when not null.
    auto assign(const scope_entry* owner, const scope_entry* holder, const assigned_value& value)
        -> void {
        if (owner != nullptr) assignments_[owner].push_back(value);
        if (holder != nullptr && holder != owner) element_writes_[holder].push_back(value);
    }

    // Indexes the values assigned through the pointers or
    // `std::reference_wrapper`s a local holds as assigned to a part of each
    // local they may point to (`element_pointees`): after
    // `v.push_back(b&); v[0]*.add(s);` or `for v do (p) p*.add(s);`, a later
    // mention of `b` keeps `s`.
    auto index_element_writes() -> void {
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

    // Indexes a value assigned to a statement or loop parameter that names a
    // part of a local (`aliased_local`) as assigned to a part of that local
    // too: after `(inout r := v) r.push_back(s);` or
    // `for v do (inout x) x = s;`, a later mention of `v` keeps `s`.
    auto index_aliases() -> void {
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

    // Indexes as values assigned to a part of a local container the
    // subscripts of each subscript of a part of it in a statement, `m[k]`,
    // as a map's `operator[]` inserts its key: `n := counts[w];`,
    // `m[s] = 1;` or `m[s]++;`. A subscript of a value known to be a
    // pointer, a number or a standard type other than `std::map` or
    // `std::unordered_map` inserts nothing.
    auto index_subscripts(const ir_program& program) -> void {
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

    // Indexes as values assigned to a part of a local container the
    // arguments of each call in a statement that inserts into it, or into a
    // part of it, by a standard inserting member,
    // `c.push_back(std::string_view(s))`, `q.push(s)`, `a.fill(s)` or
    // `h.items.push_back(s)`, also with template arguments, `v.emplace<1>(s)`,
    // which make it refer as a holder type does when one is a holder type,
    // `a.emplace<std::string_view>(s)`, and in a condition,
    // `while !a.compare_exchange_weak(e, p) {}`.
    auto index_insertions(const ir_program& program) -> void {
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
            const auto observing = observes(callees_.types().type_of(tree, object, point));
            // A template argument of a holder type makes the value one,
            // `a.emplace<std::string_view>(s)` for a `std::any`.
            const auto named = parse_type(tree.tokens, member.first, member.last);
            const auto& components = named.core().components;
            const auto referring = !components.empty() &&
                std::ranges::any_of(components.back().arguments, [&](const type_id& argument) {
                    return is_holder_type(argument, point);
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

    // Whether `whole`, at `point`, is the name of a local or statement
    // parameter that holds an address or a view (`holds_referent`), whose
    // copy, `q := p` for `p := s&`, refers to what it does, or a part of one
    // whose type is not known not to refer: a member `h.m`, an element
    // `h[i]`, a dereference `h*`, an unwrapped value `h?` (experiment
    // `try-operator`), a cast `h as T`, or a call of a member function that
    // returns a part of a view, an iterator or an element, `w.substr(1)`,
    // `v.begin()`, `v.front()` or a match's `m.prefix()`, also of such a
    // part, `m.begin()*.second`.
    [[nodiscard]] auto copies_holder(const expression_text& tree, const expression* whole,
                                     scope_point point) const -> bool {
        static constexpr auto parts = std::array<std::string_view, 15>{
            "substr", "subspan", "first", "last", "front", "back", "at", "value", "value_or",
            "prefix", "suffix", "load", "exchange", "get_future", "share"};
        const auto* part = whole;
        while (true) {
            const auto& value = ungrouped(tree.tokens, *part);
            const auto& op = tree.tokens[value.op].text;
            if (value.kind == expression_kind::call && op == "(" &&
                value.children.front().kind == expression_kind::member &&
                tree.tokens[value.children.front().op].text == "." &&
                value.children.front().children.size() == 2) {
                const auto& member = value.children.front().children.back();
                if (!is_single_name(member) ||
                    (std::ranges::find(parts, tree.tokens[member.first].text) == parts.end() &&
                     std::ranges::find(iterator_members, tree.tokens[member.first].text) ==
                         iterator_members.end())) {
                    return false;
                }
                part = &value.children.front().children.front();
            }
            else if ((value.kind == expression_kind::member && op == "." &&
                      value.children.size() == 2) ||
                     value.kind == expression_kind::subscript ||
                     (value.kind == expression_kind::postfix && (op == "*" || op == "?") &&
                      value.children.size() == 1) ||
                     (value.kind == expression_kind::is_as && op == "as" &&
                      value.children.size() == 2)) {
                part = &value.children.front();
            }
            else {
                break;
            }
        }
        // A part refers unless its type owns its data (`owns_data`): a `decltype` or template
        // parameter type, as of a member of `hbox<T>`, or a type of this program with a
        // `std::function` member, which a call may have given a capture of an address, may.
        if (part != whole) {
            const auto type = callees_.types().type_of(tree, *whole, point);
            if (type && owns_data(*type)) return false;
        }
        const auto& named = ungrouped(tree.tokens, *part);
        const auto* target = !is_single_name(named) ? nullptr
            : scopes_.lookup(tree.tokens[named.first].text, point);
        return target != nullptr && holds_referent(*target);
    }

    // Whether the local or statement parameter `entry` holds an address or a
    // view: its initializer takes an address (`address_initializer`), its type
    // is a standard view or its initializer constructs one or holds a
    // comprehension, or its initializer names another such one, or a value
    // assigned to it or inserted into it refers to objects (`assigned_referent`).
    [[nodiscard]] auto holds_referent(const scope_entry& entry) const -> bool {
        if (const auto known = holders_.find(&entry); known != holders_.end()) {
            return known->second;
        }
        holders_[&entry] = false;
        const auto* declaring = entry.declaring_statement;
        if (declaring == nullptr) return false;
        const auto holds = [&](const type_id& type, const parsed_expression& initializer,
                               scope_point point) {
            return is_holder_type(type, point) || holds_view(entry) ||
                address_initializer(*declaring, entry).first != nullptr ||
                holds_part(initializer, point);
        };
        auto result = false;
        if (const auto* form = std::get_if<statement::declaration_form>(&declaring->form)) {
            if (form->declaration && form->declaration->kind == declaration_kind::object &&
                !form->declaration->is_alias && !form->declaration->initializer.empty()) {
                result = holds(form->declaration->type, form->declaration->initializer,
                               scopes_.at(*declaring));
            }
        }
        else if (const auto* names = std::get_if<statement::destructuring_form>(&declaring->form)) {
            result = holds_part(names->initializer, scopes_.at(*declaring));
        }
        else if (const auto* block = std::get_if<statement::block_form>(&declaring->form)) {
            for (const auto& parameter : block->parameters) {
                if (&parameter.value == entry.declared_parameter) {
                    result = holds(parameter.value.type, parameter.initializer,
                                   scopes_.at(parameter));
                }
            }
        }
        holders_[&entry] = result || assigned_referent(entry);
        return holders_[&entry];
    }

    // Whether `whole`, at `point`, constructs a view: a standard view, also
    // through a type alias, `std::span(v)` or `std::string_view{s}`, or a
    // standard template holding one (`known_types::contains_standard_view`),
    // a reference holder `std::ref(v)`, `std::cref(v)`, `std::tie(a, b)`,
    // `std::forward_as_tuple(a, b)`, `std::minmax(a, b)` (also
    // `std::ranges::minmax`) or `std::make_format_args(a, b)` (also
    // `make_wformat_args`), or a range adaptor's view, a pipeline
    // `v | a` or a call `std::views::reverse(v)`, `std::ranges::views::all(v)`
    // or `std::ranges::ref_view(v)`, or a part of one, `std::span(v).first(2)`,
    // or a cast to a holder type, `s as std::string_view`, or a typed value
    // of one, `:std::string_view = s`.
    [[nodiscard]] auto constructs_view(const expression_text& tree, const expression& whole,
                                       scope_point point) const -> bool {
        if (owning_standard_result(tree, whole, point)) return false;
        if (whole.kind == expression_kind::binary) {
            // A pipeline ending in `std::ranges::to<C>()` makes a `C` (`owning_standard_result`).
            return tree.tokens[whole.children.front().last].text == "|" &&
                !owning_standard_result(tree, ungrouped(tree.tokens, whole.children.back()),
                                        point);
        }
        if (whole.kind == expression_kind::is_as) {
            const auto& target = whole.children.back();
            return tree.tokens[whole.op].text == "as" && whole.children.size() == 2 &&
                is_holder_type(parse_type(tree.tokens, target.first, target.last), point);
        }
        if (whole.kind == expression_kind::typed_value && whole.children.size() == 2) {
            const auto& type = whole.children.front();
            return is_holder_type(parse_type(tree.tokens, type.first, type.last), point);
        }
        if (whole.kind != expression_kind::call) return false;
        const auto& callee = whole.children.front();
        if (callee.kind == expression_kind::member && tree.tokens[callee.op].text == "." &&
            callee.children.size() == 2 && is_single_name(callee.children.back())) {
            // A part of a constructed view, `std::string_view(s).substr(1)`.
            static constexpr auto parts =
                std::array<std::string_view, 4>{"substr", "subspan", "first", "last"};
            return std::ranges::find(parts, tree.tokens[callee.children.back().first].text) !=
                    parts.end() &&
                constructs_view(tree, ungrouped(tree.tokens, callee.children.front()), point);
        }
        if (callee.kind != expression_kind::name) return false;
        const auto type = parse_type(tree.tokens, callee.first, callee.last);
        const auto& names = type.core().components;
        const auto named = [&](std::size_t index, std::string_view name) {
            return names[index].identifier == name;
        };
        // `std::minmax(a, b)` returns a pair of references to two of its
        // arguments; given one, a list or a range, it returns copies.
        const auto minmax = whole.children.size() > 2 &&
            ((names.size() == 2 && named(1, "minmax")) ||
             (names.size() == 3 && named(1, "ranges") && named(2, "minmax")));
        return is_holder_type(type, point) ||
            (type.core().kind == type_kind::name && !names.empty() && named(0, "std") &&
             (minmax ||
              (names.size() == 2 && (named(1, "ref") || named(1, "cref") || named(1, "tie") ||
                                     named(1, "forward_as_tuple") ||
                                     named(1, "make_format_args") ||
                                     named(1, "make_wformat_args"))) ||
              (names.size() == 3 && named(1, "views")) ||
              (names.size() == 4 && named(1, "ranges") && named(2, "views")) ||
              (names.size() == 3 && named(1, "ranges") &&
               names[2].identifier.ends_with("_view"))));
    }

    // Whether `value`, at `point`, is a call of a function of `std` whose
    // result owns its data (`owns_data`), so refers to none of its
    // arguments: an algorithm that returns a number or a `bool`, also of
    // `std::ranges`, `std::count(v.begin(), v.end(), 0)`,
    // `std::ranges::all_of(v, f)` or `std::distance(i, j)`;
    // `std::accumulate`, `std::reduce` or `std::inner_product`, which
    // return a value of their initial value's type, given one of a type that
    // owns its data; `std::ranges::max` or `std::ranges::min`, which return
    // an element of a range or one of the values they are given, given a
    // first argument of such a type, also `std::ranges::minmax` of one
    // range; `std::ranges::to<C>(r)` of a `C` that owns its data; or
    // `std::views::single(x)`, `std::views::repeat(x, n)` or
    // `std::ranges::owning_view(r)` (also of `std::ranges::views`), which
    // hold copies of arguments of types that own their data.
    [[nodiscard]] auto owning_standard_result(const expression_text& tree,
                                              const expression& value,
                                              scope_point point) const -> bool {
        if (value.kind != expression_kind::call || tree.tokens[value.op].text != "(") return false;
        const auto name = name_spelling(tree, value.children.front());
        if (!name.starts_with("std::")) return false;
        auto function = std::string_view{name}.substr(5);
        const auto ranges = function.starts_with("ranges::");
        if (ranges) function.remove_prefix(8);
        static constexpr auto values = std::array<std::string_view, 18>{
            "count", "count_if", "distance", "contains", "contains_subrange", "all_of", "any_of",
            "none_of", "equal", "is_permutation", "includes", "is_sorted", "is_partitioned",
            "is_heap", "lexicographical_compare", "binary_search", "starts_with", "ends_with"};
        if (std::ranges::find(values, function) != values.end()) return true;
        const auto owns = [&](std::size_t index) {
            const auto type = index < value.children.size()
                ? callees_.types().type_of(tree, value.children[index], point) : std::nullopt;
            return type && owns_data(*type);
        };
        const auto arguments_own = [&] {
            for (auto index = std::size_t{1}; index < value.children.size(); ++index) {
                if (!owns(index)) return false;
            }
            return value.children.size() > 1;
        };
        if (function == "views::single" || function == "views::repeat" ||
            (ranges && function == "owning_view")) {
            return arguments_own();
        }
        if (!ranges) {
            return ((function == "accumulate" || function == "reduce") && owns(3)) ||
                (function == "inner_product" && owns(4));
        }
        if (function == "max" || function == "min" ||
            (function == "minmax" && value.children.size() == 2)) {
            return owns(1);
        }
        if (function != "to") return false;
        const auto& callee = value.children.front();
        const auto type = parse_type(tree.tokens, callee.first, callee.last);
        const auto& arguments = type.core().components.back().arguments;
        return arguments.size() == 1 && arguments.front().kind != type_kind::expression &&
            owns_data(arguments.front(), point);
    }

    // Whether `value`, at `point`, holds an iterator or pointer into a `c`
    // that holds its elements, `c.begin()` or `std::begin(c)`
    // (`iterator_members`, but not `std::get(c)`), `c.emplace(x)`
    // (`inserting_members`), a view of what an owning standard object holds,
    // `ss.view()`, a pointer into or at what an object owns, `o.operator->()`
    // or `std::to_address(o)`, or a call of a function of `std::ranges`, an
    // algorithm that may return an iterator into its range argument, also as
    // an argument of a function of `std` or an operand of `+` or `-`, as in
    // `std::next(c.begin())`, `c.begin() + 1` and `std::ranges::find(c, x)`,
    // where a local that holds one (`holds_referent`) stands for it, as in
    // `std::next(it)` and `p + 1`, but not a call whose result owns its data
    // (`owning_standard_result`).
    [[nodiscard]] auto holds_iterator(const expression_text& tree, const expression& value,
                                      scope_point point) const -> bool {
        if (owning_standard_result(tree, value, point)) return false;
        const auto iterator_member = [&](const expression& name) {
            const auto& text = tree.tokens[name.first].text;
            return (is_single_name(name) &&
                (std::ranges::find(iterator_members, text) != iterator_members.end() ||
                 std::ranges::find(inserting_members, text) != inserting_members.end() ||
                 text == "view")) ||
                name_spelling(tree, name) == "operator->";
        };
        // A standard string or container holds its elements, and so may an
        // object of a class other than one of `std`, as a type of this
        // program, or of a type the translator cannot see, for a member that
        // names an iterator or pointer into a range, as `begin` or `data`,
        // but not one that may return a value, `find`, `get` or `insert`; any member
        // of an object of a type it cannot see may (`unseen_member_call`).
        const auto holds = [&](const expression& object, std::string_view member) {
            // `o.operator->()` points into `o` or at what it owns, for a
            // `std::optional`, `std::expected` or smart pointer.
            if (member == "operator->") return true;
            const auto type = callees_.types().type_of(tree, object, point);
            const auto named = type ? unaliased(type->type, scopes_, type->point) : type_id{};
            if (type && holds_elements(named)) return true;
            // `ss.view()` of a string stream; another type's `view` may make one.
            if (member == "view") return false;
            static constexpr auto lookups = std::array<std::string_view, 5>{
                "find", "lower_bound", "upper_bound", "equal_range", "get"};
            if (std::ranges::find(lookups, member) != lookups.end() ||
                std::ranges::find(inserting_members, member) != inserting_members.end()) {
                return false;
            }
            if (!type) return true;
            const auto& core = named.core();
            return pointer_depth(named) == 0 && core.kind != type_kind::fundamental &&
                !(core.kind == type_kind::name && !core.components.empty() &&
                  core.components.front().identifier == "std");
        };
        const auto any_child = [&](std::size_t first) {
            return std::any_of(value.children.begin() + static_cast<std::ptrdiff_t>(first),
                               value.children.end(), [&](const expression& child) {
                                   return holds_iterator(tree, child, point);
                               });
        };
        if (is_single_name(value)) {
            const auto* target = scopes_.lookup(tree.tokens[value.first].text, point);
            return target != nullptr && holds_referent(*target);
        }
        if (value.kind == expression_kind::group || value.kind == expression_kind::argument) {
            return any_child(0);
        }
        // `c.begin() + 1`.
        if (value.kind == expression_kind::binary) {
            return std::all_of(value.children.begin(), value.children.end() - 1,
                               [&](const expression& term) {
                                   const auto& op = tree.tokens[term.last].text;
                                   return op == "+" || op == "-";
                               }) &&
                any_child(0);
        }
        if (value.kind != expression_kind::call || tree.tokens[value.op].text != "(") return false;
        const auto& callee = value.children.front();
        if (callee.kind == expression_kind::member && tree.tokens[callee.op].text == "." &&
            callee.children.size() == 2 && iterator_member(callee.children.back()) &&
            holds(callee.children.front(), name_spelling(tree, callee.children.back()))) {
            return true;
        }
        if (callee.kind != expression_kind::name) return false;
        const auto type = parse_type(tree.tokens, callee.first, callee.last);
        const auto& names = type.core().components;
        if (type.core().kind != type_kind::name || names.empty() || names[0].identifier != "std") {
            return false;
        }
        // `std::begin(c)` is `c.begin()`, but `std::get<0>(c)` an element;
        // `std::to_address(p)` is `p.operator->()`; an inserter refers to
        // its container; a function of `std` may return an iterator it is
        // given, `std::next(c.begin())`.
        if (makes_inserter(tree, value)) return true;
        return (names.size() == 3 && names[1].identifier == "ranges") ||
            (names.size() == 2 && value.children.size() == 2 &&
             names[1].identifier == "to_address") ||
            (names.size() == 2 && value.children.size() == 2 && names[1].identifier != "get" &&
             std::ranges::find(iterator_members, names[1].identifier) != iterator_members.end() &&
             holds(value.children[1], names[1].identifier)) ||
            any_child(1);
    }

    // Whether `text`, at `point`, holds a for-comprehension or names a local
    // or statement parameter whose initializer does, also through a capture:
    // a view whose lambdas refer to the names the comprehension mentions.
    [[nodiscard]] auto holds_view(const parsed_expression& text, scope_point point) const
        -> bool {
        if (holds_comprehension(text.tree().root)) return true;
        auto found = false;
        for_each_mention(text.tree(), scopes_, [&](const mention& value) {
            const auto* target = found ? nullptr : scopes_.lookup(value.name(), point);
            if (target != nullptr) found = holds_view(*target);
        }, &program_.function_expressions);
        return found;
    }

    [[nodiscard]] auto holds_view(const scope_entry& entry) const -> bool {
        if (!comprehension_) return false;
        if (const auto known = views_.find(&entry); known != views_.end()) return known->second;
        views_[&entry] = false;
        const auto* declaring = entry.declaring_statement;
        if (declaring == nullptr) return false;
        auto result = false;
        if (const auto* form = std::get_if<statement::declaration_form>(&declaring->form)) {
            if (form->declaration && form->declaration->kind == declaration_kind::object &&
                !form->declaration->initializer.empty()) {
                result = holds_view(form->declaration->initializer, scopes_.at(*declaring));
            }
        }
        else if (const auto* block = std::get_if<statement::block_form>(&declaring->form)) {
            for (const auto& parameter : block->parameters) {
                if (&parameter.value == entry.declared_parameter) {
                    result = holds_view(parameter.initializer, scopes_.at(parameter));
                }
            }
        }
        views_[&entry] = result;
        return result;
    }

    // The `in`, `inout` or `forward` statement parameter of `block` that
    // `entry` declares, or one whose type is visibly a reference or a
    // standard view, that observes smart pointers (`observes`), or whose
    // initializer constructs a standard view, holds a
    // comprehension or names a local that holds an address or a view
    // (`copies_holder`), which refers to the objects its initializer names.
    [[nodiscard]] auto referring_parameter(const statement& block,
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

    // The range `for` loop whose parameter `entry` is, when the parameter
    // refers to the range's elements: one not passed `copy`, or one whose type
    // is visibly a reference or a standard view.
    [[nodiscard]] auto referring_loop(const scope_entry& entry) const -> const statement* {
        const auto* declared = entry.declared_parameter;
        const auto* loop = declared != nullptr && entry.declaring_statement == nullptr
            ? scopes_.loop_of(*declared) : nullptr;
        if (loop == nullptr) return nullptr;
        return declared->passing != passing_style::copy ||
                !owning_local(entry)
            ? loop : nullptr;
    }

    [[nodiscard]] static auto is_weak_pointer(const type_id& type) -> bool {
        const auto& core = type.core();
        return core.kind == type_kind::name && pointer_depth(type) == 0 &&
            core.components.size() == 2 && core.components.front().identifier == "std" &&
            core.components.back().identifier == "weak_ptr";
    }

    // Whether the local or statement parameter `entry` is a `std::weak_ptr`
    // or a standard class template with one among its arguments, as
    // `std::vector<std::weak_ptr<T>>`, or a type of this program holding one
    // (`observes` of a type), which observes a smart pointer
    // initialized, assigned or inserted into it rather than taking it over.
    // So does one whose type is unknown or a template's parameter and whose
    // initializer observes as `observing_value` says, `h2 := relay(h);` for
    // `relay: <T> (x: T) -> T`.
    [[nodiscard]] auto observes(const scope_entry& entry) const -> bool {
        if (const auto found = observes_.find(&entry); found != observes_.end()) {
            return found->second;
        }
        // False while it is found, for a cycle of `decltype`s.
        observes_.emplace(&entry, false);
        const auto result = find_observes(entry);
        observes_[&entry] = result;
        return result;
    }

    // A local, or a statement parameter, `(copy h2 := h)`, whose initializer
    // has a function expression that captures a local that observes,
    // `f := :() = h$.lock();`, observes too.
    [[nodiscard]] auto find_observes(const scope_entry& entry) const -> bool {
        const auto type = callees_.types().type_of(entry);
        if (observes(type)) return true;
        if (entry.declaring_statement == nullptr) return false;
        const parsed_expression* initializer = nullptr;
        auto point = scopes_.at(*entry.declaring_statement);
        if (const auto* form =
                std::get_if<statement::declaration_form>(&entry.declaring_statement->form)) {
            if (form->declaration) initializer = &form->declaration->initializer;
        }
        else if (const auto* block =
                     std::get_if<statement::block_form>(&entry.declaring_statement->form)) {
            for (const auto& parameter : block->parameters) {
                if (&parameter.value == entry.declared_parameter) {
                    initializer = &parameter.initializer;
                    point = scopes_.at(parameter);
                }
            }
        }
        if (initializer == nullptr || initializer->empty()) return false;
        const auto& tree = initializer->tree();
        auto captures = false;
        for_each_mention(tree, scopes_, [&](const mention& value) {
            if (captures || value.capture == nullptr) return;
            const auto& capture = value.capture->tree();
            const auto* whole = whole_expression(capture);
            if (whole == nullptr || !is_single_name(*whole)) return;
            const auto* named = scopes_.lookup(capture.tokens[whole->first].text, point);
            captures = named != nullptr && named != &entry && observes(*named);
        }, &program_.function_expressions);
        if (captures) return true;
        if (type && !dependent(*type) && !deduced_arguments(*type)) return false;
        const auto* whole = whole_expression(tree);
        return whole != nullptr && observing_value(tree, *whole, point, entry);
    }

    // Whether `type` is a class of `std` named without template arguments,
    // as a class template whose arguments a call deduces, `std::tuple(0, w)`.
    [[nodiscard]] auto deduced_arguments(const known_type& type) const -> bool {
        const auto named = unaliased(type.type, scopes_, type.point);
        const auto& components = named.core().components;
        return named.core().kind == type_kind::name && pointer_depth(named) == 0 &&
            components.size() == 2 && components.front().identifier == "std" &&
            components.back().arguments.empty();
    }

    // Whether `type` names a template's parameter, as a call of a function
    // template returns, `T`.
    [[nodiscard]] auto dependent(const known_type& type) const -> bool {
        const auto named = unaliased(type.type, scopes_, type.point);
        return pointer_depth(named) == 0 &&
            (dependent_type(named, type.point) || named.core().is_dependent);
    }

    // Whether `value` of `tree`, at `point`, in the initializer of `entry`,
    // is of a type that observes (`observes`), names a local that observes,
    // or, of unknown or dependent type, or of a class template whose
    // arguments it deduces, is a member of a value that does or a call,
    // also a braced one, `std::vector{w}`, with an argument that does, or of
    // a function whose deduced return type does (`returns_observing`).
    [[nodiscard]] auto observing_value(const expression_text& tree, const expression& node,
                                       scope_point point, const scope_entry& entry) const
        -> bool {
        const auto& value = ungrouped(tree.tokens, node);
        if (is_single_name(value)) {
            const auto* named = scopes_.lookup(tree.tokens[value.first].text, point);
            return named != nullptr && named != &entry && observes(*named);
        }
        const auto type = callees_.types().type_of(tree, value, point);
        if (observes(type)) return true;
        if (type && !dependent(*type) && !deduced_arguments(*type)) return false;
        // A member of one, `p.first` for `p := std::pair(h, 1);`.
        if (value.kind == expression_kind::member && tree.tokens[value.op].text == "." &&
            value.children.size() == 2) {
            return observing_value(tree, value.children.front(), point, entry);
        }
        if (value.kind != expression_kind::call ||
            (tree.tokens[value.op].text != "(" && tree.tokens[value.op].text != "{")) {
            return false;
        }
        if (std::ranges::any_of(element_parts(value), [&](const expression& argument) {
                return observing_value(tree, argument, point, entry);
            })) {
            return true;
        }
        if (tree.tokens[value.op].text != "(") return false;
        const auto candidates = callees_.types().callees(tree, value, point);
        return std::ranges::any_of(candidates.functions, [&](const ir_declaration* function) {
            return function->deduction == return_deduction::by_value &&
                returns_observing(*function);
        });
    }

    // Whether the function `function`, whose return type is deduced, returns
    // a value that observes: a return statement's value, or its expression
    // body, of a type that does (`observes`), `std::weak_ptr(p)`.
    [[nodiscard]] auto returns_observing(const ir_declaration& function) const -> bool {
        if (const auto known = observing_returns_.find(&function);
            known != observing_returns_.end()) {
            return known->second;
        }
        observing_returns_[&function] = false;
        const auto observing = [&](const parsed_expression& text, scope_point point) {
            if (text.empty()) return false;
            const auto* whole = whole_expression(text.tree());
            return whole != nullptr && observes(callees_.types().type_of(text.tree(), *whole, point));
        };
        auto result = false;
        if (const auto* body = function.function_statements.get()) {
            ir_detail::visit_statements(body->statements, [&](const statement& value) {
                const auto* returned = std::get_if<statement::expression_form>(&value.form);
                result = result || (returned != nullptr &&
                                    value.kind == statement_kind::return_statement &&
                                    observing(returned->text, scopes_.at(value)));
            });
        }
        else {
            result = observing(expression_body_text(function.body), scopes_.inside(function.symbol));
        }
        observing_returns_[&function] = result;
        return result;
    }

    // Whether `type` is `decltype(x)` for a local `x` that observes
    // (`observes`), whose type `undecltyped` did not find.
    [[nodiscard]] auto observing_decltype(const known_type& type) const -> bool {
        const auto& core = type.type.core();
        auto operand = std::string_view{core.text};
        if (core.kind != type_kind::decltype_of || !operand.starts_with("decltype(") ||
            !operand.ends_with(")")) {
            return false;
        }
        operand = operand.substr(9, operand.size() - 10);
        while (operand.starts_with(' ')) operand.remove_prefix(1);
        while (operand.ends_with(' ')) operand.remove_suffix(1);
        const auto* source = scopes_.lookup(operand, type.point);
        return source != nullptr && source->cpp1 == nullptr &&
            source->kind == scope_model::entry_kind::object && observes(*source);
    }

    // Whether `type` is such a type, or a type of this program with a data
    // member, base or `@union` alternative of one, its template arguments
    // substituted (`known_types::specialized`), `hbox<decltype(w)>` for
    // `hbox: <T> type = { v: T; }`, a `decltype(w)` argument as the type
    // of `w`; also of a part of a local, `h.w`; and a standard class
    // template, or one Cpp1 lines declare, with one among its arguments,
    // `std::vector<hbox<std::weak_ptr<T>>>`.
    // A `decltype` of a local that observes does, `std::vector<decltype(g)>`
    // for `g := std::get<1>(t);`.
    // A type of this program reached again inside itself is followed only
    // with fewer types in its template arguments, as `hbox<std::weak_ptr<T>>`
    // inside `hbox<hbox<std::weak_ptr<T>>>`: neither a type that holds itself
    // nor one whose arguments grow, `A<std::vector<T>>` inside `A<T>`, is
    // followed again.
    [[nodiscard]] auto observes(const std::optional<known_type>& type) const -> bool {
        auto path = std::vector<std::pair<const scope_entry*, std::size_t>>{};
        return observes(type, path);
    }

    [[nodiscard]] auto observes(const std::optional<known_type>& type,
                                std::vector<std::pair<const scope_entry*, std::size_t>>& path) const -> bool {
        if (!type) return false;
        const auto resolved = undecltyped(*type);
        if (observing_decltype(resolved)) return true;
        const auto named = unaliased(resolved.type, scopes_, resolved.point);
        const auto& components = named.core().components;
        if (named.core().kind != type_kind::name || pointer_depth(named) != 0) return false;
        const auto* declared = callees_.types().declared_type({named, resolved.point});
        const auto standard = components.size() == 2 && components.front().identifier == "std";
        if (is_weak_pointer(named) ||
            ((standard || (declared == nullptr && cpp1_class(named.core(), resolved.point))) &&
             std::ranges::any_of(components.back().arguments, [&](const type_id& argument) {
                 return observes(known_type{argument, resolved.point}, path);
             }))) {
            return true;
        }
        const auto found = declared != nullptr ? types_.find(declared->symbol) : types_.end();
        if (found == types_.end()) return false;
        const auto& value = *found->second;
        // A `decltype(x)` argument names a local where it is written, so it
        // is substituted as the type it stands for, or as a `std::weak_ptr`
        // for a local of unknown type that observes.
        auto written = components.back();
        auto size = std::size_t{0};
        for (auto& argument : written.arguments) {
            const auto held = undecltyped({argument, resolved.point});
            argument = observing_decltype(held) ? parse_type("std::weak_ptr<void>") : held.type;
            size += type_nodes(argument);
        }
        if (std::ranges::any_of(path, [&](const auto& reached) {
                return reached.first == declared && reached.second <= size;
            })) {
            return false;
        }
        path.emplace_back(declared, size);
        const auto held = [&](const type_id& member, scope_point point) {
            return observes(callees_.types().specialized({member, point},
                                                         declared->template_parameters,
                                                         written, resolved.point),
                            path);
        };
        const auto result = std::ranges::any_of(value.members, [&](const ir_declaration& member) {
                   return member.kind == declaration_kind::object && member.alias.empty() &&
                       held(member.type, scopes_.inside(member.symbol));
               }) ||
            std::ranges::any_of(value.held_types, [&](const type_id& alternative) {
                return held(alternative, scopes_.inside(value.symbol));
            }) ||
            std::ranges::any_of(declared->bases, [&](const type_id& base) {
                return held(base, declared->point());
            });
        path.pop_back();
        return result;
    }

    // Whether `type`, at `point`, refers to objects it does not own, so a
    // value of it refers to what it is made from: a standard view, a type of
    // this program with a data member or base that refers to objects
    // (`holder_members`), or a template with a pointer or such a type among
    // its arguments, `std::optional<*T>`, also through a type alias.
    [[nodiscard]] auto is_holder_type(const type_id& type, scope_point point) const -> bool {
        const auto named = unaliased(type, scopes_, point);
        if (known_types::contains_standard_view(named)) return true;
        const auto& core = named.core();
        if (core.kind != type_kind::name || pointer_depth(named) != 0) return false;
        for (const auto& component : core.components) {
            for (const auto& argument : component.arguments) {
                if (pointer_depth(unaliased(argument, scopes_, point)) > 0 ||
                    is_holder_type(argument, point)) {
                    return true;
                }
            }
        }
        const auto* declared = callees_.types().declared_type({named, point});
        return declared != nullptr && holder_members(*declared);
    }

    // Whether a data member or base of the type `type` of this program, or a
    // type it holds whole (a `@union`'s alternative), is a pointer, a
    // reference, of a holder type (`is_holder_type`) or a `decltype`, which
    // may be one.
    [[nodiscard]] auto holder_members(const scope_entry& type) const -> bool {
        if (const auto known = holder_types_.find(&type); known != holder_types_.end()) {
            return known->second;
        }
        holder_types_[&type] = false;
        const auto declaration = types_.find(type.symbol);
        if (declaration == types_.end()) return false;
        const auto refers = [&](const type_id& member, scope_point point) {
            const auto named = unaliased(member, scopes_, point);
            return pointer_depth(named) > 0 || named.core().kind == type_kind::decltype_of ||
                is_reference_type(member, scopes_, point) || is_holder_type(member, point);
        };
        const auto& value = *declaration->second;
        const auto result =
            std::ranges::any_of(value.members, [&](const ir_declaration& member) {
                return member.kind == declaration_kind::object && member.alias.empty() &&
                    refers(member.type, scopes_.inside(member.symbol));
            }) ||
            std::ranges::any_of(value.held_types, [&](const type_id& held) {
                return refers(held, scopes_.inside(value.symbol));
            }) ||
            std::ranges::any_of(type.bases, [&](const type_id& base) {
                return refers(base, type.point());
            });
        holder_types_[&type] = result;
        return result;
    }

    [[nodiscard]] static auto owning_passing(passing_style passing) -> bool {
        return passing == passing_style::copy || passing == passing_style::move ||
            passing == passing_style::out;
    }

    // The binding `entry` made from names, when whether it refers to them is
    // for its type to decide (`cpp2::owns_data`), or null when it surely
    // does: its type is a reference, a pointer or a standard view, or it is
    // a function expression, whose captures may be addresses, or a
    // `std::make_format_args` result, which refers to its arguments.
    [[nodiscard]] auto decider(const scope_entry& entry) const -> const scope_entry* {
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

    // Whether the local or statement parameter `entry` is known to own its
    // data (experiment `owning-last-use`): its type, declared or deduced,
    // does (`owns_data`), or its deduced type's initializer is a call whose
    // result does (`owning_result`) or a function expression whose captures
    // all do, `:() = f(s$)` for a `std::string` `s`.
    [[nodiscard]] auto owning_local(const scope_entry& entry) const -> bool {
        const auto type = callees_.types().type_of(entry);
        if (type && owns_data(*type)) return true;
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

    // Whether `value` of `tree` is a function expression whose captures own
    // their data: each copies a value of a type that does (`owns_data`).
    [[nodiscard]] auto owning_closure(const expression_text& tree, const expression& value) const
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
                return type && owns_data(*type);
            });
    }

    // Whether a value of the known type `type` owns all it holds: a result
    // struct `f_ret` whose named return values do, or as `owns_data` says.
    [[nodiscard]] auto owns_data(const known_type& type) const -> bool {
        if (const auto* function = type.returned_by) {
            const auto inside = scopes_.inside(function->symbol);
            return std::ranges::all_of(function->named_returns,
                [&](const initialized_parameter& named) {
                    return owns_data(named.value.type, inside);
                });
        }
        return owns_data(type.type, type.point);
    }

    // Whether a value of `type`, at `point`, owns all it holds, also through
    // a type alias: a fundamental type but `void`, which a smart pointer to
    // may point to anything; a standard string, container, smart
    // pointer but `std::weak_ptr`, `std::optional`, `std::variant`,
    // `std::tuple`, `std::pair`, `std::array` or `std::expected` whose type
    // arguments own theirs; `std::monostate`; a `std::chrono` duration or
    // time point; the runtime's `cpp2::taylor<R, dim>` of an `R`
    // that does; or a type of this program whose data members and bases do
    // (`owning_members`). A pointer, a reference, a view, a template
    // parameter or a type the translator cannot see may refer to objects.
    [[nodiscard]] auto owns_data(const type_id& type, scope_point point) const -> bool {
        const auto named = unaliased(type, scopes_, point);
        const auto& core = named.core();
        if (pointer_depth(named) > 0) return false;
        if (core.kind == type_kind::fundamental) return !core.is_void();
        if (core.kind != type_kind::name) return false;
        if (is_standard_integer_alias(core.text)) return true;
        const auto& names = core.components;
        const auto arguments_own = std::ranges::all_of(names, [&](const auto& component) {
            return std::ranges::all_of(component.arguments, [&](const type_id& argument) {
                return argument.kind == type_kind::expression || owns_data(argument, point);
            });
        });
        if (!arguments_own) return false;
        if (names.size() == 2 && names.front().identifier == "std") {
            // A string, or a class that holds no data.
            static const auto plain = std::set<std::string_view>{
                "string", "wstring", "u8string", "u16string", "u32string", "char_traits",
                "allocator", "less", "greater", "hash", "equal_to", "default_delete", "monostate"};
            // A template whose arguments are written: `std::pair(a, b)` deduces them.
            static const auto templates = std::set<std::string_view>{
                "basic_string", "vector", "deque", "list", "forward_list", "map", "multimap",
                "set", "multiset", "unordered_map", "unordered_multimap", "unordered_set",
                "unordered_multiset", "unique_ptr", "shared_ptr", "optional", "variant",
                "tuple", "pair", "array", "expected", "bitset", "complex"};
            const auto& last = names.back();
            return plain.contains(last.identifier) ||
                (templates.contains(last.identifier) && !last.arguments.empty());
        }
        // A duration or time point of `std::chrono` holds a number.
        if (names.size() == 3 && names[0].identifier == "std" && names[1].identifier == "chrono") {
            static const auto chrono = std::set<std::string_view>{
                "duration", "time_point", "nanoseconds", "microseconds", "milliseconds", "seconds",
                "minutes", "hours", "days", "weeks", "months", "years", "sys_days", "sys_seconds"};
            return chrono.contains(names.back().identifier);
        }
        // The runtime's Taylor series, which `@autodiff` uses, holds an array of its `R`.
        if (names.size() == 2 && names.front().identifier == "cpp2" &&
            names.back().identifier == "taylor" && names.back().arguments.size() == 2) {
            return true;
        }
        const auto* declared = callees_.types().declared_type({named, point});
        return declared != nullptr && owning_members(*declared);
    }

    // Whether the data members, held types and bases of the type `type` of
    // this program own all they hold (`owns_data`), and it has no virtual
    // function: a pointer to a polymorphic type may point to a derived object
    // that refers to more. A type that holds itself owns what its other
    // members do; an alias that `unaliased` does not resolve, as one of a
    // template's member, may name any type.
    [[nodiscard]] auto owning_members(const scope_entry& type) const -> bool {
        if (const auto known = owning_types_.find(&type); known != owning_types_.end()) {
            return known->second;
        }
        owning_types_[&type] = true;
        const auto declaration = types_.find(type.symbol);
        const auto result = declaration != types_.end() && declaration->second->alias.empty() &&
            std::ranges::all_of(declaration->second->members, [&](const ir_declaration& member) {
                if (member.kind == declaration_kind::function) {
                    return member.parameters.empty() ||
                        member.parameters.front().this_specifier == virtual_specifier::none;
                }
                return member.kind != declaration_kind::object || !member.alias.empty() ||
                    owns_data(member.type, scopes_.inside(member.symbol));
            }) &&
            std::ranges::all_of(declaration->second->held_types, [&](const type_id& held) {
                return owns_data(held, scopes_.inside(type.symbol));
            }) &&
            std::ranges::all_of(type.bases, [&](const type_id& base) {
                return owns_data(base, type.point());
            });
        owning_types_[&type] = result;
        return result;
    }

    // Whether `value`, at `point`, is a call whose result owns its data
    // (experiment `owning-last-use`): one of known type that does
    // (`owns_data`), or a member of an object of a standard type that
    // returns a size or a truth value, `v.size()`, `s.empty()` or
    // `m.contains(k)`, or of a string or string view `find`.
    [[nodiscard]] auto owning_result(const expression_text& tree, const expression& value,
                                     scope_point point) const -> bool {
        const auto& whole = ungrouped(tree.tokens, value);
        if (whole.kind != expression_kind::call || tree.tokens[whole.op].text != "(") return false;
        if (const auto type = callees_.types().type_of(tree, whole, point);
            type && owns_data(*type)) {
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

    // A function expression's captures are mentions where it appears.
    auto add_captures(std::string_view name, site_list& output) -> void {
        const auto* found = find_function_expression(program_.function_expressions, name);
        const auto symbol = function_expressions_.find(std::string{name});
        if (found == nullptr || symbol == function_expressions_.end()) {
            return;
        }
        const auto point = scopes_.outside(symbol->second);
        for (auto index = std::size_t{0}; index < found->captures.size(); ++index) {
            const auto& captured = sites({symbol->second, text_key::part::capture,
                                          static_cast<std::uint32_t>(index)},
                                         found->captures[index].expression, point, nullptr);
            for (auto held : captured.held) {
                held.at += output.sites.size();
                output.held.push_back(std::move(held));
            }
            output.sites.insert(output.sites.end(), captured.sites.begin(), captured.sites.end());
        }
    }

};


// Whether a declared type is or may be a Cpp1 reference: `cpp1_ref<T>`, a
// `decltype`, a template type parameter, which may be given explicitly as a
// reference, or a type depending on one, a type this translation unit does
// not declare, such as the Cpp1 alias `std::vector<T>::reference` or one a
// using-declaration names, or an alias of these.
auto may_be_reference(const type_id& written, const scope_model& scopes, scope_point at) -> bool {
    // The aliases followed: one that leads back to itself names no reference.
    auto followed = chain<const scope_model::entry*>{};
    const auto may_be = [&](const auto& self, const type_id& type, scope_point point) -> bool {
        if (type.kind == type_kind::reference || type.kind == type_kind::decltype_of ||
            type.kind == type_kind::cpp1) {
            return true;
        }
        if (type.kind == type_kind::constant) {
            return !type.children.empty() &&
                self(self, type.children.front(), point);
        }
        if (type.kind != type_kind::name || type.components.empty()) return false;
        const auto& last = type.components.back().identifier;
        if (type.is_dependent || last == "cpp1_ref" || last == "cpp1_rvalue_ref") return true;
        // A qualified name is looked up through this translation unit's scopes;
        // a member of a template specialization, such as `Box<int>::Inner`, is not.
        auto name = std::string{type.is_global ? "::" : ""};
        for (auto index = std::size_t{0}; index < type.components.size(); ++index) {
            const auto& component = type.components[index];
            if (index + 1 < type.components.size() && component.has_arguments) return true;
            if (index != 0) name += "::";
            name += component.identifier;
        }
        const auto* entry = scopes.lookup(name, point);
        if (entry != nullptr) entry = scopes.resolve(*entry);
        // An unresolved using-declaration names a Cpp1 declaration.
        if (entry == nullptr || entry->kind == scope_model::entry_kind::using_name) return true;
        if (entry->kind == scope_model::entry_kind::template_parameter) return true;
        return entry->kind == scope_model::entry_kind::type && !entry->alias.empty() && followed.add(entry) &&
            self(self, parse_type(entry->alias), entry->point());
    };
    return may_be(may_be, written, at);
}



// The type of the local or statement parameter `entry`, through the type
// aliases of this translation unit.
// The type of `entry`, or, of a local of unknown type constructed as a
// standard lock or immovable type, the type named, `std::scoped_lock` of
// `lock := std::scoped_lock(m);`.
auto local_type(const known_types& types, const scope_model::entry& entry)
    -> std::optional<type_id> {
    if (const auto type = types.type_of(entry)) {
        return unaliased(type->type, types.scopes(), type->point);
    }
    const auto from = types.initializer_of(entry);
    const auto* whole = from && from->text != nullptr ? whole_expression(from->text->tree()) : nullptr;
    if (whole == nullptr) return std::nullopt;
    const auto& tree = from->text->tree();
    const auto& value = ungrouped(tree.tokens, *whole);
    if (value.kind != expression_kind::call || value.children.empty() ||
        value.children.front().kind != expression_kind::name) {
        return std::nullopt;
    }
    const auto& callee = value.children.front();
    const auto named = unaliased(parse_type(tree.tokens, callee.first, callee.last), types.scopes(),
                                 from->point);
    return known_types::is_standard_lock(named) || known_types::is_immovable_standard(named)
        ? std::optional{named} : std::nullopt;
}

}  // namespace

auto find_last_uses_with_holders(const ir_program& program, const scope_model& scopes,
                                 const known_callees& callees, const experiment_set& experiments,
                                 bool known_lvalue_callees, initialization_plan& plan,
                                 std::vector<diagnostic>& diagnostics) -> void {
    auto sites = holder_sites{program, scopes, callees, experiments, known_lvalue_callees};
    flow::find_last_uses(program, scopes, sites, plan, diagnostics);
}

}  // namespace cppfrontier::safety_detail
