#include "check/safety_detail.hpp"
#include "check/typed_entities.hpp"
#include "facts.hpp"

// The `use-after-move` check and the experiment `linear`: a flow analysis of
// each function body, in each instantiation, that follows the moves of locals
// and parameters, with the types and callees Clang found.

namespace cppfrontier::safety_detail {

namespace {

// Whether a name has been moved from on the current path since it was last assigned.
enum class move_state : std::uint8_t { not_moved, maybe_moved, moved };

// Whether a local holds a value on the current path: a deferred local
// before its first assignment does not.
enum class value_state : std::uint8_t { empty, maybe, assigned };

// A path's facts about the moves of a local or parameter.
struct move_local final {
    enum mark : std::uint8_t {
        named_return_moves = 1,
        linear = 2,
        // Carrying a move from the previous iteration of a loop.
        carried_move = 4,
    };
    static constexpr std::uint8_t ordered_mark = 0;

    source_span declaration;
    std::string name;
    // The number of loops enclosing the declaration.
    int loop_depth = 0;
    bool named_return = false;
    // A local or parameter whose moves are followed: unless
    // `-no-use-after-move` one whose type is not a scalar, whose move is a
    // copy, and one of a `@linear` type.
    bool tracks_moves = false;
    move_state moved = move_state::not_moved;
    value_state value = value_state::assigned;
    // The statement that moved it.
    source_span moved_at;
    // While a loop is analyzed again from the state of its next iteration:
    // the statement inside the loop whose move reached this iteration.
    std::optional<source_span> carried;
    // The name of the `@linear` type of a value that must be consumed exactly
    // once, or empty.
    std::string linear_type;
    // The advice of the type, `linear_types::type::advice`.
    std::string linear_advice;
    // An `inout` or `out` parameter, whose value is the caller's: a linear
    // one must not be left moved from.
    bool borrowed = false;
    // A let-else name or a condition binding, a reference into its value, which only `move` moves.
    bool refers = false;
    // A capture `x$` of the function expression being analyzed, which its
    // closure holds for every call: a linear one is not consumed in the body.
    bool captured = false;
    // A name whose declaration has no type in the facts, which its first
    // mention's type decides.
    bool undecided = false;

    [[nodiscard]] auto marks() const -> std::uint8_t {
        auto result = std::uint8_t{0};
        if (named_return && tracks_moves) result |= named_return_moves;
        if (!linear_type.empty()) result |= linear;
        if (carried) result |= carried_move;
        return result;
    }
};

using move_map = flow::local_map<move_local>;

// For the moves of a local on one path through a text: `move name` moves
// it, and passing a linear value on consumes it, except in a contract;
// `name = value` and `out name` assign it, and any other use reads it.
struct move_access final {
    int moves = 0;
    int reads = 0;
    bool assigned = false;

    auto operator<=>(const move_access&) const = default;
};

auto add_use(move_access& result, const local_use& use, bool linear, bool contract) -> void {
    if (use.role == mention_role::assigned || use.role == mention_role::out) {
        result.assigned = true;
    }
    else if (linear ? !contract && (use.role == mention_role::moved || use.passes)
                    : use.role == mention_role::moved) {
        ++result.moves;
    }
    else {
        ++result.reads;
    }
}

// The distinct accesses of the paths through a text that `uses` make, from
// the choices at `depth`: the path choosing an alternative of an inspect
// expression makes the uses in its value, its pattern and guard, and possibly
// those in the patterns and guards of the alternatives before it, which may
// have failed before or after them; a path through `&&` or `||` makes the
// uses in its operands up to one where it stops.
auto move_accesses(const std::vector<const local_use*>& uses, bool linear, bool contract,
                   std::size_t depth = 0) -> std::vector<move_access> {
    const auto sum = [](const move_access& a, const move_access& b) {
        return move_access{a.moves + b.moves, a.reads + b.reads, a.assigned || b.assigned};
    };
    auto common = move_access{};
    // The uses in the tests and in the values of each alternative or operand.
    using groups = std::pair<std::vector<const local_use*>, std::vector<const local_use*>>;
    auto nodes = std::map<const expression*, std::map<std::size_t, groups>>{};
    for (const auto* use : uses) {
        if (use->choices.size() == depth) {
            add_use(common, *use, linear, contract);
        }
        else {
            const auto& [node, index] = use->choices[depth];
            auto& group = nodes[node][index];
            (use->in_values[depth] ? group.second : group.first).push_back(use);
        }
    }
    const auto accesses = [&](const std::vector<const local_use*>& group) {
        return group.empty() ? std::vector<move_access>{{}}
                             : move_accesses(group, linear, contract, depth + 1);
    };
    auto result = std::vector<move_access>{common};
    for (const auto& [node, operands] : nodes) {
        const auto inspect = node->kind == expression_kind::inspect;
        auto choices = std::set<move_access>{};
        // The accesses of the tests of the alternatives, or of the operands, passed so far.
        auto reached = std::set<move_access>{move_access{}};
        for (auto index = std::size_t{0}; index < node->children.size(); ++index) {
            if (inspect ? node->children[index].kind != expression_kind::alternative
                        : index == 0) {
                continue;
            }
            // A chain of `&&` or `||` may stop before each later operand.
            if (!inspect) choices.insert(reached.begin(), reached.end());
            const auto found = operands.find(index);
            const auto tests = found == operands.end() ? accesses({})
                                                       : accesses(found->second.first);
            const auto values = found == operands.end() ? accesses({})
                                                        : accesses(found->second.second);
            auto next = inspect ? reached : std::set<move_access>{};
            for (const auto& before : reached) {
                for (const auto& test : tests) {
                    next.insert(sum(before, test));
                    if (!inspect) continue;
                    for (const auto& value : values) choices.insert(sum(sum(before, test), value));
                }
            }
            reached = std::move(next);
        }
        if (!inspect) choices.insert(reached.begin(), reached.end());
        auto combined = std::set<move_access>{};
        for (const auto& path : result) {
            for (const auto& choice : choices) {
                combined.insert({path.moves + choice.moves, path.reads + choice.reads,
                                 path.assigned || choice.assigned});
            }
        }
        result.assign(combined.begin(), combined.end());
    }
    return result;
}

// Joins the state of another path into `result`.
auto merge_moves(move_local& result, const move_local& other) -> void {
    if (result.moved == move_state::not_moved) result.moved_at = other.moved_at;
    if (result.moved != other.moved) result.moved = move_state::maybe_moved;
    if (result.value != other.value) result.value = value_state::maybe;
}

auto same_position(const source_span& left, const source_span& right) -> bool {
    return left.begin.line == right.begin.line && left.begin.column == right.begin.column;
}

// The value that `entry` refers into when it is a let-else name or a
// condition binding, or null.
auto referred_value(const scope_entry& entry)
    -> std::pair<const expression_text*, const expression*> {
    if (entry.declaring_statement == nullptr || entry.declared_parameter != nullptr) return {};
    if (const auto* initializer = let_else_initializer(*entry.declaring_statement)) {
        const auto& tree = initializer->tree();
        return {&tree, &tree.root.children.front().children[0]};
    }
    const auto* condition = condition_of(*entry.declaring_statement);
    if (condition == nullptr || condition->empty()) return {};
    const auto& tree = condition->tree();
    return {&tree, bound_subject(tree, tree.root, entry.name).first};
}

// What `entry`, a let-else name or a condition binding, refers into, by the
// name its value leads with: an object the function owns (a temporary, a
// local, or a `copy`, `move` or `forward` parameter), a const one (an `in` parameter, `this`
// included), or another the function does not own, such as a dereferenced
// pointer's. A local that refers into another object, a let-else name, a
// condition binding or a reference, refers into what that object is.
enum class binding_referent : std::uint8_t { owned, constant, borrowed };

// The name or other operand that `value` leads with, as `x` of `(x.m)[i]`.
auto leading_operand(const expression_text& tree, const expression& value) -> const expression& {
    const auto* lead = &value;
    while (lead->kind == expression_kind::member || lead->kind == expression_kind::subscript ||
           (lead->kind == expression_kind::postfix && tree.tokens[lead->op].text != "*") ||
           (lead->kind == expression_kind::group && lead->children.size() == 1)) {
        lead = &lead->children.front();
    }
    return *lead;
}

// What `entry` refers into, which is bound to `value` of `tree`, written at `at`.
auto referent_of(const scope_entry& entry, const expression_text& tree, const expression& bound,
                 scope_point at, const scope_model& scopes) -> binding_referent {
    const auto& value = leading_operand(tree, bound);
    if (value.kind == expression_kind::postfix) return binding_referent::borrowed;
    if (value.kind != expression_kind::name) return binding_referent::owned;
    auto name = tree.tokens[value.first].text;
    const auto* found = scopes.lookup(name, at);
    for (const auto* from = &entry; found != nullptr && found != from &&
             found->kind == scope_model::entry_kind::object &&
             found->declared_parameter == nullptr && found->declaring_statement != nullptr &&
             !found->is_static_or_alias && !(name = bound_name(*found, scopes)).empty();) {
        from = found;
        found = scopes.lookup(name, scopes.at(*found->declaring_statement));
    }
    if (found == nullptr) {
        return name == "this" ? binding_referent::borrowed : binding_referent::owned;
    }
    if (const auto* parameter = found->declared_parameter) {
        if (is_this_parameter(*parameter) || parameter->passing == passing_style::in) {
            return binding_referent::constant;
        }
        return parameter->passing == passing_style::inout ||
                parameter->passing == passing_style::out
            ? binding_referent::borrowed : binding_referent::owned;
    }
    return found->kind == scope_model::entry_kind::object &&
            found->declaring_statement != nullptr && !found->is_static_or_alias
        ? binding_referent::owned : binding_referent::borrowed;
}

auto binding_referent_of(const scope_entry& entry, const scope_model& scopes) -> binding_referent {
    const auto referred = referred_value(entry);
    return referent_of(entry, *referred.first, *referred.second, scopes.at(*entry.declaring_statement), scopes);
}

// Whether `passing` hands the argument's value to the callee.
auto takes_value(passing value) -> bool {
    return value == passing::copy || value == passing::move || value == passing::forward;
}

struct move_facts final {
    move_map moves;
};

// What the analysis knows about the function being analyzed, which the
// contexts that run the defers on a throw and that analyze a loop again lack.
struct move_function_data final {
    // The locals the postconditions read where they are checked, after every
    // return, each with its first mention there.
    std::vector<std::pair<const scope_entry*, source_span>> postcondition_reads;
    // A constructor's leading member statements `m = x;`, which initialize `m`.
    std::set<statement_id> member_initializations;
    // Its result may be a reference, `-> forward T`.
    bool forwards = false;
};

using move_context = flow::walk_context<move_facts, move_function_data>;

// A diagnostic about a local, keyed by a code and a position, which is reported once.
using move_report = std::tuple<const scope_entry*, std::string_view, std::uint32_t, std::uint32_t>;

// The `@linear` types of the unit's files, or without a unit of the
// program, by the position of their declarations in their files; none
// unless `enabled`.
class linear_types final {
public:
    linear_types(const check_input& input, bool enabled) : input_{input} {
        if (!enabled) return;
        const auto add = [&](const ir_program& program) {
            ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
                if (declaration.kind == declaration_kind::type &&
                    std::ranges::find(declaration.metaclasses, "linear") != declaration.metaclasses.end()) {
                    if (const auto node = declaration_node(declaration)) {
                        const auto* arguments = metaclass_arguments_of(declaration, "linear");
                        auto advice = arguments == nullptr || arguments->empty()
                            ? std::nullopt : detail::message_text(arguments->front());
                        types_.emplace(std::pair{&program, node->span.begin},
                                       type{declaration.name, advice ? " - " + *advice : std::string{}});
                    }
                }
            });
        };
        if (input.unit == nullptr) add(input.program);
        else for (const auto& file : input.unit->files) add(file.program);
    }

    [[nodiscard]] auto empty() const -> bool { return types_.empty(); }

    struct type final {
        std::string name;
        // ` - message`, for the message of `@linear<"message">`, or empty.
        std::string advice;
    };

    // The `@linear` type `declaration`, or one without a name for another.
    [[nodiscard]] auto of(decl_ref declaration) const -> type {
        if (types_.empty()) return {};
        const auto declared = unit_declaration_of(input_, declaration);
        if (!declared) return {};
        const auto found = types_.find(std::pair{&declared->program, declared->node.span.begin});
        return found == types_.end() ? type{} : found->second;
    }

private:
    const check_input& input_;
    std::map<std::pair<const ir_program*, source_position>, type> types_;
};

// What a check run reads: the program, its names, and the facts of one context.
struct move_inputs final {
    const scope_model& scopes;
    const name_table& names;
    const std::vector<function_expression>& expressions;
    const cppfrontier::facts& known;
    context_id context = pattern_context;
    // Whether moves of values that are not linear are followed.
    bool use_after_move = false;
    // Experiment `try-operator`.
    bool try_operator = false;
    const linear_types& linear;
};

// The moves of one function body in one context, a client of
// `flow::forward_analysis`.
class move_analysis final {
public:
    using facts = move_facts;
    using function_data = move_function_data;
    using walk = flow::forward_analysis<move_analysis>;
    using path = flow::path_state<move_facts>;

    explicit move_analysis(const move_inputs& inputs) : in_{inputs}, scopes_{inputs.scopes} {}

    auto join(const facts& before, const std::vector<const path*>& paths) const -> facts {
        auto moves = std::vector<flow::path_locals<move_local>>{};
        for (const auto* path : paths) moves.push_back({&path->facts.moves, path->leaves});
        return {join_moves(before.moves, moves)};
    }

    // Whether `value` declares a local of a reference type, `r: cpp1_ref<T> = x`.
    [[nodiscard]] auto declares_reference(const statement& value) const -> bool {
        const auto* form = std::get_if<statement::declaration_form>(&value.form);
        return form != nullptr && form->declaration &&
            is_reference_type(form->declaration->type, scopes_, scopes_.at(value));
    }

    // Whether `value` declares a local whose constructor takes its first argument by reference,
    // `inout` or `in`, as `s: S = (x);` for an `S` that refers into `x`.
    [[nodiscard]] auto constructs_from_reference(const statement& value) const -> bool {
        const auto* entry = scopes_.declared_by(value);
        if (entry == nullptr) return false;
        auto end = entry->span.begin;
        end.column += static_cast<std::uint32_t>(entry->name.size());
        const auto callee = in_.known.callee({0, {entry->span.begin, end}, node_kind::name}, in_.context);
        return callee && callee->constructor && !callee->parameters.empty() &&
            !takes_value(callee->parameters.front());
    }

    // Whether `entry`, which refers into a `referent`, is followed as linear:
    // it owns its value, or is an `inout` or `out` parameter. `that` is not: a
    // move function hands its obligation to `this`.
    [[nodiscard]] auto may_be_linear(const scope_entry& entry, const move_local& local,
                                     binding_referent referent) const -> bool {
        return !local.named_return && referent == binding_referent::owned &&
            entry.name != "that" && !entry.is_expression_binding &&
            (entry.declaring_statement == nullptr || !declares_reference(*entry.declaring_statement));
    }

    // Declares the moves of the local or parameter `entry` at loop depth
    // `loop_depth`. The moves are followed of one that owns its value or is
    // an `inout` or `out` parameter, when its type is known: when it is
    // linear, and with `use_after_move` unless it is a scalar.
    auto declare(facts& facts, const scope_entry& entry, int loop_depth) -> void {
        if (const auto tested = tested_.extract(&entry)) {
            facts.moves.insert(scopes_, entry) = tested.mapped();
            return;
        }
        const auto* parameter = entry.declared_parameter;
        const auto* form = entry.declaring_statement != nullptr
            ? std::get_if<statement::declaration_form>(&entry.declaring_statement->form)
            : nullptr;
        auto& local = facts.moves.insert(scopes_, entry);
        local.declaration = entry.span;
        local.captured = entry.declared_capture != nullptr;
        local.name = flow::local_name(entry);
        local.loop_depth = loop_depth;
        local.refers = referred_value(entry).second != nullptr;
        local.named_return = flow::is_named_return(entry);
        const auto passing = parameter != nullptr ? parameter->passing : passing_style::move;
        // A statement parameter has an initializer.
        local.value = (passing == passing_style::out &&
                       entry.kind != scope_model::entry_kind::statement_parameter) ||
                (form != nullptr && form->declaration && form->declaration->initializer.empty())
            ? value_state::empty : value_state::assigned;
        // An `in` parameter is a const reference, which a move copies; so is a
        // let-else name or a condition binding into a const value. Only one into
        // an owned value must be consumed.
        const auto referent = local.refers ? binding_referent_of(entry, scopes_)
                                           : binding_referent::owned;
        if (entry.is_static_or_alias || passing == passing_style::in ||
            referent == binding_referent::constant) {
            return;
        }
        local.borrowed = passing == passing_style::inout || passing == passing_style::out;
        // A local declared without a value is a `deferred_init<T>` in the Cpp1,
        // so its type is the one written for it.
        const auto deferred = form != nullptr && form->declaration &&
            form->declaration->initializer.empty() && parameter == nullptr &&
            form->declaration->type.written();
        const auto type = deferred
            ? type_at({0, form->declaration->type.span, node_kind::type})
            : declared_type(entry);
        if (!type) {
            local.undecided = true;
            return;
        }
        decide(local, *type, may_be_linear(entry, local, referent));
    }

    // Analyzes `text`, which `statement` evaluates at `point`, in the order of
    // `flow::evaluation_groups`.
    auto evaluate(walk& walk, const statement& statement, const parsed_expression& text,
                  path& state, const move_context& context, int loop_depth, flow::text_kind kind,
                  scope_point point) -> void {
        // The bindings of a condition, which its later operands may mention.
        auto bound = std::vector<const scope_entry*>{};
        for (const auto& binding : bindings_of(statement, text)) {
            const auto* entry = scopes_.declared_by(binding);
            if (entry == nullptr) continue;
            tested_.erase(entry);
            declare(state.facts, *entry, loop_depth);
            bound.push_back(entry);
        }
        inspected_.clear();
        declare_inspected(state.facts, text.tree(), text.tree().root, loop_depth);
        auto uses = uses_of_locals(text, state.facts, context, point,
                                   kind == flow::text_kind::initializer &&
                                       !declares_reference(statement) && !constructs_from_reference(statement) &&
                                       !(statement.kind == statement_kind::return_statement &&
                                         returns_reference(state.facts, returned_name(text, point), context)),
                                   loop_depth,
                                   context.function != nullptr &&
                                       context.function->member_initializations.contains(
                                           statement.id));
        // The body, where a binding is in scope, is reached when each operand of the `&&` chain held.
        for (const auto* entry : bound) {
            const auto found = uses.find(entry);
            if (found == uses.end()) continue;
            for (auto& use : found->second) {
                const auto* chain = use.choices.empty() ? nullptr : use.choices.front().first;
                if (chain == nullptr || !flow::is_short_circuit(text.tree(), *chain) ||
                    text.tree().tokens[chain->children.front().last].text != "&&") {
                    continue;
                }
                use.choices.erase(use.choices.begin());
                use.in_values.erase(use.in_values.begin());
            }
        }
        analyze_text_moves(walk, statement.span, text, std::move(uses), state, context, false);
        for (const auto* entry : bound) {
            tested_.insert_or_assign(entry, state.facts.moves.at(entry));
            state.facts.moves.erase(entry);
        }
        for (const auto& [entry, subject] : inspected_) state.facts.moves.erase(entry);
    }

    // Declares the names that the inspect alternatives in `node` of `text`
    // bind to a value that is not const, whose moves are followed in their
    // guard and value; those of a `@linear` type are followed as others are.
    auto declare_inspected(facts& facts, const expression_text& text, const expression& node, int loop_depth)
        -> void {
        if (node.kind == expression_kind::inspect) {
            const auto& subject = node.children.front();
            const auto& lead = leading_operand(text, subject);
            for (const auto& child : node.children) {
                if (child.kind != expression_kind::alternative) continue;
                const auto parts = inspect_alternative_of(text.tokens, child);
                const auto at = text.position_of(parts.value->first);
                if (!at) continue;
                const auto point = scopes_.at(*at);
                const auto* into = lead.kind == expression_kind::name
                    ? scopes_.lookup(text.tokens[lead.first].text, point) : nullptr;
                const auto declare_name = [&](const expression& name) {
                    const auto* entry = scopes_.lookup(text.tokens[name.first].text, point);
                    if (entry == nullptr || !entry->is_expression_binding ||
                        referent_of(*entry, text, subject, point, scopes_) == binding_referent::constant ||
                        (into != nullptr && into->is_expression_binding && !facts.moves.contains(into))) {
                        return;
                    }
                    declare(facts, *entry, loop_depth);
                    inspected_.emplace(entry, into);
                };
                if (parts.binding != nullptr) declare_name(*parts.binding);
                if (parts.destructuring != nullptr) {
                    for (const auto& name : parts.destructuring->children) declare_name(name);
                }
            }
        }
        for (const auto& child : node.children) declare_inspected(facts, text, child, loop_depth);
    }

    // The bindings of the condition `text` of the `if` or `while` statement `value`.
    [[nodiscard]] static auto bindings_of(const statement& value, const parsed_expression& text)
        -> std::span<const statement::binding> {
        if (const auto* branch = std::get_if<statement::if_form>(&value.form); branch && &branch->condition == &text) {
            return branch->bindings;
        }
        if (const auto* loop = std::get_if<statement::loop_form>(&value.form);
            loop && &loop->condition == &text && value.kind == statement_kind::while_statement) {
            return loop->bindings;
        }
        return {};
    }

    // A contract may not be evaluated, and its mentions never consume a linear value.
    auto contract(walk& walk, const statement& statement,
                  const std::vector<const parsed_expression*>& texts, path& state,
                  const move_context& context) -> void {
        const auto point = scopes_.at(statement);
        for (const auto* text : texts) {
            auto uses = uses_of_locals(*text, state.facts, context, point, false);
            analyze_text_moves(walk, statement.span, *text, std::move(uses), state, context, true);
        }
    }

    static auto outcomes(const statement&, const parsed_expression&, const facts&, facts&, facts&,
                         const move_context&) -> void {}

    static auto branches(facts&, const facts&, const facts&, source_span, const move_context&)
        -> void {}

    auto close_scope(const facts& outer, facts& inner, bool leaves, const move_context& context)
        -> void {
        for (const auto* entry : move_map::differences(outer.moves, inner.moves)) {
            const auto* local = inner.moves.find(entry);
            if (local == nullptr || outer.moves.contains(entry)) continue;
            // A path that leaves by a jump was checked at the jump.
            if (!leaves) report_unconsumed(*entry, *local, context);
            inner.moves.erase(entry);
        }
    }

    static auto end_path(facts&) -> void {}

    // The moves made since `before` are possibly made.
    static auto restore(facts& thrown, const facts& before) -> void {
        for (const auto* entry : move_map::differences(thrown.moves, before.moves)) {
            const auto* found = before.moves.find(entry);
            if (found == nullptr || !thrown.moves.contains(entry)) continue;
            merge_moves(thrown.moves.edit(entry), *found);
        }
    }

    // A move made in an iteration reaches the next, where a second pass
    // finds its uses.
    static auto carry(const facts& before, facts& next, const move_context&) -> bool {
        auto carries = false;
        // A local the iteration leaves as it was is not carried.
        for (const auto* entry : move_map::differences(before.moves, next.moves)) {
            const auto* entered = before.moves.find(entry);
            if (entered == nullptr) continue;
            const auto& local = next.moves.at(entry);
            if (local.tracks_moves && local.moved != move_state::not_moved &&
                (entered->moved == move_state::not_moved ||
                 !same_position(entered->moved_at, local.moved_at))) {
                auto& carried = next.moves.edit(entry);
                carried.carried = carried.moved_at;
                carries = true;
            }
        }
        return carries;
    }

    static auto leave_loop(facts& path, const facts& before) -> void {
        auto carried = path.moves.marked(move_local::carried_move);
        const auto entered = before.moves.marked(move_local::carried_move);
        carried.insert(carried.end(), entered.begin(), entered.end());
        for (const auto* entry : carried) {
            if (path.moves.contains(entry) && before.moves.contains(entry)) {
                path.moves.edit(entry).carried = before.moves.at(entry).carried;
            }
        }
    }

    auto jump(const facts& facts, int loop_depth, const move_context& context) -> void {
        report_unconsumed(facts.moves, context, loop_depth);
    }

    // A named return value is read where the function returns.
    auto leaving(facts& facts, source_span at, flow::function_exit exit, const move_context& context) -> void {
        if (exit == flow::function_exit::error) return;
        for (const auto* entry : facts.moves.marked(move_local::named_return_moves)) {
            report_moved_use(*entry, facts.moves.at(entry), at, false, context);
        }
    }

    // The postconditions read the locals they name, `return name;` consumes
    // `returned_name`, unless it returns a reference to the caller's object, an `inout` or
    // `out` parameter, and each linear value must have been consumed. The
    // defers see the name intact, since such a return copies a name a defer
    // mentions.
    auto left(facts& facts, source_span at, flow::function_exit exit, const scope_entry* returned_name,
              const move_context& context) -> void {
        if (context.function != nullptr && exit != flow::function_exit::error) {
            for (const auto& [entry, mention] : context.function->postcondition_reads) {
                const auto* found = facts.moves.find(entry);
                if (found != nullptr && found->tracks_moves) {
                    report_moved_use(*entry, *found, mention, false, context);
                }
            }
        }
        if (const auto* found = facts.moves.find(returned_name);
            found != nullptr && found->tracks_moves && !returns_reference(facts, returned_name, context)) {
            auto& local = facts.moves.edit(returned_name);
            local.moved = move_state::moved;
            local.moved_at = at;
        }
        report_unconsumed(facts.moves, context, 0);
    }

    // Whether returning `name` returns a reference to the caller's object.
    [[nodiscard]] static auto returns_reference(const facts& facts, const scope_entry* name, const move_context& context)
        -> bool {
        const auto* found = facts.moves.find(name);
        return found != nullptr && found->borrowed && context.function != nullptr && context.function->forwards;
    }

    // The functions known not to return; a Cpp1 line's `[[noreturn]]` declarations are not.
    auto stops(const parsed_expression& text, scope_point point) const -> bool {
        static const auto declared = std::set<std::string, std::less<>>{};
        return calls_no_return(text.tree(), declared, [&](std::string name) -> std::optional<std::string> {
            const auto* found = scopes_.lookup(name, point);
            if (found != nullptr &&
                scopes_.resolve(*found)->kind != scope_model::entry_kind::using_name) {
                return std::nullopt;
            }
            return scopes_.without_namespace_aliases(std::move(name), point);
        });
    }

    auto returned_name(const parsed_expression& text, scope_point point) const
        -> const scope_entry* {
        const auto* value = whole_expression(text.tree());
        return value != nullptr && is_single_name(*value)
            ? name_at(text.tree(), value->first, point) : nullptr;
    }

    // Declares the named return values, which the body declares first, so
    // that the postconditions see them.
    auto declare_named_returns(const ir_declaration& declaration, facts& facts) -> void {
        if (!declaration.function_statements) return;
        for (const auto& statement : declaration.function_statements->statements) {
            const auto* form = std::get_if<statement::declaration_form>(&statement->form);
            if (form == nullptr || !form->declaration || !form->declaration->is_named_return) break;
            if (const auto* entry = scopes_.declared_by(*statement)) declare(facts, *entry, 0);
        }
    }

    // The locals of `facts` that the checked postconditions of `declaration`
    // read, apart from their captures, each with its first mention.
    auto postcondition_reads(const ir_declaration& declaration, const facts& facts,
                             const move_context& context) const
        -> std::vector<std::pair<const scope_entry*, source_span>> {
        auto result = std::vector<std::pair<const scope_entry*, source_span>>{};
        const auto point = scopes_.inside(declaration.symbol);
        for (const auto& contract : declaration.contracts) {
            if (!contract.is_post || contract.group == "unevaluated") continue;
            const auto group = contract_group_text(contract);
            auto texts = std::vector<const parsed_expression*>{&contract.condition,
                                                               &contract.message, &group};
            for (const auto& flag : contract.flags) texts.push_back(&flag);
            for (const auto* text : texts) {
                for (const auto& [entry, uses] :
                     uses_of_locals(*text, facts, context, point, false)) {
                    if (std::none_of(result.begin(), result.end(),
                                     [&](const auto& read) { return read.first == entry; })) {
                        result.emplace_back(entry, uses.front().where().value_or(
                            token_span(*text, uses.front().token, declaration.span)));
                    }
                }
            }
        }
        return result;
    }

    // An expression body, evaluated once, moves as `return body;` does,
    // unless it throws, and returns.
    auto analyze_expression_body(walk& walk, const ir_declaration& declaration, path& state,
                                 const move_context& context) -> void {
        const auto point = scopes_.inside(declaration.symbol);
        const auto& text = declaration.body;
        const auto& tokens = text.tree().tokens;
        if (!tokens.empty() && tokens.front().text == "throw") return;
        const auto at = token_span(text, 0, declaration.span);
        const auto reference = returns_reference(state.facts, returned_name(text, point), context);
        analyze_text_moves(walk, at, text, uses_of_locals(text, state.facts, context, point, !reference),
                           state, context, false);
        walk.leave_function(state, at, context, flow::function_exit::end, returned_name(text, point));
    }

private:
    const move_inputs& in_;
    const scope_model& scopes_;
    std::set<move_report> reported_;
    // The bindings of the condition last evaluated, as it leaves them for its body.
    std::map<const scope_entry*, move_local> tested_;
    // The names that the inspect alternatives of the text being evaluated bind,
    // each with the local that its subject leads with, or null.
    std::map<const scope_entry*, const scope_entry*> inspected_;

    // The local a name at token `index` of `text` names.
    [[nodiscard]] auto name_at(const expression_text& text, std::size_t index, scope_point point) const
        -> const scope_entry* {
        const auto& name = text.tokens[index].text;
        if (const auto* binding = in_.names.at(text, index);
            binding != nullptr && binding->name == name &&
            (binding->found != nullptr || binding->use == name_use::capture)) {
            return binding->use == name_use::capture ? scopes_.declared_as(*binding->capture)
                                                     : binding->found;
        }
        return scopes_.lookup(name, point);
    }

    [[nodiscard]] auto type_at(const cpp2_ref& node) const -> std::optional<type_ref> {
        return in_.known.type_of(node, in_.context);
    }

    // The type of the object `entry` declares: at its name, or for a capture
    // `x$`, at the capture.
    [[nodiscard]] auto declared_type(const scope_entry& entry) const -> std::optional<type_ref> {
        if (const auto* capture = entry.declared_capture) {
            const auto& text = capture->expression;
            const auto begin = text.empty() ? std::nullopt : text.position_of(0);
            if (!begin) return std::nullopt;
            auto end = *begin;
            end.column += static_cast<std::uint32_t>(text.source().size() + 1);
            return type_at({0, {*begin, end}, node_kind::capture});
        }
        auto end = entry.span.begin;
        end.column += static_cast<std::uint32_t>(entry.name.size());
        return type_at({0, {entry.span.begin, end}, node_kind::name});
    }

    // Decides whether `local` of type `type` is followed, and with `may_be_linear`,
    // whether it is a value of a `@linear` type.
    auto decide(move_local& local, type_ref type, bool may_be_linear) const -> void {
        local.undecided = false;
        const auto& info = in_.known.type(type);
        if (info.dependent) return;
        if (may_be_linear && info.declaration) {
            auto linear = in_.linear.of(*info.declaration);
            local.linear_type = std::move(linear.name);
            local.linear_advice = std::move(linear.advice);
        }
        local.tracks_moves = !local.linear_type.empty() || (in_.use_after_move && !info.scalar);
    }

    // What the function a call resolves to does with an argument.
    struct received final {
        std::optional<passing> how;
        // It gives the argument a new value (`clang::reinitializes`, `cpp2::reinitializes`).
        bool reinitializes = false;
    };

    // What the function the call resolves to does with the mention `value`, a
    // whole argument, or for `xs...` with each argument from there on; none
    // for a call Clang did not resolve, and empty when `value` is no
    // argument. The object of `x.f()`
    // is argument 0, the object of a member function or the first parameter
    // of a free one; the callee `f` of `f()` passes the object `f`.
    [[nodiscard]] auto receives(const mention& value) const -> std::optional<std::vector<received>> {
        const auto* call = value.callee_of != nullptr ? value.callee_of : value.call;
        if (call == nullptr) return std::vector<received>{};
        const auto& text = *value.text;
        const auto operator_call = call->kind == expression_kind::binary ||
            call->kind == expression_kind::assignment;
        const auto node = operator_call
            ? expression_node(text, call->children[0].last, call->children[0].last + 1,
                              node_kind::operator_)
            : expression_node(text, *call);
        if (!node) return std::vector<received>{};
        const auto callee = in_.known.callee(*node, in_.context);
        if (!callee) return std::nullopt;
        auto result = std::vector<received>{};
        const auto object = received{callee->object, callee->reinitializes_object};
        const auto argument = value.callee_of != nullptr ? 0 : value.argument;
        if (call->kind == expression_kind::call) {
            const auto member = call->children.front().kind == expression_kind::member;
            if (callee->object || !member) result.push_back(object);
        }
        else if (call->kind == expression_kind::typed_value) {
            result.emplace_back();
        }
        else if (callee->object) {
            result.push_back(object);
        }
        for (auto index = std::size_t{0}; index < callee->parameters.size(); ++index) {
            result.push_back({callee->parameters[index],
                              index < callee->reinitializes.size() && callee->reinitializes[index]});
        }
        if (argument >= result.size()) return std::vector<received>{};
        if (!value.spread) result.resize(argument + 1);
        result.erase(result.begin(), result.begin() + static_cast<std::ptrdiff_t>(argument));
        return result;
    }

    // Whether the mention `value` is passed to a `copy`, `move` or `forward`
    // parameter. A call Clang did not resolve is ill-formed, which it reports:
    // the value is taken as passed on, so that the call is the only report.
    [[nodiscard]] auto passes_by_value(const mention& value) const -> bool {
        const auto found = receives(value);
        return !found || (!found->empty() && std::ranges::all_of(*found, [](const received& one) {
            return one.how && takes_value(*one.how);
        }));
    }

    // Whether the mention `value` is an operand of `x == nullptr` or
    // `x != nullptr`, which asks whether a pointer was moved from.
    static auto compared_with_null(const mention& value) -> bool {
        if (value.call == nullptr || value.call->kind != expression_kind::binary ||
            value.call->children.size() != 2) {
            return false;
        }
        const auto& tokens = value.text->tokens;
        const auto& op = tokens[value.call->children[0].last].text;
        const auto& other = value.call->children[1 - value.argument];
        return (op == "==" || op == "!=") && other.last == other.first + 1 &&
            tokens[other.first].text == "nullptr";
    }

    // Whether the mention `value` is passed to a function that gives it a new value.
    [[nodiscard]] auto refilled(const mention& value) const -> bool {
        const auto found = receives(value);
        return found && !found->empty() && std::ranges::all_of(*found, &received::reinitializes);
    }

    // Whether `entry` has no report `code` at `at` yet, which records it.
    // While a loop is analyzed again, only `move-in-loop`, a report of `carried`, is made.
    [[nodiscard]] auto first_report(const scope_entry& entry, std::string_view code,
                                    source_span at, const move_context& context,
                                    bool carried = false) -> bool {
        return (context.loop_diagnostics == nullptr || carried) &&
            reported_.insert({&entry, code, at.begin.line, at.begin.column}).second;
    }

    static auto join_moves(const move_map& before,
                           const std::vector<flow::path_locals<move_local>>& paths) -> move_map {
        return flow::join_locals(before, paths,
            [](move_local& local, const move_local& found, flow::join_run run) {
                if (!run.reaches) return;
                if (run.first) {
                    local.moved = found.moved;
                    local.moved_at = found.moved_at;
                    local.carried = found.carried;
                    local.value = found.value;
                }
                else {
                    merge_moves(local, found);
                    if (!local.carried) local.carried = found.carried;
                }
            }).locals;
    }

    // Reports a `@linear` value that a path leaving its scope has not consumed,
    // or for an `inout` or `out` parameter, has left moved from.
    auto report_unconsumed(const scope_entry& entry, const move_local& local,
                           const move_context& context) -> void {
        if (local.linear_type.empty() || local.captured ||
            local.moved == (local.borrowed ? move_state::not_moved : move_state::moved) ||
            !first_report(entry, "linear-not-consumed", local.declaration, context)) {
            return;
        }
        context.diagnostics->push_back({"linear-not-consumed", diagnostic_severity::error,
            local.declaration, local.linear_type + " " + local.name +
            (local.borrowed ? " is moved from and not reassigned on every path"
                            : " is not consumed on every path" + local.linear_advice)});
    }

    // Reports the `@linear` values declared at `loop_depth` or deeper, whose
    // scope the current path leaves.
    auto report_unconsumed(const move_map& moves, const move_context& context, int loop_depth)
        -> void {
        for (const auto* entry : moves.marked(move_local::linear)) {
            const auto& local = moves.at(entry);
            if (local.loop_depth >= loop_depth) report_unconsumed(*entry, local, context);
        }
    }

    // Whether the local `entry` is a view that a for-comprehension
    // initializes, which reads the locals the comprehension mentions where it
    // is used: of a type not known to own its data, as a range view is.
    auto viewing_comprehension(const scope_entry& entry) const -> const parsed_expression* {
        const auto* declaring = entry.declaring_statement;
        const auto* form = declaring != nullptr
            ? std::get_if<statement::declaration_form>(&declaring->form) : nullptr;
        if (form == nullptr || !form->declaration || form->declaration->initializer.empty()) {
            return nullptr;
        }
        const auto& initializer = form->declaration->initializer;
        const auto* range = whole_expression(initializer.tree());
        if (range == nullptr || range->kind != expression_kind::comprehension) return nullptr;
        const auto type = declared_type(entry);
        if (!type) return nullptr;
        const auto owns = in_.known.owns(*type);
        return owns != ownership::owner && owns != ownership::value ? &initializer : nullptr;
    }

    // The uses in `text` of the locals of `facts` its mentions name at `point`,
    // in declaration order. With `initializer`, the text initializes a value, as
    // a capture `x$` initializes the capture, and so does the right operand of a
    // constructor's leading member statement `m = x;` with `member_initialization`,
    // or of the first assignment `d = x;` of a deferred local. At `loop_depth`, a
    // local declared outside the loop has no definite last use, and a let-else
    // name's last use leaves it a reference.
    auto uses_of_locals(const parsed_expression& text, const facts& facts,
                        const move_context& context, scope_point point, bool initializer,
                        int loop_depth = 0, bool member_initialization = false) const
        -> local_uses {
        auto result = local_uses{};
        const auto* initialized = [&]() -> const expression* {
            const auto* whole = whole_expression(text.tree());
            if (initializer || whole == nullptr || whole->kind != expression_kind::assignment ||
                text.tree().tokens[whole->op].text != "=" || whole->children.size() != 2) {
                return nullptr;
            }
            // The value, `x` or `(x)`, as for an initializer.
            const auto* value = &whole->children.back();
            while (value->kind == expression_kind::group && value->children.size() == 1 &&
                   !is_list_group(text.tree().tokens, *value)) {
                value = &value->children.front();
            }
            if (member_initialization) {
                const auto& member = whole->children.front();
                const auto* entry = is_single_name(member) ? name_at(text.tree(), member.first, point) : nullptr;
                return entry != nullptr && is_reference_type(entry->type, scopes_, entry->point()) ? nullptr : value;
            }
            const auto& target = whole->children.front();
            if (!is_single_name(target)) return nullptr;
            const auto* entry = name_at(text.tree(), target.first, point);
            const auto* local = entry != nullptr ? facts.moves.find(entry) : nullptr;
            return local != nullptr && local->value == value_state::empty ? value : nullptr;
        }();
        for_each_mention(text.tree(), scopes_, [&](const mention& value) {
            if (value.compile_time || value.function_name) return;
            const auto* entry = name_at(*value.text, value.token, point);
            auto captured = std::optional<source_span>{};
            if (value.capture != nullptr) {
                if (const auto begin = value.capture->position_of(value.token)) {
                    auto end = *begin;
                    end.column += static_cast<std::uint32_t>(value.name().size());
                    captured = source_span{*begin, end};
                }
            }
            if (entry == nullptr || !facts.moves.contains(entry)) return;
            if (facts.moves.at(entry).undecided) decide_at(facts, *entry, value);
            const auto& local = facts.moves.at(entry);
            if (local.linear_type.empty() && compared_with_null(value)) return;
            auto passes = false;
            if (!local.linear_type.empty()) {
                const auto* whole = whole_expression(*value.text);
                passes = whole != nullptr && whole->first == value.token &&
                    is_single_name(*whole) &&
                    (value.capture || (initializer && value.text == &text.tree()));
                passes = passes || (initialized != nullptr && value.text == &text.tree() &&
                                    is_single_name(*initialized) &&
                                    initialized->first == value.token);
                // A member's initializer `m = x` calls no assignment.
                const auto initializes = member_initialization && value.text == &text.tree() &&
                    value.call == whole_expression(text.tree());
                if (!passes && !initializes) passes = passes_by_value(value);
            }
            // A call that refills a name assigns it; a linear value it would drop.
            const auto role = value.role == mention_role::read && local.tracks_moves &&
                    local.linear_type.empty() && refilled(value)
                ? mention_role::assigned : value.role;
            auto& use = result[entry].emplace_back(local_use{role, value.path.front(), passes});
            use.path = value.path;
            use.unmoved = passes && value.role != mention_role::moved && !local.captured &&
                ((context.defer_entry != nullptr && context.defer_entry->moves.contains(entry)) ||
                 loop_depth > local.loop_depth || local.refers);
            flow::locate_use(text.tree(), value.path.front(), use);
            // An inspect in a comprehension binds its names anew for each element.
            if (entry->is_expression_binding) use.repeated = false;
            if (value.capture == nullptr && value.path.size() >= 3) use.interpolated = &text;
            use.span = captured;
            // A local that a for-comprehension initializes, a view, reads the
            // locals the comprehension mentions where it is used.
            if (const auto* view = viewing_comprehension(*entry)) {
                const auto at = scopes_.at(*entry->declaring_statement);
                for_each_mention(view->tree(), scopes_, [&](const mention& inner) {
                    const auto* target = name_at(*inner.text, inner.token, at);
                    if (inner.compile_time || target == nullptr || target == entry ||
                        !facts.moves.contains(target)) {
                        return;
                    }
                    auto read = use;
                    read.role = mention_role::read;
                    read.passes = read.unmoved = false;
                    result[target].push_back(std::move(read));
                });
            }
            // A name that refers into a local, a let-else name, a condition or
            // inspect binding or a reference, reads that local where it is used.
            const auto referred_local = [&](const scope_entry& from) -> const scope_entry* {
                if (const auto found = inspected_.find(&from); found != inspected_.end()) return found->second;
                if (from.declaring_statement == nullptr) return nullptr;
                const auto name = bound_name(from, scopes_);
                return name.empty() ? nullptr : scopes_.lookup(name, scopes_.at(*from.declaring_statement));
            };
            for (const auto* from = entry;;) {
                const auto* target = referred_local(*from);
                if (target == nullptr || target == from || !facts.moves.contains(target)) break;
                auto read = use;
                read.role = mention_role::read;
                read.passes = read.unmoved = false;
                result[target].push_back(std::move(read));
                from = target;
            }
        }, &in_.expressions, {}, false, false, nullptr, true);
        return result;
    }

    // Decides an undecided local by the type of its mention `value`.
    auto decide_at(const facts& facts, const scope_entry& entry, const mention& value) const
        -> void {
        if (value.capture != nullptr) return;
        const auto node = expression_node(*value.text, value.token, value.token + 1,
                                          node_kind::name);
        const auto type = node ? type_at(*node) : std::nullopt;
        if (!type) return;
        // The facts of a path are shared until edited; the decision holds on every path.
        auto& local = const_cast<move_facts&>(facts).moves.edit(&entry);
        const auto referent = local.refers ? binding_referent_of(entry, scopes_)
                                           : binding_referent::owned;
        decide(local, *type, may_be_linear(entry, local, referent));
    }

    // A value moved from is valid to use, though unspecified; a consumed
    // `@linear` value is not.
    static auto severity_of(const move_local& local) -> diagnostic_severity {
        return local.linear_type.empty() ? diagnostic_severity::warning : diagnostic_severity::error;
    }

    // Reports a use in `statement` of `local`, moved on some path reaching
    // it, once per move: as `move-in-loop` when the move reached it from the
    // previous iteration of a loop.
    auto report_moved_use(const scope_entry& entry, const move_local& local, source_span at,
                          bool consumes, const move_context& context) -> void {
        if (local.carried && first_report(entry, "moved-use", *local.carried, context, true)) {
            context.loop_diagnostics->push_back({"move-in-loop", severity_of(local),
                *local.carried, local.name +
                " is moved inside a loop and is used moved-from on the next iteration"});
        }
        if (local.moved == move_state::not_moved ||
            !first_report(entry, "moved-use", local.moved_at, context)) {
            return;
        }
        const auto line = std::to_string(local.moved_at.begin.line);
        const auto verb = consumes ? std::string{"consumed"} : std::string{"moved"};
        const auto again = consumes ? " and is consumed again here" : " and is used here";
        if (local.moved == move_state::moved) {
            context.diagnostics->push_back({consumes ? "linear-consumed-twice" : "use-after-move",
                severity_of(local), at,
                local.name + " was " + verb + " on line " + line + again});
        }
        else {
            context.diagnostics->push_back({
                consumes ? "linear-consumed-twice" : "use-after-maybe-move",
                severity_of(local), at,
                local.name + " may have been " + verb + " on line " + line + again});
        }
    }

    // Reports a use of a moved name in `text`, at the name's first mention,
    // and records the moves and assignments the text makes, each at its
    // mention; `statement_span` is the statement, for a mention without a
    // position. A name moved and used again on one path through a statement
    // is reported, unless the use is read before the move (`read_before`).
    // Under `linear`, assigning a linear value that is not consumed drops it.
    auto analyze_moves(const parsed_expression& text, source_span statement_span,
                       const local_uses& uses, facts& facts, const move_context& context,
                       bool contract) -> void {
        for (const auto& [entry, local_uses] : uses) {
            if (local_uses.empty()) continue;
            if (!facts.moves.at(entry).tracks_moves) {
                if (std::ranges::any_of(local_uses, [](const local_use& use) {
                        return use.role == mention_role::assigned || use.role == mention_role::out;
                    }) && facts.moves.at(entry).value != value_state::assigned) {
                    facts.moves.edit(entry).value = value_state::assigned;
                }
                continue;
            }
            auto& local = facts.moves.edit(entry);
            const auto linear = !local.linear_type.empty();
            const auto span_of = [&](const local_use& use) {
                return use.where().value_or(token_span(text, use.token, statement_span));
            };
            const auto at = span_of(*std::ranges::min_element(local_uses, {}, &local_use::token));
            const auto access_of = [&](const local_use& use) {
                auto access = move_access{};
                add_use(access, use, linear, contract);
                return access;
            };
            const auto moving = std::ranges::find_if(local_uses, [&](const local_use& use) {
                return access_of(use).moves > 0;
            });
            const auto moved_at = moving == local_uses.end() ? at : span_of(*moving);
            if (linear && local.captured && moving != local_uses.end() &&
                first_report(*entry, "consumed-capture", moved_at, context)) {
                context.diagnostics->push_back({"linear-consumed-twice", diagnostic_severity::error,
                    moved_at, local.name + " is consumed in a function expression, whose body each "
                    "call runs with the same capture - consume the outer value, or take it as a "
                    "parameter"});
            }
            if (std::any_of(local_uses.begin(), local_uses.end(),
                            [](const local_use& use) { return use.unmoved; }) &&
                first_report(*entry, "linear-not-consumed", at, context)) {
                const auto deferred = context.defer_entry != nullptr &&
                    context.defer_entry->moves.contains(entry);
                const auto reason = !deferred && local.refers
                    ? local.name + " refers into the value it was bound to"
                    : std::string{deferred ? "a defer body" : "a loop"} + " does not move " +
                        local.name + ", which is declared outside it";
                context.diagnostics->push_back({"linear-not-consumed", diagnostic_severity::error,
                    at, reason + ", so passing it on does not consume it - write 'move " +
                        local.name + "'"});
            }
            auto pointers = std::vector<const local_use*>{};
            for (const auto& use : local_uses) pointers.push_back(&use);
            const auto paths = move_accesses(pointers, linear, contract);
            const auto any = [&](const auto& test) {
                return std::any_of(paths.begin(), paths.end(), test);
            };
            const auto moves = any([](const move_access& path) { return path.moves > 0; });
            // Whether an assignment in the text after the mention `from`, if any, comes before `use`.
            const auto assigns = any([](const move_access& path) { return path.assigned; });
            const auto assigned_before = [&](const local_use& use, const local_use* from) {
                if (!assigns) return false;
                auto assigning = std::vector<const local_use*>{};
                for (const auto& other : local_uses) {
                    if (access_of(other).assigned &&
                        (from == nullptr || flow::evaluated_before(text.tree(), from->token, other.token))) {
                        assigning.push_back(&other);
                    }
                }
                return flow::outs_initialize_before(text.tree(), assigning, use.token);
            };
            if (std::ranges::any_of(local_uses, [&](const local_use& use) {
                    return !access_of(use).assigned && !assigned_before(use, nullptr);
                })) {
                report_moved_use(*entry, local, at, linear && moves, context);
            }
            const auto repeated = std::ranges::find_if(local_uses, [&](const local_use& use) {
                return use.repeated &&
                    (use.role == mention_role::moved || (linear && !contract && use.passes));
            });
            if (repeated != local_uses.end() &&
                first_report(*entry, "same-statement", at, context)) {
                context.diagnostics->push_back({linear ? "linear-consumed-twice" : "move-in-loop",
                    severity_of(local), at, local.name +
                    (linear ? " is consumed" : " is moved") + " in a comprehension, whose guard "
                    "and value are evaluated once per element"});
                // A later use reports no more of this move.
                static_cast<void>(first_report(*entry, "moved-use", moved_at, context));
            }
            // A move and another use that can both be evaluated, unless the
            // other is read before the move or after an assignment that
            // follows it; whether one such use is a move.
            auto conflict = std::optional<bool>{};
            for (const auto& move_use : local_uses) {
                if (access_of(move_use).moves == 0) continue;
                for (const auto& use : local_uses) {
                    const auto access = access_of(use);
                    if (&use == &move_use || access.assigned || flow::exclusive(use, move_use) ||
                        flow::read_before(text.tree(), use.token, move_use.token) ||
                        assigned_before(use, &move_use) || assigned_before(move_use, &use)) {
                        continue;
                    }
                    conflict = conflict.value_or(false) || access.moves > 0;
                }
            }
            if (conflict && first_report(*entry, "same-statement", at, context)) {
                const auto twice = linear && *conflict;
                context.diagnostics->push_back({twice ? "linear-consumed-twice" : "use-after-move",
                    severity_of(local), at, local.name +
                    (twice ? " is consumed twice in the same statement"
                           : " is moved and used again in the same statement")});
            }
            if (linear && local.moved != move_state::moved && local.value == value_state::assigned &&
                any([](const move_access& path) { return path.assigned && path.moves == 0; }) &&
                first_report(*entry, "linear-overwritten", at, context)) {
                context.diagnostics->push_back({"linear-not-consumed", diagnostic_severity::error,
                    at, local.linear_type + " " + local.name +
                    " is assigned before it is consumed" + local.linear_advice});
            }
            // Whether a move comes after every assignment on its path.
            const auto moved_last = std::ranges::any_of(local_uses, [&](const local_use& use) {
                return access_of(use).moves > 0 &&
                    std::ranges::all_of(local_uses, [&](const local_use& other) {
                        return !access_of(other).assigned || flow::exclusive(use, other) ||
                            flow::evaluated_before(text.tree(), other.token, use.token);
                    });
            });
            const auto assigned_last = [&](const move_access& path) {
                return path.assigned && (path.moves == 0 || !moved_last);
            };
            // The state after the statement joins its paths.
            auto after = std::optional<move_state>{};
            auto value = std::optional<value_state>{};
            for (const auto& path : paths) {
                const auto state = assigned_last(path) ? move_state::not_moved
                    : path.moves > 0             ? move_state::moved
                                                 : local.moved;
                after = !after || *after == state ? state : move_state::maybe_moved;
                const auto held = path.assigned ? value_state::assigned : local.value;
                value = !value || *value == held ? held : value_state::maybe;
            }
            if (any([&](const move_access& path) { return path.moves > 0 && !assigned_last(path); })) {
                local.moved_at = moved_at;
            }
            if (std::all_of(paths.begin(), paths.end(), [](const move_access& path) {
                    return path.assigned || path.moves > 0; })) {
                local.carried.reset();
            }
            local.moved = *after;
            local.value = *value;
        }
    }

    // Records the moves of `uses`, the uses of `text`, which a statement at
    // `span` evaluates; `?` may return early between its groups.
    auto analyze_text_moves(walk& walk, source_span span, const parsed_expression& text,
                            local_uses uses, path& state, const move_context& context,
                            bool contract) -> void {
        const auto groups = flow::evaluation_groups(text, std::move(uses), in_.try_operator);
        for (auto index = std::size_t{0}; index < groups.size(); ++index) {
            analyze_moves(text, span, groups[index], state.facts, context, contract);
            if (index + 1 < groups.size()) walk.exit_early(state, span, context);
        }
    }
};

// The codes the analysis reports; the walk's own (`missing-return`,
// `let-else-falls-through`) come from the pre-Clang analyses.
auto is_move_code(std::string_view code) -> bool {
    return code == "use-after-move" || code == "use-after-maybe-move" || code == "move-in-loop" ||
        code == "linear-not-consumed" || code == "linear-consumed-twice";
}

// Analyzes the moves of `declaration` in the context of `inputs`.
auto analyze_function(const ir_declaration& declaration, const move_inputs& inputs)
    -> std::vector<diagnostic> {
    const auto& scopes = inputs.scopes;
    auto diagnostics = std::vector<diagnostic>{};
    auto analysis = move_analysis{inputs};
    auto walk = move_analysis::walk{analysis, scopes, flow::early_exit_of(declaration)};
    auto context = move_context{&diagnostics};
    auto state = move_analysis::path{};
    for (const auto& parameter : declaration.parameters) {
        const auto* entry = scopes.declared_as(parameter);
        if (entry != nullptr && !is_this_parameter(parameter) && parameter.name != "_") {
            analysis.declare(state.facts, *entry, 0);
        }
    }
    if (const auto* expression = find_function_expression(inputs.expressions, declaration.name)) {
        for (const auto& capture : expression->captures) {
            if (const auto* entry = scopes.declared_as(capture)) {
                analysis.declare(state.facts, *entry, 0);
            }
        }
    }
    analysis.declare_named_returns(declaration, state.facts);
    auto data = move_function_data{analysis.postcondition_reads(declaration, state.facts, context)};
    for (const auto& initializer : declaration.member_initializers) {
        if (initializer.source) data.member_initializations.insert(*initializer.source);
    }
    const auto form = return_form_of(declaration);
    data.forwards = form == return_form::declared_forwarding || form == return_form::deduced_forwarding ||
        form == return_form::deduced_forwarding_ref;
    context.function = &data;
    if (!declaration.function_statements) {
        analysis.analyze_expression_body(walk, declaration, state, context);
    }
    else {
        // The closing brace of the body.
        auto brace = declaration.span.end;
        if (brace.column > 1) --brace.column;
        walk.analyze_body(declaration.function_statements->statements, state, context,
                          source_span{brace, brace}, false);
    }
    std::erase_if(diagnostics, [](const diagnostic& value) { return !is_move_code(value.code); });
    return diagnostics;
}

// Runs the analysis over every function of the program, in each context it
// is bound in: for every value that is not a scalar with `use_after_move`,
// and for those of the `@linear` types of experiment `linear` with `linear`.
auto check_moves(const check_input& input, std::vector<diagnostic>& diagnostics,
                 bool use_after_move, bool linear) -> void {
    if (input.types == nullptr) return;
    const auto& program = input.program;
    const auto linear_values = linear_types{input, linear};
    if (!use_after_move && linear_values.empty()) return;
    const auto names = name_table{program, input.scopes, input.tokens, nullptr};
    const auto entities = typed_entities{program};
    // A generated member may share its source member's body, which is analyzed once.
    auto analyzed = std::set<const function_body*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind != declaration_kind::function) return;
        const auto expression_body = !declaration.function_statements &&
            !declaration.body.empty() && !declaration.is_generated;
        if (!expression_body && (!declaration.function_statements ||
                                 !analyzed.insert(declaration.function_statements.get()).second)) {
            return;
        }
        const auto run = [&](context_id context) {
            const auto inputs = move_inputs{input.scopes, names, program.function_expressions,
                                            *input.types, context, use_after_move,
                                            input.options.experiments.enabled("try-operator"),
                                            linear_values};
            return analyze_function(declaration, inputs);
        };
        const auto entity = entities.entity_of(declaration);
        const auto found = entity ? for_each_instantiation(*input.types, *entity, run)
                                  : run(pattern_context);
        diagnostics.insert(diagnostics.end(), found.begin(), found.end());
    });
}

}  // namespace

}  // namespace cppfrontier::safety_detail

namespace cppfrontier {

auto check_use_after_move(const check_input& input, std::vector<diagnostic>& diagnostics) -> void {
    safety_detail::check_moves(input, diagnostics, input.options.check_use_after_move,
                               input.options.experiments.enabled("linear"));
}

}
