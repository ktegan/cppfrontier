#include "check/comparisons.hpp"
#include "check/dangling.hpp"
#include "check/holder_sites.hpp"
#include "check/language_rules.hpp"
#include "check/program_texts.hpp"
#include "capture_changes.hpp"
#include "chain.hpp"
#include "cpp1_type_renderer.hpp"
#include "flow/definite_init.hpp"
#include "flow/last_use.hpp"
#include "no_return.hpp"

namespace cppfrontier::safety_detail {

namespace {

// Whether a capture copies the object `name` names whole, `that$` or `(that)$`.
auto captures_whole(const parsed_expression& capture, std::string_view name) -> bool {
    const auto& tree = capture.tree();
    const auto* whole = whole_expression(tree);
    return whole != nullptr && is_single_name(*whole) && tree.tokens[whole->first].text == name;
}

}  // namespace

namespace {

// A path's facts for the flow analyses.
struct flow_facts final {
    flow::definite_init::locals init;
};

// The walk keeps no data about the function for these analyses.
struct function_flow_data final {
    // Whether every path must return a value.
    bool returns_value = false;
};

using flow_context = flow::walk_context<flow_facts, function_flow_data>;

// A diagnostic of the flow analysis about a local, keyed by a code and a
// position, which is reported once.
using flow_report = std::tuple<const scope_model::entry*, std::string_view, std::uint32_t, std::uint32_t>;

// The flow analyses of one function body, a client of `flow::forward_analysis`:
// definite initialization (`flow::definite_init`) and the sequencing of `++`,
// `--` and `out` arguments. The moves of `use-after-move` and
// experiment `linear` are a typed check (src/use_after_move.cpp).
class flow_analyses final {
public:
    using facts = flow_facts;
    using function_data = function_flow_data;
    using walk = flow::forward_analysis<flow_analyses>;
    using path = flow::path_state<flow_facts>;

    flow_analyses(initialization_plan& plan, const scope_model& scopes,
                  const std::vector<function_expression>& expressions,
                  const known_callees& callees, bool try_operator)
        : init_{plan, scopes}, scopes_{scopes}, expressions_{expressions}, callees_{callees},
          try_operator_{try_operator} {}

    auto join(const facts& before, const std::vector<const path*>& paths) const -> facts {
        auto init = flow::definite_init::paths{};
        for (const auto* path : paths) init.push_back({&path->facts.init, path->leaves});
        return {flow::definite_init::join(before.init, init)};
    }

    auto declare(facts& facts, const scope_model::entry& entry, int) const -> void {
        init_.declare(facts.init, entry);
    }

    // Analyzes `text`, which `statement` evaluates at `point`, in the order of
    // `flow::evaluation_groups`.
    auto evaluate(walk& walk, const statement& statement, const parsed_expression& text,
                  path& state, const flow_context& context, int, flow::text_kind kind,
                  scope_point point) -> void {
        auto uses = uses_of_locals(text, state.facts, point);
        for (const auto& [entry, local_uses] : uses) {
            report_unsequenced(*entry, local_uses, text, statement.span, context);
        }
        const auto groups = flow::evaluation_groups(text, std::move(uses), try_operator_);
        for (auto index = std::size_t{0}; index < groups.size(); ++index) {
            init_.analyze(statement, text, groups[index], state.facts.init, *context.diagnostics,
                          kind, point);
            if (index + 1 < groups.size()) walk.exit_early(state, statement.span, context);
        }
    }

    // Reports a read in `texts`, the texts of a contract, of a deferred local
    // that is not yet initialized. A contract may not be evaluated, so its `out`
    // arguments do not initialize.
    auto contract(walk&, const statement& statement,
                  const std::vector<const parsed_expression*>& texts, path& state,
                  const flow_context& context) -> void {
        const auto point = scopes_.at(statement);
        // The first read of each local.
        auto reads = std::map<const scope_model::entry*, source_span>{};
        for (const auto* text : texts) {
            const auto uses = uses_of_locals(*text, state.facts, point);
            for (const auto& [entry, local_uses] : uses) {
                report_unsequenced(*entry, local_uses, *text, statement.span, context);
                if (const auto read = flow::definite_init::first_read(local_uses, *text,
                                                                      statement.span)) {
                    reads.try_emplace(entry, *read);
                }
            }
        }
        for (const auto& [entry, at] : reads) {
            flow::definite_init::report_read(state.facts.init, entry, at, true,
                                             *context.diagnostics);
        }
    }

    auto outcomes(const statement& statement, const parsed_expression& condition,
                  const facts& entered, facts& when_true, facts& when_false,
                  const flow_context&) const -> void {
        const auto uses = uses_of_locals(condition, entered, scopes_.at(statement));
        flow::definite_init::initialize_on_outcome(condition, uses, entered.init, when_true.init,
                                                   when_false.init);
    }

    static auto branches(facts& before, const facts& first, const facts& second,
                         source_span span, const flow_context& context) -> void {
        flow::definite_init::check_branches(before.init, first.init, second.init, span,
                                            *context.diagnostics);
    }

    static auto close_scope(const facts& outer, facts& inner, bool leaves,
                            const flow_context& context) -> void {
        flow::definite_init::close_scope(outer.init, inner.init, leaves, *context.diagnostics);
    }

    static auto end_locals(const facts&, facts&, const flow_context&) -> void {}

    static auto end_path(facts& facts) -> void { flow::definite_init::end_path(facts.init); }

    static auto restore(facts& thrown, const facts& before) -> void {
        flow::definite_init::restore(thrown.init, before.init);
    }

    static auto carry(facts& before, const facts& next, const flow_context& context) -> bool {
        flow::definite_init::check_next_iteration(before.init, next.init, *context.diagnostics);
        return false;
    }

    static auto leave_loop(facts&, const facts&) -> void {}

    static auto jump(const facts&, int, const flow_context&) -> void {}

    static auto leaving(facts& facts, source_span at, flow::function_exit exit, const flow_context& context)
        -> void {
        if (exit == flow::function_exit::error) return;
        flow::definite_init::leaving(facts.init, at, exit == flow::function_exit::end, *context.diagnostics);
    }

    static auto left(facts& facts, source_span at, flow::function_exit exit, const scope_model::entry*,
                     const flow_context& context) -> void {
        flow::definite_init::left(facts.init, at, exit == flow::function_exit::end, *context.diagnostics);
    }

    auto stops(const parsed_expression& text, scope_point point) const -> bool {
        return calls_no_return(text.tree(), callees_.types().no_return_functions(),
                               [&](std::string name) { return cpp1_callee(name, point); });
    }

    auto returned_name(const parsed_expression& text, scope_point point) const
        -> const scope_model::entry* {
        const auto* value = whole_expression(text.tree());
        return value != nullptr && is_single_name(*value)
            ? callees_.types().name_at(text.tree(), value->first, point) : nullptr;
    }

    static auto let_else_completes(source_span at, const flow_context& context) -> void {
        context.diagnostics->push_back({"let-else-falls-through", diagnostic_severity::error, at,
            "the 'else' block of a let-else declaration may complete normally; end it in "
            "'return', 'throw', 'break', 'continue', a call of a function that does not return, "
            "such as 'std::abort', or a 'while true' loop that no 'break' leaves"});
    }

    static auto body_completes(source_span at, const flow_context& context) -> void {
        if (context.function == nullptr || !context.function->returns_value) return;
        context.diagnostics->push_back({"missing-return", diagnostic_severity::error, at,
                                        "not every path returns a value"});
    }

    // Reports a read of an `out` parameter or named return value in what the
    // function evaluates on entry: a precondition, checked before the named
    // return values are initialized, and the `x$` captures of a postcondition,
    // taken after.
    auto check_entry_contracts(const ir_declaration& declaration, path& state,
                               const flow_context& context) -> void {
        auto point = scopes_.inside(declaration.symbol);
        const auto none = statement_list{};
        // The named return values a default initializes.
        auto initialized = std::vector<const scope_model::entry*>{};
        for (const auto& statement : declaration.function_statements
                                         ? declaration.function_statements->statements : none) {
            const auto* form = std::get_if<statement::declaration_form>(&statement->form);
            if (form == nullptr || !form->declaration || !form->declaration->is_named_return) break;
            if (const auto* entry = scopes_.declared_by(*statement)) {
                declare(state.facts, *entry, 0);
                if (state.facts.init.at(entry).initialization ==
                    flow::initialization_state::initialized) {
                    flow::definite_init::set_deferred(state.facts.init, entry, true);
                    initialized.push_back(entry);
                }
            }
            point = scopes_.at(*statement);
        }
        auto ordered = std::vector<const function_contract*>{};
        for (const auto& contract : declaration.contracts) {
            if (!contract.is_post) ordered.push_back(&contract);
        }
        const auto preconditions = ordered.size();
        for (const auto& contract : declaration.contracts) {
            if (contract.is_post) ordered.push_back(&contract);
        }
        const auto initialize = [&] {
            for (const auto* entry : initialized) {
                flow::definite_init::set_deferred(state.facts.init, entry, false);
            }
        };
        for (std::size_t index = 0; index < ordered.size(); ++index) {
            if (index == preconditions) initialize();
            const auto& contract = *ordered[index];
            if (contract.is_unevaluated()) continue;
            auto texts = std::vector<const parsed_expression*>{};
            if (contract.is_post) {
                for (const auto& capture : contract.captures) texts.push_back(&capture.expression);
            }
            else {
                texts = {&contract.condition, &contract.message};
                for (const auto& flag : contract.flags) texts.push_back(&flag);
            }
            const auto group = contract.group_expression();
            texts.push_back(&group);
            for (const auto* text : texts) {
                for (const auto& [entry, uses] : uses_of_locals(*text, state.facts, point)) {
                    report_unsequenced(*entry, uses, *text, declaration.span, context);
                    if (const auto read = flow::definite_init::first_read(uses, *text,
                                                                          declaration.span)) {
                        flow::definite_init::report_read(state.facts.init, entry, *read, false,
                                                         *context.diagnostics);
                    }
                }
            }
        }
        if (preconditions == ordered.size()) initialize();
    }

    // An expression body, evaluated once, initializes the `out` parameters it
    // assigns or passes as `out` arguments on every path, and must not read one
    // before.
    auto analyze_expression_body(const ir_declaration& declaration, path& state,
                                 const flow_context& context) -> void {
        const auto point = scopes_.inside(declaration.symbol);
        const auto& text = declaration.body;
        const auto& tokens = text.tree().tokens;
        const auto throws = !tokens.empty() && tokens.front().text == "throw";
        for (const auto& [entry, uses] : uses_of_locals(text, state.facts, point)) {
            report_unsequenced(*entry, uses, text, declaration.span, context);
            flow::definite_init::analyze_expression_body(state.facts.init, entry, uses, text,
                                                         declaration.span, *context.diagnostics);
        }
        // A body that throws needs no `out` parameter initialized.
        if (throws) flow::definite_init::end_path(state.facts.init);
    }

private:
    flow::definite_init init_;
    const scope_model& scopes_;
    const std::vector<function_expression>& expressions_;
    const known_callees& callees_;
    // Experiment `try-operator`, whose `?` may return early.
    bool try_operator_ = false;
    std::set<flow_report> reported_;

    // Whether `entry` has no report `code` at `at` yet, which records it.
    // While a loop is analyzed again, nothing is reported.
    [[nodiscard]] auto first_report(const scope_model::entry& entry, std::string_view code,
                                    source_span at, const flow_context& context) -> bool {
        return context.loop_diagnostics == nullptr &&
            reported_.insert({&entry, code, at.begin.line, at.begin.column}).second;
    }

    // The uses in `text` of the locals of `facts` its mentions name at `point`,
    // in declaration order.
    auto uses_of_locals(const parsed_expression& text, const facts& facts, scope_point point) const
        -> flow::local_uses {
        auto result = flow::local_uses{};
        for_each_mention(text.tree(), scopes_, [&](const mention& value) {
            if (value.compile_time || value.function_name) return;
            const auto* entry = callees_.types().name_at(*value.text, value.token, point);
            auto captured = std::optional<source_span>{};
            if (value.capture != nullptr) {
                if (const auto begin = value.capture->position_of(value.token)) {
                    auto end = *begin;
                    end.column += static_cast<std::uint32_t>(value.name().size());
                    captured = source_span{*begin, end};
                }
            }
            if (entry == nullptr || !facts.init.contains(entry)) return;
            auto& use = result[entry].emplace_back(flow::local_use{value.role, value.path.front()});
            use.path = value.path;
            flow::locate_use(text.tree(), value.path.front(), use);
            if (value.capture == nullptr && value.path.size() >= 3) use.interpolated = &text;
            use.span = captured;
            // A name that refers into a local, a condition
            // binding or a reference, reads that local where it is used.
            for (const auto* from = entry; from->declaring_statement != nullptr;) {
                const auto name = bound_name(*from, scopes_);
                const auto* target = name.empty() ? nullptr
                    : scopes_.lookup(name, scopes_.at(*from->declaring_statement));
                if (target == nullptr || target == from || !facts.init.contains(target)) break;
                auto read = use;
                read.role = mention_role::read;
                result[target].push_back(std::move(read));
                from = target;
            }
        }, &expressions_);
        return result;
    }

    // Reports the local `entry` passed as `out` twice in `text`, or
    // incremented or decremented there unsequenced with another use of it.
    auto report_unsequenced(const scope_model::entry& entry, const std::vector<flow::local_use>& uses,
                            const parsed_expression& text, source_span fallback,
                            const flow_context& context) -> void {
        const auto name = flow::local_name(entry);
        const auto where = [&](const flow::local_use& use) {
            return use.where().value_or(token_span(text, use.token, fallback));
        };
        if (const auto* twice = flow::repeated_out(uses)) {
            const auto at = where(*twice);
            if (first_report(entry, "out-argument-twice", at, context)) {
                context.diagnostics->push_back({"out-argument-twice",
                                                diagnostic_severity::error, at,
                    name + " is passed as 'out' more than once in one expression"});
            }
        }
        const auto [unsequenced, op] = flow::unsequenced_increment(text.tree(), uses);
        if (unsequenced == nullptr) return;
        const auto at = where(*unsequenced);
        if (first_report(entry, "unsequenced-increment", at, context)) {
            context.diagnostics->push_back({"unsequenced-increment", diagnostic_severity::error, at,
                name + " is changed by '" + std::string{op} + "' and used again in one "
                "expression, unsequenced, which is undefined behavior - change it in a statement "
                "of its own"});
        }
    }

    // The name of a called function as Cpp1 code declares it: `name` with a
    // leading namespace alias replaced by the namespace it names, or nothing
    // when it names a declaration of the Cpp2 code.
    auto cpp1_callee(std::string name, scope_point point) const -> std::optional<std::string> {
        const auto* found = scopes_.lookup(name, point);
        if (found != nullptr &&
            scopes_.resolve(*found)->kind != scope_model::entry_kind::using_name) {
            return std::nullopt;
        }
        return scopes_.without_namespace_aliases(std::move(name), point);
    }
};

// types.md: `operator==` returns bool and `operator<=>` an ordering. Every
// comparison function is checked, member or not: `==`, `!=`, `<`, `<=`, `>`
// and `>=` return `bool`, and `<=>` a standard comparison category or a
// deduced type. The declared type is read through the type aliases and
// namespace aliases declared here; a name that Cpp2 code does not declare,
// other than one in `std`, is left to the Cpp1 compiler.
auto comparison_return_error(const ir_declaration& function, const scope_model& scopes)
    -> std::string {
    static constexpr auto boolean = std::array<std::string_view, 6>{
        "operator==", "operator!=", "operator<", "operator<=", "operator>", "operator>="};
    if (function.kind != declaration_kind::function) return {};
    const auto is_boolean =
        std::find(boolean.begin(), boolean.end(), function.name) != boolean.end();
    if (!is_boolean && function.name != "operator<=>") return {};
    const auto form = return_form_of(function);
    const auto message = is_boolean ? function.name + " must return bool"
        : std::string{"operator<=> must return std::strong_ordering, std::weak_ordering, or "
                      "std::partial_ordering"};
    if (is_boolean ? form != return_form::declared
                   : form != return_form::declared && form != return_form::declared_forwarding &&
                         form != return_form::implicit_void) {
        return is_boolean ? message : std::string{};
    }
    if (form != return_form::declared) return message;
    auto type = function.type;
    auto point = scopes.inside(function.symbol);
    // The aliases followed: one that leads back to itself is checked by its spelling.
    auto followed = chain<const scope_model::entry*>{};
    while (type.kind == type_kind::name && !type.components.empty()) {
        auto name = std::string{type.is_global ? "::" : ""};
        auto has_arguments = false;
        for (const auto& component : type.components) {
            if (&component != &type.components.front()) name += "::";
            name += component.identifier;
            has_arguments = has_arguments || component.has_arguments;
        }
        const auto* found = scopes.lookup(name, point);
        if (found != nullptr) found = scopes.resolve(*found);
        if (found != nullptr && found->kind == scope_model::entry_kind::type &&
            !found->alias.empty()) {
            // An alias template's arguments are not substituted.
            if (has_arguments) return {};
            if (!followed.add(found)) break;
            point = found->point();
            type = parse_type(found->alias);
            continue;
        }
        if (found != nullptr && found->kind != scope_model::entry_kind::using_name) break;
        name = scopes.without_namespace_aliases(
            found != nullptr ? found->target : std::move(name),
            found != nullptr ? found->point() : point);
        if (name.starts_with("::")) name.erase(0, 2);
        const auto in_std = name.starts_with("std::");
        if (in_std) name.erase(0, 5);
        if (!is_boolean && !has_arguments &&
            (name == "strong_ordering" || name == "weak_ordering" ||
             name == "partial_ordering")) {
            return {};
        }
        return in_std ? message : std::string{};
    }
    // The Cpp1 spelling, which does not depend on the source's spacing.
    if (is_boolean && render_cpp1_type(type, nullptr) == "bool") return {};
    return message;
}

// Whether `type`, written at `point`, is visibly not `void`: a fundamental
// type other than `void`, a pointer, or a type this translation unit
// declares, named plainly or qualified, also through its aliases not in `followed`.
auto visibly_not_void(const type_id& type, const scope_model& scopes, scope_point point,
                      chain<const scope_model::entry*>& followed) -> bool {
    switch (type.kind) {
    case type_kind::fundamental: return type.text != "void";
    case type_kind::pointer: return true;
    case type_kind::constant:
        return !type.children.empty() && visibly_not_void(type.children.front(), scopes, point, followed);
    case type_kind::name: break;
    default: return false;
    }
    if (type.is_dependent || type.components.empty()) return false;
    auto name = std::string{type.is_global ? "::" : ""};
    for (auto index = std::size_t{0}; index < type.components.size(); ++index) {
        if (index + 1 < type.components.size() && type.components[index].has_arguments) return false;
        if (index != 0) name += "::";
        name += type.components[index].identifier;
    }
    const auto* entry = scopes.lookup(name, point);
    if (entry != nullptr) entry = scopes.resolve(*entry);
    if (entry == nullptr || entry->kind != scope_model::entry_kind::type) return false;
    return entry->alias.empty() ||
        (followed.add(entry) && visibly_not_void(parse_type(entry->alias), scopes, entry->point(), followed));
}

auto visibly_not_void(const type_id& type, const scope_model& scopes, scope_point point) -> bool {
    auto followed = chain<const scope_model::entry*>{};
    return visibly_not_void(type, scopes, point, followed);
}

// Whether every path through a function's block body must return a value:
// its result type is written, not deduced, and the body returns a value
// somewhere, or that type is visibly not `void`. `main` returns 0, and named
// return values are returned at the end.
auto returns_value(const ir_declaration& declaration, const scope_model& scopes) -> bool {
    const auto form = return_form_of(declaration);
    if (declaration.is_entry_point || declaration.is_generated ||
        !declaration.named_returns.empty() || !declaration.function_statements ||
        (form != return_form::declared && form != return_form::declared_forwarding)) {
        return false;
    }
    if (form == return_form::declared_forwarding ||
        visibly_not_void(declaration.type, scopes, scopes.inside(declaration.symbol))) {
        return true;
    }
    auto found = false;
    ir_detail::visit_statements(declaration.function_statements->statements,
        [&](const statement& value) {
            found = found || (value.kind == statement_kind::return_statement &&
                              !value.as<statement::expression_form>().text.empty());
        });
    return found;
}

// Warns where a member `p.m` of a `move` parameter `p` (including `that`) is
// copied because it is not the last use of `p`: when `p.m` is a whole
// initializer, `=` source or returned value in a user-written function (a call
// argument is not reported, since the callee may not copy), outside a loop
// and a compile-time context, and `m` is not known to have a fundamental, pointer or lvalue reference type
// nor read by a later generated initializer.
class member_copy_checker final {
public:
    member_copy_checker(const scope_model& scopes, const initialization_plan& plan,
                        std::vector<diagnostic>& diagnostics)
        : scopes_{scopes}, plan_{plan}, diagnostics_{diagnostics} {}

    auto check(const ir_declaration& function) -> void {
        if (function.kind != declaration_kind::function || function.is_generated ||
            !function.function_statements) {
            return;
        }
        const auto inside = scopes_.inside(function.symbol);
        for (const auto& parameter : function.parameters) {
            if (parameter.passing != passing_style::move || is_this_parameter(parameter)) continue;
            parameter_ = &parameter;
            that_uses_ = parameter.name == "that" ? plan_.that_last_uses_in(function.symbol)
                                                  : nullptr;
            auto* type = parameter.name == "that" ? scopes_.enclosing_type(inside)
                : parameter.type.is_wildcard() ? nullptr
                : scopes_.lookup(parameter.type.text, inside);
            if (type != nullptr) type = scopes_.resolve(*type);
            type_ = type != nullptr && type->kind == scope_model::entry_kind::type ? type
                                                                                   : nullptr;
            // Moving a member in a leading `member = value;` statement that a later
            // generated initializer copies would leave that copy reading a
            // moved-from value.
            generated_reads_ = {};
            sourced_initializers_.clear();
            if (parameter.name == "that") {
                auto list = std::size_t{0};
                for (const auto* initializers :
                     {&function.member_initializers, &function.that_assignments}) {
                    for (auto position = std::size_t{0}; position < initializers->size();
                         ++position) {
                        const auto& initializer = (*initializers)[position];
                        if (initializer.source) {
                            sourced_initializers_[*initializer.source].emplace_back(list,
                                                                                   position);
                        }
                        else if (!initializer.is_base) {
                            generated_reads_[list][initializer.value] = position;
                        }
                    }
                    ++list;
                }
            }
            check(function.function_statements->statements);
        }
    }

private:
    const scope_model& scopes_;
    const initialization_plan& plan_;
    std::vector<diagnostic>& diagnostics_;
    const parameter* parameter_ = nullptr;
    const last_use_map* that_uses_ = nullptr;
    const scope_model::entry* type_ = nullptr;
    // The last position of each value that a generated initializer reads in
    // the member initializers and in the `that` assignments, and the list and
    // position of each initializer that a leading statement replaces.
    std::array<std::map<std::string, std::size_t, std::less<>>, 2> generated_reads_;
    std::unordered_map<statement_id, std::vector<std::pair<std::size_t, std::size_t>>>
        sourced_initializers_;

    // Whether a generated initializer after one that the statement `id`
    // replaces reads `value`.
    [[nodiscard]] auto read_later(statement_id id, const std::string& value) const -> bool {
        const auto found = sourced_initializers_.find(id);
        return found != sourced_initializers_.end() &&
            std::any_of(found->second.begin(), found->second.end(), [&](const auto& at) {
                const auto last = generated_reads_[at.first].find(value);
                return last != generated_reads_[at.first].end() && last->second > at.second;
            });
    }

    // Moving a read in a loop would leave the member moved-from on the next iteration.
    auto check(const statement_list& statements) -> void {
        for (const auto& value : statements) {
            if (value->kind == statement_kind::while_statement ||
                value->kind == statement_kind::do_statement ||
                value->kind == statement_kind::for_statement) {
                continue;
            }
            check(*value);
            for_each_nested_list(*value, [&](const auto& nested) { check(nested); });
        }
    }

    auto check(const statement& value) -> void {
        switch (value.kind) {
        case statement_kind::expression:
        case statement_kind::discard_statement:
            check_text(value, statement_key(value),
                       value.as<statement::expression_form>().text.tree(), false);
            break;
        case statement_kind::return_statement:
            check_text(value, statement_key(value),
                       value.as<statement::expression_form>().text.tree(), true);
            break;
        case statement_kind::declaration_statement: {
            const auto& form = value.as<statement::declaration_form>();
            if (form.declaration && form.declaration->kind == declaration_kind::object &&
                !form.declaration->is_alias && !form.declaration->initializer.empty()) {
                const auto& initializer = form.declaration->initializer;
                check_text(value, statement_key(value, text_key::part::initializer),
                           initializer.tree(), true);
            }
            break;
        }
        case statement_kind::destructuring_statement:
            check_text(value, statement_key(value, text_key::part::initializer),
                       value.as<statement::destructuring_form>().initializer.tree(), true);
            break;
        case statement_kind::block:
        case statement_kind::try_statement:
        case statement_kind::if_statement:
        case statement_kind::while_statement:
        case statement_kind::do_statement:
        case statement_kind::for_statement:
        case statement_kind::break_statement:
        case statement_kind::continue_statement:
        case statement_kind::using_declaration:
        case statement_kind::contract_statement:
        case statement_kind::defer_statement:
        case statement_kind::unsafe_block:
            break;
        }
    }

    auto check_text(const statement& value, const text_key& key, const expression_text& parsed,
                    bool whole_value) -> void {
        const auto* uses = plan_.last_uses_in(key);
        if (that_uses_ != nullptr) {
            if (const auto found = that_uses_->find(key); found != that_uses_->end()) {
                uses = &found->second;
            }
        }
        const auto& tokens = parsed.tokens;
        const auto visit = [&](const auto& self, const expression& node, bool whole,
                               bool compile_time) -> void {
            if (whole && node.kind == expression_kind::member &&
                is_single_name(node.children[0]) && is_single_name(node.children[1]) &&
                tokens[node.first].text == parameter_->name && !compile_time) {
                const auto& member = tokens[node.children[1].first].text;
                const auto last = uses != nullptr && std::any_of(uses->begin(), uses->end(),
                    [&](const last_use& use) {
                        return use.path.size() == 1 && use.path.front() == node.first &&
                            use.name == parameter_->name;
                    });
                if (!last && !copies_cheaply(member) &&
                    !read_later(value.id, "that." + cpp1_identifier(member))) {
                    report(value, parameter_->name + "." + member);
                }
                return;
            }
            for (auto child = std::size_t{0}; child < node.children.size(); ++child) {
                self(self, node.children[child],
                     node.kind == expression_kind::assignment && child == 1 &&
                         tokens[node.op].text == "=",
                     compile_time || compile_time_child(parsed, node, child));
            }
        };
        if (const auto* whole = whole_value ? whole_expression(parsed) : nullptr) {
            visit(visit, *whole, true, false);
        }
        else {
            for (const auto& child : parsed.root.children) visit(visit, child, false, false);
        }
    }

    // Whether the member `name` of the parameter's type has a fundamental, pointer
    // or lvalue reference type, also through an alias such as `std::size_t`,
    // which a move copies.
    [[nodiscard]] auto copies_cheaply(std::string_view name) const -> bool {
        const auto* member = type_ != nullptr ? scopes_.member(*type_, name) : nullptr;
        if (member == nullptr || member->kind != scope_model::entry_kind::object) return false;
        const auto type = unaliased(member->type, scopes_, member->point());
        const auto& core = type.core();
        return core.kind == type_kind::fundamental || pointer_depth(type) > 0 ||
            (core.kind == type_kind::name && is_standard_integer_alias(core.text)) ||
            (type.kind == type_kind::reference && !type.is_rvalue);
    }

    auto report(const statement& value, const std::string& member) -> void {
        const auto& name = parameter_->name;
        auto message = "'" + member + "' is copied, not moved: only the last use of '" + name +
            "' moves; write '(move " + member + ")' to move it";
        const auto duplicate = std::any_of(diagnostics_.begin(), diagnostics_.end(),
            [&](const diagnostic& issue) {
                return issue.span.begin.line == value.span.begin.line &&
                    issue.span.begin.column == value.span.begin.column &&
                    issue.message == message;
            });
        if (!duplicate) {
            diagnostics_.push_back({"member-copied-not-moved", diagnostic_severity::warning,
                                    value.span, std::move(message)});
        }
    }
};

// The call or typed value `:T = v` that the name at `token` of `tree` is a
// whole argument `move x` of, with that argument's index as
// `mention::argument`; null when there is none.
auto moved_argument_of(const expression_text& tree, std::size_t token)
    -> std::pair<const expression*, std::size_t> {
    const auto moves = [&](const expression& argument) {
        const auto& value = ungrouped(tree.tokens, argument);
        if (value.kind != expression_kind::argument || tree.tokens[value.op].text != "move") {
            return false;
        }
        const auto& name = ungrouped(tree.tokens, value.children.front());
        return is_single_name(name) && name.first == token;
    };
    const auto find = [&](const auto& self, const expression& node)
        -> std::pair<const expression*, std::size_t> {
        if (token < node.first || token >= node.last) return {};
        for (auto index = std::size_t{1};
             node.kind == expression_kind::call && index < node.children.size(); ++index) {
            if (moves(node.children[index])) return {&node, index};
        }
        if (node.kind == expression_kind::typed_value && moves(node.children[1])) {
            return {&node, 1};
        }
        for (const auto& child : node.children) {
            if (const auto found = self(self, child); found.first != nullptr) return found;
        }
        return {};
    };
    return find(find, tree.root);
}

// Reports where a copy or move constructor constructs an object of its own
// type from `that` whole, which calls that constructor again and recurses
// until the stack overflows: a local or statement parameter `copy`
// initialized from it, `x := that` or `x: T = (that)`, a capture `that$`, a
// constructor call `T(that)` or `:T = that`, or an argument, also `move that`,
// that each candidate takes `copy` as the type or a type the call deduces, `_`
// or a template parameter `U` of the function. A copy constructor
// copies `that`, and its object `this`, so; a move constructor moves `that`
// where it is moved, `move that` or its last use, and elsewhere copies it with
// the copy constructor. A function expression in the constructor constructs
// so through its captures. The functions generated from a constructor share
// its body, checked once.
auto check_recursive_construction(const ir_program& program, const scope_model& scopes,
                                  const known_callees& callees, const initialization_plan& plan,
                                  std::vector<diagnostic>& diagnostics) -> void {
    struct constructor final {
        const ir_declaration* function = nullptr;
        const scope_model::entry* type = nullptr;
        const scope_model::entry* that = nullptr;
        const scope_model::entry* self = nullptr;
        bool moves = false;
    };
    // Each constructor from `that`, by its `that`.
    auto constructors = std::unordered_map<const scope_model::entry*, constructor>{};
    auto lambdas = std::unordered_map<std::string_view, symbol_id>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& function) {
        if (is_function_expression_name(function.name)) {
            lambdas.emplace(function.name, function.symbol);
        }
        const auto* that = that_parameter(function);
        if (function.is_generated || !has_receiver(function, passing_style::out) ||
            that == nullptr ||
            (that->passing != passing_style::in && that->passing != passing_style::move)) {
            return;
        }
        const auto* type = scopes.enclosing_type(scopes.inside(function.symbol));
        if (const auto* entry = scopes.declared_as(*that); entry != nullptr && type != nullptr) {
            constructors.emplace(entry, constructor{&function, type, entry,
                scopes.declared_as(function.parameters.front()),
                that->passing == passing_style::move});
        }
    });
    if (constructors.empty()) return;
    // The text of each capture, which holds its last uses.
    auto capture_keys = std::unordered_map<const parsed_expression*, text_key>{};
    for (const auto& expression : program.function_expressions) {
        const auto symbol = lambdas.find(expression.name);
        for (auto index = std::size_t{0};
             symbol != lambdas.end() && index < expression.captures.size(); ++index) {
            capture_keys.emplace(&expression.captures[index].expression,
                text_key{symbol->second, text_key::part::capture,
                         static_cast<std::uint32_t>(index)});
        }
    }
    const auto capture_message = [](std::string_view name, bool moves) {
        return "capturing '" + std::string{name} + "' " + (moves ? "moves" : "copies") +
            " it with this " + (moves ? "move" : "copy") + " constructor, which recurses; "
            "capture its members instead, as '" + std::string{name} + ".member$'";
    };
    const auto& types = callees.types();
    auto reported = std::set<std::pair<std::uint32_t, std::uint32_t>>{};
    // Checks `text`, keyed `key`, evaluated at `point`; it initializes an
    // object of type `declared` when that is not null.
    const auto check = [&](const constructor& from, const parsed_expression& text,
                           const text_key& key, scope_point point, source_span span,
                           const type_id* declared) {
        if (text.empty()) return;
        const auto& tree = text.tree();
        const auto of_type = [&](const type_id& type, scope_point at) {
            return type.is_wildcard() || types.declared_type({type, at}) == from.type;
        };
        // The value an object is initialized from: `x`, `(x)` or `move x`.
        const auto* initial = declared != nullptr ? whole_expression(tree) : nullptr;
        if (initial != nullptr && initial->kind == expression_kind::argument &&
            tree.tokens[initial->op].text == "move") {
            initial = &ungrouped(tree.tokens, initial->children.front());
        }
        const auto* uses = plan.that_last_uses_in(from.function->symbol);
        for_each_mention(tree, scopes, [&](const mention& value) {
            const auto* named = value.compile_time || value.function_name ? nullptr
                : types.name_at(*value.text, value.token, point);
            if (named == nullptr || (named != from.that && (from.moves || named != from.self))) {
                return;
            }
            const auto& name = value.name();
            const auto captured = value.capture != nullptr;
            auto constructs = captured ? captures_whole(*value.capture, name)
                : initial != nullptr && value.text == &tree && is_single_name(*initial) &&
                    initial->first == value.token && of_type(*declared, point);
            // The call `value` is a whole argument of, also as `move that`.
            const auto [call, argument] = value.call != nullptr || captured
                ? std::pair{value.call, value.argument}
                : moved_argument_of(*value.text, value.token);
            if (!constructs && call != nullptr && value.callee_of == nullptr && !value.spread) {
                const auto candidates = types.callees(*value.text, *call, point);
                // A template parameter `U` of a callee is deduced unless the
                // callee names template arguments, `f<T>()`.
                const auto* callee = call->kind == expression_kind::call ? &call->children[0]
                                                                         : nullptr;
                if (callee != nullptr && callee->kind == expression_kind::member) {
                    callee = &callee->children[1];
                }
                auto deduces = callee != nullptr;
                for (auto index = deduces ? callee->first : 0; deduces && index < callee->last;
                     ++index) {
                    deduces = value.text->tokens[index].text != "<";
                }
                const auto deduced = [&](const type_id& type, const scope_model::entry& parameter) {
                    if (!deduces || type.kind != type_kind::name || type.is_global ||
                        type.components.size() != 1 || type.components.front().has_arguments) {
                        return false;
                    }
                    const auto* found =
                        scopes.lookup(type.components.front().identifier, parameter.point());
                    return found != nullptr && found->scope == parameter.scope &&
                        found->kind == scope_model::entry_kind::template_parameter;
                };
                // `v = that` assigns `v`.
                constructs = (candidates.constructs && candidates.constructed == from.type &&
                              call->kind != expression_kind::assignment) ||
                    (!candidates.unseen_function && !candidates.cpp1_named &&
                     candidates.all_bind(argument, [&](const parameter& found) {
                         const auto* entry = scopes.declared_as(found);
                         return found.passing == passing_style::copy && entry != nullptr &&
                             (of_type(found.type, entry->point()) || deduced(found.type, *entry));
                     }));
            }
            if (!constructs) return;
            if (from.moves && value.role != mention_role::moved) {
                // A capture's last uses are those of its own text.
                const auto capture = captured ? capture_keys.find(value.capture)
                                              : capture_keys.end();
                if (captured && capture == capture_keys.end()) return;
                const auto text_uses = uses != nullptr
                    ? uses->find(captured ? capture->second : key) : last_use_map::const_iterator{};
                const auto path = captured ? std::vector<std::size_t>{value.token} : value.path;
                if (uses == nullptr || text_uses == uses->end() ||
                    std::ranges::none_of(text_uses->second, [&](const last_use& use) {
                        return use.name == name && use.path == path;
                    })) {
                    return;
                }
            }
            const auto at = mention_span(text, value, span);
            if (!reported.insert({at.begin.line, at.begin.column}).second) return;
            const auto* kind = from.moves ? "move" : "copy";
            diagnostics.push_back({"recursive-construction", diagnostic_severity::error, at,
                captured ? capture_message(name, from.moves)
                    : std::string{from.moves ? "moving" : "copying"} + " '" + name +
                        "' here calls this " + kind + " constructor, which recurses - use its "
                        "members instead, as '" + name + ".member'"});
        }, &program.function_expressions);
    };
    const auto check_statement = [&](const constructor& from, const statement& value) {
        const auto point = scopes.at(value);
        const auto key = [&](text_key::part which, std::size_t index = 0) {
            return statement_key(value, which, index);
        };
        switch (value.kind) {
        case statement_kind::declaration_statement: {
            const auto& form = value.as<statement::declaration_form>();
            if (form.declaration && form.declaration->kind == declaration_kind::object &&
                !form.declaration->is_alias) {
                check(from, form.declaration->initializer, key(text_key::part::initializer),
                      point, value.span, &form.declaration->type);
            }
            break;
        }
        case statement_kind::destructuring_statement:
            check(from, value.as<statement::destructuring_form>().initializer,
                  key(text_key::part::initializer), point, value.span, nullptr);
            break;
        case statement_kind::expression:
        case statement_kind::discard_statement:
        case statement_kind::return_statement:
            check(from, value.as<statement::expression_form>().text, key(text_key::part::text),
                  point, value.span, nullptr);
            break;
        case statement_kind::block:
        case statement_kind::unsafe_block: {
            const auto& form = value.as<statement::block_form>();
            for (auto index = std::size_t{0}; index < form.parameters.size(); ++index) {
                const auto& parameter = form.parameters[index];
                check(from, parameter.initializer, key(text_key::part::parameter, index),
                      scopes.at(parameter), value.span,
                      parameter.value.passing == passing_style::copy ? &parameter.value.type
                                                                     : nullptr);
            }
            break;
        }
        case statement_kind::if_statement:
            check(from, value.as<statement::if_form>().condition, key(text_key::part::condition),
                  point, value.span, nullptr);
            break;
        case statement_kind::while_statement:
        case statement_kind::do_statement:
        case statement_kind::for_statement: {
            const auto& form = value.as<statement::loop_form>();
            check(from, form.condition, key(text_key::part::condition), point, value.span,
                  nullptr);
            check(from, form.next, key(text_key::part::next), point, value.span, nullptr);
            break;
        }
        default:
            break;
        }
    };
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& function) {
        if (function.kind != declaration_kind::function || function.is_generated) return;
        // A function expression's `that` is that of the constructor it is in.
        const auto* that = scopes.lookup("that", scopes.inside(function.symbol));
        const auto found = constructors.find(that);
        if (that == nullptr || found == constructors.end()) return;
        const auto& from = found->second;
        // A postcondition's capture is taken on entry, a copy.
        for (const auto& contract : function.contracts) {
            for (const auto& capture : contract.captures) {
                const auto at = token_span(capture.expression, 0, function.span);
                for (const auto* name : {"that", "this"}) {
                    if (!from.moves && captures_whole(capture.expression, name) &&
                        reported.insert({at.begin.line, at.begin.column}).second) {
                        diagnostics.push_back({"recursive-construction",
                            diagnostic_severity::error, at, capture_message(name, false)});
                    }
                }
            }
        }
        if (function.function_statements) {
            ir_detail::visit_statements(function.function_statements->statements,
                [&](const statement& value) { check_statement(from, value); });
        }
    });
}

// What the rules on a program read.
struct rule_input final {
    const ir_program& program;
    const scope_model& scopes;
    const known_types& types;
    const known_callees& callees;
    const name_table* names;
};

using rule = void (*)(const rule_input&, std::vector<diagnostic>&);

// The rules that write nothing to the plan. `check_temporary_lifetimes` reads
// the diagnostics of the rules on what functions return.
constexpr rule independent_rules[] = {
    [](const rule_input& in, auto& out) { check_own_initializers(in.program, in.scopes, out); },
    [](const rule_input& in, auto& out) { check_capture_scopes(in.program, in.scopes, in.types, out); },
    [](const rule_input& in, auto& out) {
        if (in.names != nullptr) check_uncaptured_names(in.program, in.scopes, *in.names, out);
    },
    [](const rule_input& in, auto& out) { check_constant_captures(in.program, out); },
    [](const rule_input& in, auto& out) { check_template_signature_lambdas(in.program, in.scopes, out); },
    [](const rule_input& in, auto& out) { check_deferred_references(in.program, in.scopes, out); },
    [](const rule_input& in, auto& out) { check_deduced_lists(in.program, out); },
    [](const rule_input& in, auto& out) { check_member_reads(in.program, in.scopes, out); },
    [](const rule_input& in, auto& out) { check_implicitly_set_members(in.program, in.scopes, out); },
    [](const rule_input& in, auto& out) { check_namespace_object_reads(in.program, in.scopes, out); },
    [](const rule_input& in, auto& out) { check_namespace_names(in.program, in.scopes, out); },
    [](const rule_input& in, auto& out) { check_comparisons(in.program, in.scopes, out); },
    [](const rule_input& in, auto& out) { check_marked_arguments(in.program, in.types, out); },
    [](const rule_input& in, auto& out) { check_unmarked_out_arguments(in.program, in.types, out); },
    [](const rule_input& in, auto& out) { check_pattern_name_writes(in.program, in.scopes, out); },
    [](const rule_input& in, auto& out) { check_temporary_lifetimes(in.program, in.types, out); },
};

auto has_expression_body(const ir_declaration& declaration) -> bool {
    return declaration.kind == declaration_kind::function && !declaration.function_statements &&
        !declaration.body.empty() && !declaration.is_generated;
}

// How a function returns what its body does.
struct forwarding final {
    // As a reference, which must not refer into the function.
    bool reference = false;
    // As `-> forward _`, which returns a value where a reference would.
    bool forwards = false;
};

auto forwarding_of(const ir_declaration& declaration) -> forwarding {
    if (declaration.is_generated) return {};
    if (declaration.deduction == return_deduction::by_forwarding_ref ||
        declaration.deduction == return_deduction::by_forwarding_typed) {
        return {true, true};
    }
    // An expression body returns `-> forward _` by default (functions.md).
    return {false, declaration.deduction == return_deduction::by_forwarding ||
                       (has_expression_body(declaration) &&
                        return_form_of(declaration) == return_form::implicit_deduced)};
}

// The rules on what the expression body of `declaration` returns.
auto check_expression_body(const ir_declaration& declaration, const rule_input& in,
                           initialization_plan& plan, std::vector<diagnostic>& diagnostics) -> void {
    const auto body = expression_body_text(declaration.body);
    // A discard `_ = value` returns nothing.
    if (body.source() != declaration.body.source()) return;
    const auto report = [&](std::string_view code, std::string_view message) {
        diagnostics.push_back({std::string{code}, diagnostic_severity::error,
                               token_span(declaration.body, 0, declaration.span), std::string{message}});
    };
    const auto [reference, forwards] = forwarding_of(declaration);
    const auto list = is_returned_list(declaration.body);
    if (list && !reference && deduces_result_type(declaration)) {
        report("deduced-return-list", deduced_list_message);
    }
    if (list && reference) report("forward-return-reference", forward_temporary_message);
    else if (forwards && returns_into_function(declaration.body, declaration, in.program, in.scopes, {},
                                               reference, {{}, {}, &in.types})) {
        if (reference) report("forward-return-reference", forward_return_message);
        else plan.value_returns.insert({declaration.symbol, text_key::part::body});
    }
    if (const auto message = owned_return_message(declaration.body, declaration, in.scopes, {},
                                                  {{}, {}, &in.types});
        !message.empty()) {
        report("owned-address-return", message);
    }
    const auto* whole = whole_expression(body.tree());
    if (whole != nullptr &&
        captures_into_function(body.tree(), *whole, declaration, in.program.function_expressions,
                               in.scopes, {}, {{}, {}, &in.types})) {
        report("dangling-capture", dangling_capture_message);
    }
}

// The rules on what the statements of `declaration` return.
auto check_statement_body(const ir_declaration& declaration, const rule_input& in,
                          initialization_plan& plan, std::vector<diagnostic>& diagnostics) -> void {
    const auto& statements = declaration.function_statements->statements;
    const auto referents = referents_of(declaration, in.scopes, in.types);
    if (const auto [reference, forwards] = forwarding_of(declaration); forwards) {
        // `-> forward _` returns a value where the initializer of an
        // assigned local refers into the function, which is always valid.
        auto followed = referents;
        if (!reference) followed.assigned.clear();
        check_forward_returns(statements, declaration, in.program, in.scopes, followed, reference, plan,
                              diagnostics);
    }
    check_returns(statements, declaration, in.scopes, referents, diagnostics);
    check_escaping_captures(statements, declaration, in.program, in.scopes, referents, diagnostics);
}

// The analyses that follow the paths through the body of `declaration`.
auto analyze_flow(const ir_declaration& declaration, const rule_input& in, bool try_operator,
                  initialization_plan& plan, std::vector<diagnostic>& diagnostics) -> void {
    auto analyses = flow_analyses{plan, in.scopes, in.program.function_expressions, in.callees,
                                  try_operator};
    auto walk = flow_analyses::walk{analyses, in.scopes, flow::early_exit_of(declaration)};
    const auto data = function_flow_data{returns_value(declaration, in.scopes)};
    auto context = flow_context{&diagnostics};
    context.function = &data;
    auto state = flow_analyses::path{};
    for (const auto& parameter : declaration.parameters) {
        // The body initializes an `out` parameter, which `_` cannot name.
        if (parameter.passing == passing_style::out && parameter.name == "_") {
            diagnostics.push_back({"unnamed-out-parameter", diagnostic_severity::error,
                parameter.name_span, "an 'out' parameter must be named, since the "
                "function must initialize it"});
        }
        const auto* entry = in.scopes.declared_as(parameter);
        if (entry != nullptr && !is_this_parameter(parameter) && parameter.name != "_") {
            analyses.declare(state.facts, *entry, 0);
        }
    }
    if (const auto* expression = find_function_expression(in.program.function_expressions,
                                                          declaration.name)) {
        for (const auto& capture : expression->captures) {
            if (const auto* entry = in.scopes.declared_as(capture)) {
                analyses.declare(state.facts, *entry, 0);
            }
        }
    }
    analyses.check_entry_contracts(declaration, state, context);
    if (!declaration.function_statements) analyses.analyze_expression_body(declaration, state, context);
    else {
        // The closing brace of the body.
        auto brace = declaration.span.end;
        if (brace.column > 1) --brace.column;
        walk.analyze_body(declaration.function_statements->statements, state, context,
                          source_span{brace, brace});
    }
    flow::definite_init::report_uninitialized(state.facts.init, !state.leaves, diagnostics);
}

}  // namespace

}  // namespace cppfrontier::safety_detail

namespace cppfrontier {

using namespace safety_detail;

auto initialization_plan::constructions_in(statement_id value) const
    -> const std::vector<construction>* {
    const auto found = constructions.find(value);
    return found == constructions.end() ? nullptr : &found->second;
}

auto initialization_plan::last_uses_in(const text_key& text) const
    -> const std::vector<last_use>* {
    const auto found = last_uses.find(text);
    return found == last_uses.end() ? nullptr : &found->second;
}

auto initialization_plan::that_last_uses_in(symbol_id function) const -> const last_use_map* {
    const auto found = that_last_uses.find(function);
    return found == that_last_uses.end() ? nullptr : &found->second;
}

auto analyze_safety(const ir_program& program, const experiment_set& experiments) -> safety_result {
    return analyze_safety(program, scope_model{program}, experiments);
}

auto analyze_safety(const ir_program& program, const scope_model& scopes, const experiment_set& experiments,
                    const name_table* names, const decisions* decided) -> safety_result {
    auto output = safety_result{};
    auto& diagnostics = output.diagnostics;
    const auto types = known_types{program, scopes, names};
    const auto callees = known_callees{types};
    find_last_uses_with_holders(program, scopes, callees, decided == nullptr,
                                output.plan, diagnostics);
    auto lambdas = unchanged_capture_lambdas(program, types, decided);
    output.plan.unchanged_captures = std::move(lambdas.unchanged);
    output.plan.assumed_const = std::move(lambdas.assumed_const);
    const auto input = rule_input{program, scopes, types, callees, names};
    // A generated member may share its source member's body, which is analyzed once.
    auto analyzed = std::set<const function_body*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (auto message = comparison_return_error(declaration, scopes); !message.empty()) {
            diagnostics.push_back({"comparison-return-type", diagnostic_severity::error,
                                   declaration.span, std::move(message)});
        }
        if (declaration.kind == declaration_kind::object &&
            declaration.scope == declaration_scope::namespace_scope &&
            declaration.alias.empty() && declaration.body.empty()) {
            diagnostics.push_back({
                "uninitialized-namespace-object", diagnostic_severity::error,
                declaration.span, "namespace-scope object must have an initializer"});
        }
        if (has_expression_body(declaration)) {
            check_expression_body(declaration, input, output.plan, diagnostics);
        }
        else {
            if (!declaration.function_statements) return;
            if (!declaration.is_generated && !forwarding_of(declaration).reference &&
                deduces_result_type(declaration)) {
                check_deduced_list_returns(declaration.function_statements->statements, diagnostics);
            }
            if (!analyzed.insert(declaration.function_statements.get()).second) return;
            check_statement_body(declaration, input, output.plan, diagnostics);
        }
        analyze_flow(declaration, input, experiments.enabled("try-operator"), output.plan, diagnostics);
    });
    for (const auto check : independent_rules) check(input, diagnostics);
    // An uninitialized object that an unmarked `out` argument names is
    // reported as that, not also as read before its initialization.
    std::erase_if(diagnostics, [&](const diagnostic& read) {
        return read.code == "use-before-initialization" &&
            std::ranges::any_of(diagnostics, [&](const diagnostic& other) {
                return other.code == "unmarked-out-argument" && other.span.begin == read.span.begin;
            });
    });
    check_recursive_construction(program, scopes, callees, output.plan, diagnostics);
    auto copies = member_copy_checker{scopes, output.plan, diagnostics};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        copies.check(declaration);
    });
    return output;
}

}  // namespace cppfrontier
