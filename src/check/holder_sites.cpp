// `holder_sites`, the sites of the definite last uses: what the known callees
// and the holders of each mention make of it.

#include "holder_sites.hpp"
#include "../flow/last_use.hpp"
#include "program_texts.hpp"
#include "../no_return.hpp"
#include "dangling.hpp"
#include "assignment_index.hpp"
#include "holder_reach.hpp"
#include "holder_types.hpp"
#include "../chain.hpp"
#include "../expression_queries.hpp"

namespace cppfrontier::safety_detail {

using flow::site_list;
using flow::use_site;

namespace {

auto may_be_reference(const type_id& type, const scope_model& scopes, scope_point point) -> bool;

auto local_type(const known_types& types, const scope_model::entry& entry)
    -> std::optional<type_id>;

// What the last uses learn from the callees and holders of each mention
// (`flow::last_use_sources`): the mentions in each text, the uses through the
// holders mentioned there, and the locals whose destructors join.
class holder_sites final : public flow::last_use_sources {
public:
    holder_sites(const ir_program& program, const scope_model& scopes,
                 const known_callees& callees,
                 bool known_lvalue_callees)
        : program_{program}, scopes_{scopes}, callees_{callees},
          holder_types_{program, scopes, callees.types()},
          assignments_{program, scopes, callees, holder_types_},
          reach_{program, scopes, callees, holder_types_, assignments_},
          known_lvalue_callees_{known_lvalue_callees} {
        for (const auto& declaration : program.declarations) {
            function_expressions_.emplace(declaration.name, declaration.symbol);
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
            for (const auto& [target, items] : reach_.reachable(*entry).by_target) {
                if (target == nullptr || items.empty()) continue;
                auto& joining = found->second[target];
                joining.index = index;
                joining.site.name = reach_.reachable(*entry).items[items.front()]->name;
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
        return reach_.taken_over(decider);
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
    // What the types of values say of what they hold.
    holder_types holder_types_;
    // The values assigned to each local and its parts.
    assignment_index assignments_;
    // What each local refers to through others.
    holder_reach reach_;
    // Whether a last use is kept unmoved where the callee is known to take a
    // non-const lvalue reference (`binds_lvalue_reference`), which without a
    // compile only the translator can tell; see `analyze_safety`.
    bool known_lvalue_callees_;
    std::unordered_map<std::string, symbol_id> function_expressions_;
    // For each statement list, its joining locals (`joined_in`).
    std::unordered_map<const statement_list*,
                       std::unordered_map<const scope_entry*, flow::joined_local>> joined_;
    // The mentions in each text (`sites`).
    std::map<text_key, site_list> sites_;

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
            if (holder_types_.may_be_of(target, *called.constructed)) {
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
                holder_types_.is_atomic_ref(*constructed, point);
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
                                  value.subject || indexed || value.operand || value.role == mention_role::copied ||
                                      ranges_argument(value) ||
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
                if (output.back().inout_argument) {
                    const auto passed = value.member_call != nullptr ? part_argument(value) : value;
                    if (known_callees::returns_reference(candidates(passed))) {
                        output.back().referring_call =
                            passed.callee_of != nullptr ? passed.callee_of : passed.call;
                    }
                }
                if (at && value.role != mention_role::moved && passes_move(value)) {
                    output.back().move_argument = interpolated_span(text, value.path)
                        .value_or(token_span(text, value.path.front(), {*at, *at}));
                }
                else if (at && value.role != mention_role::moved && value.path.size() == 1 &&
                         value.call != nullptr && value.call->kind == expression_kind::call &&
                         value.callee_of == nullptr && value.argument != 0 &&
                         target != nullptr && holder_types_.move_only(*target) &&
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
                        {output.size(), &reach_.reachable(*output.back().target), std::move(use)});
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
                return entry != nullptr && holder_types_.is_holder_type(found.type, entry->point()) &&
                    !(type && holder_types_.same_class_type(*type, {found.type, entry->point()}));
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
    // `:std::atomic_ref<int> = n`; the range of `std::span(v)`, which a span
    // of elements that may be written does not take as an rvalue; the argument of a member `swap`, the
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
                holder_types_.is_atomic_ref(parse_type(tree.tokens, type.first, type.last), point);
        }
        if (call.kind != expression_kind::call) return false;
        if (assignments_.cpp1_call_writes(tree, call, value.argument, point, true)) return true;
        if (value.argument == 0) return false;
        const auto& callee = ungrouped(tree.tokens, call.children.front());
        if (callee.kind == expression_kind::member && tree.tokens[callee.op].text == "." &&
            callee.children.size() == 2) {
            const auto member = name_spelling(tree, callee.children.back());
            return value.argument == 1 &&
                (member == "swap" || member == "compare_exchange_strong" ||
                 member == "compare_exchange_weak");
        }
        const auto name = assignments_.std_function_name(tree, call, point);
        if (name == "tie" || name == "make_format_args" || name == "make_wformat_args") {
            return true;
        }
        if (value.argument == 1) {
            const auto object = callees_.types().type_of(tree, callee, point);
            if (object && holder_types_.std_type_name(object->type, object->point).ends_with("_distribution")) {
                return true;
            }
        }
        return (name == "swap" && value.argument <= 2) ||
            (name == "getline" && value.argument == 2) ||
            (value.argument == 1 &&
             (name == "exchange" || name == "ref" || name == "cref" || name == "as_const" || name == "atomic_ref" ||
              name == "span" || name == "generate_canonical"));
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
                                 const known_callees& callees,
                                 bool known_lvalue_callees, initialization_plan& plan,
                                 std::vector<diagnostic>& diagnostics) -> void {
    auto sites = holder_sites{program, scopes, callees, known_lvalue_callees};
    flow::find_last_uses(program, scopes, sites, plan, diagnostics);
}

}  // namespace cppfrontier::safety_detail
