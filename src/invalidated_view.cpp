#include "check/typed_detail.hpp"
#include "check/typed_entities.hpp"
#include "facts.hpp"

// The experiment `invalidated-view`: a flow analysis of each function body,
// in each instantiation, that follows what each borrow, a value that refers
// into another object's storage, depends on, and reports a use of one after
// a non-const use of the object whose data it refers into, or the end of
// that object's scope, and a change to the range of an enclosing for loop.

namespace cppfrontier::safety_detail {

namespace {

using typed_detail::candidates;
using typed_detail::library;
using typed_detail::operands;
using typed_detail::primary;
using typed_detail::spelled;
using typed_detail::token_at;

// The object that `this` names, as a loan's root.
const auto this_object = scope_entry{};

// What a borrow depends on: the object `root` names, itself at `level` 0,
// or what it owns `level` owners deep, as an element of a container. `path`
// is the member path at each level, a `/` for each owner: `a.b/c` is the
// member `c` of what the member `a.b` owns. At the deepest level, the loan
// is of all that its path owns. `position`: a position in what it owns, as an
// iterator, rather than an element's address. In a summarized function, a
// loan of a parameter's `referent` is of what the argument's value refers
// into rather than of the argument.
struct loan final {
    const scope_entry* root = nullptr;
    std::string path;
    std::uint8_t level = 0;
    bool position = false;
    bool referent = false;

    auto operator<=>(const loan&) const = default;
};
using loans = std::vector<loan>;

constexpr auto deepest = std::uint8_t{3};

auto add(loans& to, const loans& from) -> void {
    for (const auto& value : from) {
        if (std::ranges::find(to, value) == to.end()) to.push_back(value);
    }
}

// What a value refers into: `in`, the objects that a glvalue is or is in,
// and `to`, those that its value, a borrow, refers into.
struct referents final {
    loans in;
    loans to;
};

// `values` one owner deeper: what the objects they are own.
auto owned(const loans& values, bool position) -> loans {
    auto result = loans{};
    for (auto value : values) {
        if (value.level < deepest) {
            ++value.level;
            value.path += '/';
        }
        value.position = position;
        add(result, {value});
    }
    return result;
}

// `values` at their member `member`.
auto member_of(const loans& values, const std::string& member) -> loans {
    auto result = loans{};
    for (auto value : values) {
        if (value.level < deepest) value.path += (value.path.empty() || value.path.back() == '/' ? "" : ".") + member;
        add(result, {value});
    }
    return result;
}

// `value` within `base`: its levels below `base`'s, its member path at
// level 0 continuing `base`'s.
auto within_loan(loan base, const loan& value) -> loan {
    if (!value.path.empty() && value.path.front() != '/' && !base.path.empty() && base.path.back() != '/') {
        base.path += '.';
    }
    if (base.level < deepest) base.path += value.path;
    base.level = static_cast<std::uint8_t>(base.level + value.level);
    if (base.level > deepest) {
        // Kept to the deepest level's owner.
        auto cut = std::size_t{0};
        for (auto count = 0; count < deepest; ++count) cut = base.path.find('/', cut) + 1;
        base.path.resize(cut);
        base.level = deepest;
    }
    base.position = base.position || value.position;
    return base;
}

// Whether one path is the other's or within it.
auto overlaps(std::string_view left, std::string_view right) -> bool {
    const auto within = [](std::string_view inner, std::string_view outer) {
        return outer.empty() || inner == outer ||
            (inner.starts_with(outer) && (outer.back() == '/' || inner[outer.size()] == '.' || inner[outer.size()] == '/'));
    };
    return within(left, right) || within(right, left);
}

// What ended a borrow: the statement text `site` at `at` that changed or
// moved its owner `owner`, or the end of the owner's scope.
struct ending final {
    source_span at;
    std::string site;
    std::string owner;
    bool moved = false;
    bool scope = false;
};

enum class validity : std::uint8_t { valid, maybe, invalid };

auto merged(validity left, validity right) -> validity { return left == right ? left : validity::maybe; }

// A path's facts about a local: what a borrow depends on and whether that
// is still valid, and for the parameter of a range for loop, the range.
struct view_local final {
    enum mark : std::uint8_t {
        tracked = 1,
        ranged = 2,
        // Ended by the previous iteration of a loop.
        carried_end = 4,
    };
    static constexpr std::uint8_t ordered_mark = 0;

    source_span declaration;
    std::string name;
    // A borrow, whose `held` loans are what its value refers into, or a
    // reference, whose `held` loans are the objects it binds.
    bool borrow = false;
    bool reference = false;
    loans held;
    validity state = validity::valid;
    std::shared_ptr<const ending> ended;
    // While a loop is analyzed again, the ending that reached this iteration from the previous one.
    std::shared_ptr<const ending> carried;
    // The loans of the iteration of a range for loop, and their state.
    loans range;
    std::string range_name;
    validity range_state = validity::valid;
    std::shared_ptr<const ending> range_ended;

    [[nodiscard]] auto marks() const -> std::uint8_t {
        auto result = std::uint8_t{0};
        if (borrow || reference) result |= tracked;
        if (!range.empty()) result |= ranged;
        if (carried) result |= carried_end;
        return result;
    }
};

using view_map = flow::local_map<view_local>;

struct view_facts final {
    view_map locals;
};

struct view_function_data final {};

using view_context = flow::walk_context<view_facts, view_function_data>;

// What a Cpp2 function does to the borrows of its arguments, in loans of
// its parameters (`this_object` for its object): the objects whose
// contents it may invalidate and what its result may refer into. Unknown
// for a function that may run other code: virtual, recursive, or without
// a body.
struct summary final {
    bool known = false;
    loans invalidated;
    referents result;
    // The root of each parameter, in order.
    std::vector<const scope_entry*> parameters;
    // Whether the last parameter is a pack, which takes the remaining arguments.
    bool pack = false;
};

class view_analysis;

// What a check run reads, and the summaries it has made.
struct view_inputs final {
    const check_input& input;
    const name_table& names;
    const facts& known;
    std::map<std::pair<const ir_declaration*, context_id>, summary> summaries;
    std::map<cpp2_ref, const ir_declaration*> functions;
};

// Whether a call passes an argument to a parameter that may change it.
auto changes(passing value) -> bool { return value == passing::inout || value == passing::out || value == passing::move; }

class view_analysis final {
public:
    using facts = view_facts;
    using function_data = view_function_data;
    using walk = flow::forward_analysis<view_analysis>;
    using path = flow::path_state<view_facts>;

    view_analysis(view_inputs& inputs, context_id context, summary* summarizing)
        : in_{inputs}, scopes_{inputs.input.scopes}, context_{context}, summary_{summarizing} {}

    auto join(const facts& before, const std::vector<const path*>& paths) const -> facts {
        auto locals = std::vector<flow::path_locals<view_local>>{};
        for (const auto* path : paths) locals.push_back({&path->facts.locals, path->leaves});
        return {flow::join_locals(before.locals, locals, [](view_local& local, const view_local& found, flow::join_run run) {
            if (!run.reaches) return;
            if (run.first) {
                local.held = found.held;
                local.state = found.state;
                local.ended = found.ended;
                local.carried = found.carried;
                local.range_state = found.range_state;
                local.range_ended = found.range_ended;
                return;
            }
            add(local.held, found.held);
            local.state = merged(local.state, found.state);
            if (!local.ended) local.ended = found.ended;
            if (!local.carried) local.carried = found.carried;
            local.range_state = merged(local.range_state, found.range_state);
            if (!local.range_ended) local.range_ended = found.range_ended;
        }).locals};
    }

    // Declares `entry`: a borrow or a reference is followed, from what its
    // initializer, just evaluated, refers into; the parameter of a range
    // for loop also follows the loop's range.
    auto declare(facts& facts, const scope_entry& entry, int) -> void {
        auto& local = facts.locals.insert(scopes_, entry);
        local.declaration = entry.span;
        local.name = flow::local_name(entry);
        const auto type = declared_type(entry);
        if (!type || info(*type).dependent) return;
        local.reference = info(*type).reference;
        local.borrow = !local.reference && borrow(*type);
        const auto initialized = std::exchange(initializer_, std::nullopt);
        if (const auto* range = range_of(entry)) {
            local.range = owned(range->contents, true);
            local.range_name = range->name;
            if (local.reference) local.held = owned(range->contents, false);
            return;
        }
        if (entry.declared_parameter != nullptr && entry.kind == scope_model::entry_kind::parameter) {
            // In a summary, a parameter's value refers into what its argument's does.
            if (summary_ != nullptr && local.borrow) local.held = {loan{&entry, "", 0, false, true}};
            return;
        }
        if (!initialized || (!local.borrow && !local.reference)) return;
        local.held = local.reference ? initialized->value.in : stored(*type, *initialized);
    }

    auto evaluate(walk& walk, const statement& statement, const parsed_expression& text, path& state,
                  const view_context& context, int, flow::text_kind kind, scope_point point) -> void {
        static_cast<void>(walk);
        initializer_.reset();
        if (text.empty()) {
            check_range(statement, text, state, context);
            return;
        }
        const auto& tree = text.tree();
        const auto* whole = typed_detail::whole(tree);
        auto reader = reading{state, context, point, statement.span, false};
        if (whole == nullptr) {
            for (const auto& child : tree.root.children) read(tree, child, reader);
            return;
        }
        auto value = read(tree, *whole, reader);
        const auto* loop = std::get_if<statement::loop_form>(&statement.form);
        if (statement.kind == statement_kind::for_statement && loop != nullptr && &text == &loop->condition) {
            ranges_[&statement] = {contents(tree, *whole, value), spelled(tree, *whole)};
        }
        if (kind == flow::text_kind::initializer) initializer_ = initialized{std::move(value), &tree, whole};
        if (summary_ != nullptr && statement.kind == statement_kind::return_statement) returned(tree, *whole, value);
        check_range(statement, text, state, context);
    }

    // A contract may not be evaluated.
    auto contract(walk&, const statement& statement, const std::vector<const parsed_expression*>& texts, path& state,
                  const view_context& context) -> void {
        const auto point = scopes_.at(statement);
        for (const auto* text : texts) {
            if (text->empty()) continue;
            auto reader = reading{state, context, point, statement.span, true};
            for (const auto& child : text->tree().root.children) read(text->tree(), child, reader);
        }
    }

    static auto outcomes(const statement&, const parsed_expression&, const facts&, facts&, facts&,
                         const view_context&) -> void {}
    static auto branches(facts&, const facts&, const facts&, source_span, const view_context&) -> void {}

    // The borrows of the locals leaving their scope end.
    auto close_scope(const facts& outer, facts& inner, bool, const view_context&) -> void {
        for (const auto* entry : view_map::differences(outer.locals, inner.locals)) {
            if (outer.locals.contains(entry) || !inner.locals.contains(entry)) continue;
            const auto& local = inner.locals.at(entry);
            end(inner, {loan{entry, "", 0}}, 0, false, false,
                std::make_shared<const ending>(ending{local.declaration, "", local.name, false, true}));
            inner.locals.erase(entry);
        }
    }

    static auto end_path(facts&) -> void {}

    // The borrows ended since `before` are possibly ended.
    static auto restore(facts& thrown, const facts& before) -> void {
        for (const auto* entry : view_map::differences(thrown.locals, before.locals)) {
            const auto* found = before.locals.find(entry);
            if (found == nullptr || !thrown.locals.contains(entry)) continue;
            auto& local = thrown.locals.edit(entry);
            local.state = merged(local.state, found->state);
            add(local.held, found->held);
            local.range_state = merged(local.range_state, found->range_state);
        }
    }

    // A borrow ended in an iteration reaches the next, where a second pass finds its uses.
    static auto carry(const facts& before, facts& next) -> bool {
        auto carries = false;
        for (const auto* entry : view_map::differences(before.locals, next.locals)) {
            const auto* entered = before.locals.find(entry);
            if (entered == nullptr) continue;
            const auto& local = next.locals.at(entry);
            if (local.state != validity::valid && local.ended &&
                (entered->state == validity::valid || entered->ended != local.ended)) {
                next.locals.edit(entry).carried = local.ended;
                carries = true;
            }
        }
        return carries;
    }

    static auto leave_loop(facts& path, const facts& before) -> void {
        auto carried = path.locals.marked(view_local::carried_end);
        const auto entered = before.locals.marked(view_local::carried_end);
        carried.insert(carried.end(), entered.begin(), entered.end());
        for (const auto* entry : carried) {
            if (path.locals.contains(entry) && before.locals.contains(entry)) {
                path.locals.edit(entry).carried = before.locals.at(entry).carried;
            }
        }
    }

    static auto jump(const facts&, int, const view_context&) -> void {}
    static auto leaving(facts&, source_span, bool, const view_context&) -> void {}
    static auto left(facts&, source_span, bool, const scope_entry*, const view_context&) -> void {}

    auto stops(const parsed_expression& text, scope_point point) const -> bool {
        static const auto declared = std::set<std::string, std::less<>>{};
        return calls_no_return(text.tree(), declared, [&](std::string name) -> std::optional<std::string> {
            const auto* found = scopes_.lookup(name, point);
            if (found != nullptr && scopes_.resolve(*found)->kind != scope_model::entry_kind::using_name) {
                return std::nullopt;
            }
            return scopes_.without_namespace_aliases(std::move(name), point);
        });
    }

    static auto returned_name(const parsed_expression&, scope_point) -> const scope_entry* { return nullptr; }

    // An expression body is evaluated once, as `return body;` is.
    auto analyze_expression_body(walk& walk, const ir_declaration& declaration, path& state,
                                 const view_context& context) -> void {
        const auto point = scopes_.inside(declaration.symbol);
        const auto& text = declaration.body;
        const auto& tree = text.tree();
        if (const auto* whole = typed_detail::whole(tree)) {
            auto reader = reading{state, context, point, declaration.span, false};
            const auto value = read(tree, *whole, reader);
            if (summary_ != nullptr) returned(tree, *whole, value);
        }
        walk.leave_function(state, declaration.span, context, true, nullptr);
    }

private:
    view_inputs& in_;
    const scope_model& scopes_;
    context_id context_;
    summary* summary_;
    // The function analyzed, for its result's form in a summary.
    const ir_declaration* function_ = nullptr;
    std::set<std::tuple<const scope_entry*, std::uint32_t, std::uint32_t, std::string_view>> reported_;

    // The range of each range for loop, by its statement: what the
    // iteration and its parameter refer into, and how it is written.
    struct range_value final {
        loans contents;
        std::string name;
    };
    std::map<const statement*, range_value> ranges_;

    // The value of the initializer just evaluated, for the declaration it initializes.
    struct initialized final {
        referents value;
        const expression_text* text = nullptr;
        const expression* node = nullptr;
    };
    std::optional<initialized> initializer_;

    // The state of reading one text.
    struct reading final {
        path& state;
        const view_context& context;
        scope_point point;
        source_span statement;
        // Inside an operand that may not be evaluated, as a `&&`'s second.
        bool conditional = false;
    };

public:
    auto set_function(const ir_declaration& function) -> void { function_ = &function; }

private:
    [[nodiscard]] auto info(type_ref type) const -> const type_info& { return in_.known.type(type); }

    [[nodiscard]] auto type_of(const expression_text& text, const expression& node) const -> std::optional<type_ref> {
        for (const auto& found : candidates(text, node)) {
            if (const auto type = in_.known.type_of(found, context_)) {
                if (info(*type).dependent) return std::nullopt;
                return type;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] auto category_of(const expression_text& text, const expression& node) const
        -> std::optional<value_category> {
        for (const auto& found : candidates(text, node)) {
            if (const auto category = in_.known.category(found, context_)) return category;
        }
        return std::nullopt;
    }

    [[nodiscard]] auto callee_of(const expression_text& text, const expression& node) const
        -> std::optional<callee_info> {
        const auto found = primary(text, node);
        return found ? in_.known.callee(*found, context_) : std::nullopt;
    }

    // The category of a class: its marking, or else what its shape infers.
    [[nodiscard]] auto category(type_ref type) const -> gsl_category {
        const auto& found = info(type);
        if (found.attribute != gsl_category::none) return found.attribute;
        return found.inferred;
    }

    // A borrow: a pointer, or a value that refers into another object.
    [[nodiscard]] auto borrow(type_ref type) const -> bool {
        const auto kind = category(type);
        if (kind == gsl_category::pointer) return true;
        if (kind != gsl_category::none) return false;
        return info(type).refers && !info(type).holds;
    }

    // An owner of data that borrows refer into, whose non-const use ends them.
    [[nodiscard]] auto owner(type_ref type) const -> bool {
        const auto kind = category(type);
        if (kind == gsl_category::owner) return true;
        if (kind != gsl_category::none) return false;
        return info(type).holds;
    }

    [[nodiscard]] auto type_at(const cpp2_ref& node) const -> std::optional<type_ref> {
        return in_.known.type_of(node, context_);
    }

    [[nodiscard]] auto declared_type(const scope_entry& entry) const -> std::optional<type_ref> {
        auto end = entry.span.begin;
        end.column += static_cast<std::uint32_t>(entry.name.size());
        return type_at({0, {entry.span.begin, end}, node_kind::name});
    }

    [[nodiscard]] auto name_at(const expression_text& text, std::size_t index, scope_point point) const
        -> const scope_entry* {
        const auto& name = text.tokens[index].text;
        if (const auto* binding = in_.names.at(text, index);
            binding != nullptr && binding->name == name && binding->use != name_use::capture) {
            if (binding->found != nullptr) return binding->found;
        }
        return scopes_.lookup(name, point);
    }

    // The range of the range for loop whose parameter is `entry`.
    [[nodiscard]] auto range_of(const scope_entry& entry) const -> const range_value* {
        for (const auto& [statement, range] : ranges_) {
            const auto& loop = statement->as<statement::loop_form>();
            if (loop.range_parameter && scopes_.declared_as(*loop.range_parameter) == &entry) return &range;
        }
        return nullptr;
    }

    // What the elements of `node`, a range or an owner, are in: what an
    // owner owns, or what a borrow refers into.
    [[nodiscard]] auto contents(const expression_text& text, const expression& node, const referents& value) const
        -> loans {
        const auto type = type_of(text, node);
        if (type && borrow(*type)) return value.to;
        return value.in;
    }

    // After the body of a range for loop, its range must not have changed.
    auto check_range(const statement& statement, const parsed_expression& text, path& state,
                     const view_context& context) -> void {
        const auto* loop = std::get_if<statement::loop_form>(&statement.form);
        if (statement.kind != statement_kind::for_statement || loop == nullptr || &text != &loop->next ||
            !loop->range_parameter) {
            return;
        }
        const auto* entry = scopes_.declared_as(*loop->range_parameter);
        const auto* local = entry != nullptr ? state.facts.locals.find(entry) : nullptr;
        if (local == nullptr || local->range_state == validity::valid || !local->range_ended ||
            local->range_ended->moved || summary_ != nullptr) {
            return;
        }
        const auto& ended = *local->range_ended;
        if (!first_report(entry, ended.at, "range-invalidated", context)) return;
        context.diagnostics->push_back({"range-invalidated", diagnostic_severity::error, ended.at,
            "'" + ended.site + "' " + (local->range_state == validity::invalid ? "" : "may ") +
            "change" + (local->range_state == validity::invalid ? "s" : "") + " " + ended.owner +
            ", the range of the enclosing for loop over " + local->range_name +
            ", which invalidates its iteration"});
    }

    [[nodiscard]] auto first_report(const scope_entry* entry, source_span at, std::string_view code,
                                    const view_context& context, bool carried = false) -> bool {
        return (context.loop_diagnostics == nullptr || carried) &&
            reported_.insert({entry, at.begin.line, at.begin.column, code}).second;
    }

    // Reports the use at `at` of the borrow `entry`, whose state is not valid.
    auto report_use(const scope_entry* entry, const view_local& local, source_span at, const view_context& context)
        -> void {
        if (summary_ != nullptr) return;
        const auto report = [&](const ending& ended, bool maybe, std::vector<diagnostic>& into) {
            const auto line = std::to_string(ended.at.begin.line);
            auto message = local.name + " refers into " + ended.owner;
            if (ended.scope) message += ", declared on line " + line + ", whose scope has ended";
            else if (ended.moved) message += ", which '" + ended.site + "' on line " + line + " moves from";
            else message += ", which '" + ended.site + "' on line " + line + " may invalidate";
            if (maybe) message += ", on some path to here";
            into.push_back({maybe ? "maybe-invalidated-view" : "invalidated-view", diagnostic_severity::error, at,
                            std::move(message)});
        };
        if (local.carried && context.loop_diagnostics != nullptr &&
            first_report(entry, local.carried->at, "invalidated-view", context, true)) {
            report(*local.carried, true, *context.loop_diagnostics);
        }
        if (local.state == validity::valid || !local.ended ||
            !first_report(entry, local.ended->at, "invalidated-view", context)) {
            return;
        }
        report(*local.ended, local.state == validity::maybe, *context.diagnostics);
    }

    // Ends the loans of the followed locals that depend on what `objects`
    // own `depth` owners deep, from the objects themselves at 0: only
    // positions with `positions`, and possibly with `conditional`.
    // `through`: the local whose `*` the objects are, which still refers to them.
    auto end(facts& facts, const loans& objects, std::uint8_t depth, bool positions, bool conditional,
             const std::shared_ptr<const ending>& why, const scope_entry* through = nullptr) -> void {
        if (objects.empty()) return;
        if (summary_ != nullptr && depth > 0) {
            for (const auto& object : objects) {
                const auto parameter = std::ranges::find(summary_->parameters, object.root) != summary_->parameters.end();
                if (object.root == &this_object || parameter) add(summary_->invalidated, {object});
            }
        }
        const auto ends = [&](const loan& value) {
            return std::ranges::any_of(objects, [&](const loan& object) {
                return object.root == value.root && object.referent == value.referent && overlaps(object.path, value.path) &&
                    value.level >= object.level + depth && (!positions || value.position);
            });
        };
        const auto state_after = [&](const loans& held, validity state) {
            const auto ended = std::ranges::count_if(held, ends);
            if (ended == 0) return state;
            return !conditional && ended == static_cast<std::ptrdiff_t>(held.size()) ? validity::invalid
                : state == validity::invalid ? validity::invalid : validity::maybe;
        };
        for (const auto* entry : facts.locals.marked(view_local::tracked | view_local::ranged)) {
            if (entry == through) continue;
            const auto& local = facts.locals.at(entry);
            const auto state = state_after(local.held, local.state);
            const auto range_state = state_after(local.range, local.range_state);
            if (state == local.state && range_state == local.range_state) continue;
            auto& changed = facts.locals.edit(entry);
            if (state != changed.state) {
                changed.state = state;
                changed.ended = why;
            }
            if (range_state != changed.range_state) {
                changed.range_state = range_state;
                changed.range_ended = why;
            }
        }
    }

    // What a value of `node` stored in an object of type `target` refers
    // into: for a reference, what the glvalue is in; for a borrow, what the
    // value refers into, or the data of an owner it views, as a
    // `std::string_view` of a `std::string`.
    [[nodiscard]] auto stored(type_ref target, const initialized& value) const -> loans {
        const auto& kind = info(target);
        if (kind.reference) return value.value.in;
        if (!borrow(target) && !kind.refers) return {};
        if (!value.value.to.empty()) return value.value.to;
        const auto type = type_of(*value.text, *value.node);
        if (!type || !owner(*type) || in_.known.same(target, *type)) return {};
        if (std::ranges::any_of(kind.arguments, [&](type_ref argument) { return in_.known.same(argument, *type); })) {
            return {};
        }
        return owned(value.value.in, false);
    }

    // The declaration a callee or type names, as a qualified name.
    [[nodiscard]] auto name_of(decl_ref declaration) const -> std::string {
        return rule_free_name(in_.known.decl(declaration).qualified_name);
    }

    static auto rule_free_name(std::string name) -> std::string {
        if (const auto open = name.find('<'); open != std::string::npos) {
            const auto close = name.rfind('>');
            name.erase(open, close == std::string::npos ? std::string::npos : close - open + 1);
        }
        return name;
    }

    // Records what a summarized function's returned value refers into.
    auto returned(const expression_text& text, const expression& node, const referents& value) -> void {
        if (function_ == nullptr) return;
        const auto form = return_form_of(*function_);
        const auto type = type_of(text, node);
        if (form == return_form::deduced_forwarding || form == return_form::declared_forwarding ||
            form == return_form::deduced_forwarding_ref || form == return_form::implicit_deduced) {
            const auto value_kind = category_of(text, node);
            if (value_kind && *value_kind != value_category::prvalue) add(summary_->result.in, value.in);
        }
        if (type && (info(*type).refers || borrow(*type))) {
            add(summary_->result.to, value.to.empty() && type && !info(*type).reference
                                         ? loans{} : value.to);
        }
    }

    // The summary of the Cpp2 function `callee` calls, if it is declared in this file.
    auto summary_of(const callee_info& callee) -> const summary* {
        if (callee.dispatched || !callee.cpp2_declaration) return nullptr;
        const auto found = in_.functions.find(*callee.cpp2_declaration);
        if (found == in_.functions.end()) return nullptr;
        const auto& function = *found->second;
        const auto key = std::pair{&function, callee.context};
        if (const auto made = in_.summaries.find(key); made != in_.summaries.end()) return &made->second;
        // Unknown while it is made, for a recursive call.
        in_.summaries.emplace(key, summary{});
        auto result = summary{};
        const auto& parameters = function.parameters;
        const auto member = !parameters.empty() && is_this_parameter(parameters.front());
        const auto has_body = function.function_statements || !function.body.empty();
        if (!has_body || function.is_generated || member != callee.object.has_value() ||
            (member && parameters.front().this_specifier != virtual_specifier::none) ||
            std::ranges::any_of(parameters.begin(), parameters.end() - (parameters.empty() ? 0 : 1),
                                [](const parameter& value) { return value.is_variadic; })) {
            return &in_.summaries[key];
        }
        for (const auto& value : parameters) {
            if (is_this_parameter(value)) continue;
            result.parameters.push_back(scopes_.declared_as(value));
        }
        result.pack = !parameters.empty() && parameters.back().is_variadic;
        if (result.pack ? callee.parameters.size() + 1 < result.parameters.size()
                        : result.parameters.size() != callee.parameters.size()) {
            return &in_.summaries[key];
        }
        result.known = true;
        auto analysis = view_analysis{in_, callee.context, &result};
        analysis.set_function(function);
        auto walk = view_analysis::walk{analysis, scopes_};
        auto diagnostics = std::vector<diagnostic>{};
        auto context = view_context{&diagnostics};
        auto state = path{};
        for (const auto& value : parameters) {
            if (const auto* entry = scopes_.declared_as(value); entry != nullptr && !is_this_parameter(value)) {
                analysis.declare(state.facts, *entry, 0);
            }
        }
        if (!function.function_statements) {
            analysis.analyze_expression_body(walk, function, state, context);
        }
        else {
            walk.analyze_body(function.function_statements->statements, state, context, function.span, false);
        }
        in_.summaries[key] = std::move(result);
        return &in_.summaries[key];
    }

    // `value`, a loan of a summarized function, as the caller's loans:
    // of the object `object` or argument `arguments[index]`.
    static auto mapped(const loans& values, const summary& callee, const referents* object,
                       const std::vector<referents>& arguments) -> loans {
        auto result = loans{};
        for (const auto& value : values) {
            auto from = std::vector<const referents*>{};
            if (value.root == &this_object) {
                if (object != nullptr) from.push_back(object);
            }
            else if (const auto found = std::ranges::find(callee.parameters, value.root); found != callee.parameters.end()) {
                const auto index = static_cast<std::size_t>(found - callee.parameters.begin());
                const auto last = callee.pack && index + 1 == callee.parameters.size() ? arguments.size()
                                                                                      : std::min(index + 1, arguments.size());
                for (auto at = index; at < last; ++at) from.push_back(&arguments[at]);
            }
            for (const auto* source : from) {
                for (const auto& base : value.referent ? source->to : source->in) {
                    add(result, {within_loan(base, value)});
                }
            }
        }
        return result;
    }

    // Whether `node` is the implicit `this` of a member function call `f()`.
    [[nodiscard]] auto implicit_object(const expression_text& text, const expression& call, const expression* object) const
        -> bool {
        if (object == nullptr || call.kind != expression_kind::call || object != &call.children.front() ||
            object->kind != expression_kind::name) {
            return false;
        }
        const auto type = type_of(text, *object);
        return !(type && info(*type).declaration);
    }

    // The local `p` of an operand `p*`.
    auto pointed_by(const expression_text& text, const expression& operand, reading& reader) -> const scope_entry* {
        if (operand.kind != expression_kind::postfix || text.tokens[operand.op].text != "*") return nullptr;
        const auto& pointer = ungrouped(text.tokens, operand.children.front());
        return pointer.kind == expression_kind::name ? local_entry(text, pointer, reader) : nullptr;
    }

    auto read_call(const expression_text& text, const expression& node, const callee_info& callee, reading& reader)
        -> referents {
        const auto [object, arguments] = operands(text, node, callee);
        auto result = referents{};
        // The operands, in order.
        auto object_value = referents{};
        const auto implicit = implicit_object(text, node, object);
        if (implicit) object_value.in = {loan{&this_object, "", 0}};
        else if (object != nullptr) object_value = read(text, *object, reader);
        if (node.kind == expression_kind::call && !node.children.empty() && object != &node.children.front() &&
            node.children.front().kind != expression_kind::member &&
            std::ranges::find(arguments, &node.children.front()) == arguments.end()) {
            read(text, node.children.front(), reader);
        }
        auto values = std::vector<referents>{};
        for (const auto* argument : arguments) values.push_back(read(text, *argument, reader));
        const auto site = std::make_shared<const ending>(
            ending{token_at(text, node.first, reader.statement), spelled(text, node), "this", false, false});
        const auto ending_of = [&](const expression& operand) {
            auto found = *site;
            const auto& written = ungrouped(text.tokens, operand);
            found.owner = written.kind == expression_kind::argument && !written.children.empty()
                ? spelled(text, written.children.front()) : spelled(text, written);
            return std::make_shared<const ending>(std::move(found));
        };
        // The call's own invalidations, before its result.
        const auto* summarized = summary_of(callee);
        const auto known = summarized != nullptr && summarized->known;
        if (known) {
            // Each object or argument whose contents the callee may invalidate.
            for (const auto& value : summarized->invalidated) {
                const auto found = std::ranges::find(summarized->parameters, value.root);
                const auto index = static_cast<std::size_t>(found - summarized->parameters.begin());
                // A parameter taken by value is an object of the callee's own; what its value
                // refers into is the caller's.
                const auto how = value.root == &this_object ? callee.object
                    : index < callee.parameters.size()      ? std::optional{callee.parameters[index]} : std::nullopt;
                if ((how == passing::copy || how == passing::move) && !value.referent) continue;
                const auto* object_values = object != nullptr || implicit ? &object_value : nullptr;
                const auto ended = mapped({value}, *summarized, object_values, values);
                const auto* operand = value.root == &this_object ? (implicit ? nullptr : object)
                    : index < arguments.size()                  ? arguments[index] : nullptr;
                end(reader.state.facts, ended, 1, false, reader.conditional,
                    operand != nullptr ? ending_of(*operand) : site);
            }
        }
        const auto kills = [&](const expression* operand, const loans& objects, std::optional<passing> how) {
            if (operand == nullptr) return;
            const auto& written = ungrouped(text.tokens, *operand);
            if (known || (written.kind == expression_kind::argument && text.tokens[written.op].text == "move")) return;
            const auto type = type_of(text, *operand);
            if (!type || !owner(*type)) return;
            const auto forced = callee.invalidates == invalidation::all;
            if (!forced && (!how || !changes(*how) || callee.invalidates == invalidation::none ||
                            (callee.accessor && callee.invalidates == invalidation::derived))) {
                return;
            }
            end(reader.state.facts, objects, 1, callee.invalidates == invalidation::positions, reader.conditional,
                ending_of(*operand), pointed_by(text, written, reader));
        };
        if (!implicit) kills(object, object_value.in, callee.object);
        else if (!known && callee.object && changes(*callee.object) && !callee.accessor &&
                 callee.invalidates != invalidation::none) {
            end(reader.state.facts, object_value.in, 1, callee.invalidates == invalidation::positions,
                reader.conditional, site);
        }
        for (std::size_t index = 0; index < arguments.size(); ++index) {
            const auto how = index < callee.parameters.size() ? std::optional{callee.parameters[index]} : std::nullopt;
            kills(arguments[index], values[index].in, how);
        }
        // What the result refers into.
        if (callee.result == result_borrow::nothing) return result;
        const auto value_kind = category_of(text, node);
        const auto glvalue = value_kind && *value_kind != value_category::prvalue;
        const auto type = type_of(text, node);
        const auto viewing = glvalue || (type && (info(*type).refers || borrow(*type)));
        if (!viewing) return result;
        if (known) {
            if (glvalue) add(result.in, mapped(summarized->result.in, *summarized, &object_value, values));
            add(result.to, mapped(summarized->result.to, *summarized, &object_value, values));
            return result;
        }
        const auto address = callee.result == result_borrow::addresses ||
            (callee.result == result_borrow::derived && (glvalue || (type && info(*type).pointer)));
        const auto name = name_of(callee.function);
        const auto described = library(name);
        // A borrowed operand: what its contents are, an owner's or what a borrow refers into.
        const auto borrowed = [&](const expression* operand, const referents& value, bool same) {
            const auto operand_type = operand != nullptr ? type_of(text, *operand) : std::nullopt;
            if (same) {
                if (glvalue) add(result.in, value.in);
                add(result.to, value.to);
                return;
            }
            const auto from = operand_type && borrow(*operand_type) ? value.to
                : operand_type && !owner(*operand_type) && info(*operand_type).refers ? value.to
                                                                                     : owned(value.in, !address);
            if (glvalue) add(result.in, from);
            else add(result.to, from);
        };
        if (object != nullptr || implicit) {
            const auto object_type = implicit ? std::nullopt : type_of(text, *object);
            const auto categorized = object_type && category(*object_type) != gsl_category::none;
            if (callee.object_lifetimebound || described || categorized || callee.result != result_borrow::derived) {
                borrowed(object, object_value, false);
            }
        }
        for (std::size_t index = 0; index < arguments.size(); ++index) {
            const auto bound = index < callee.lifetimebound.size() && callee.lifetimebound[index];
            const auto by_reference = index < callee.parameters.size() &&
                (callee.parameters[index] != passing::copy ||
                 (index < callee.parameter_types.size() && info(callee.parameter_types[index]).refers));
            if (!bound && !(described && !callee.object && by_reference && !name.starts_with("std::ranges::"))) continue;
            const auto operand_type = type_of(text, *arguments[index]);
            // A free function returning one of its arguments, as `std::max`.
            const auto same = !callee.object && type && operand_type && in_.known.same(*type, *operand_type);
            borrowed(arguments[index], values[index], same || (bound && glvalue));
        }
        return result;
    }

    // What `node` refers into, reporting the uses of borrows that are not
    // valid and recording the invalidations it makes, in evaluation order.
    auto read(const expression_text& text, const expression& written, reading& reader, bool writes = false)
        -> referents {
        const auto& node = ungrouped(text.tokens, written);
        auto result = referents{};
        const auto children = [&](std::size_t from, bool conditional) {
            const auto outer = reader.conditional;
            for (auto index = from; index < node.children.size(); ++index) {
                reader.conditional = outer || (conditional && index > from);
                read(text, node.children[index], reader);
            }
            reader.conditional = outer;
        };
        switch (node.kind) {
        case expression_kind::name: return read_name(text, node, reader, writes);
        case expression_kind::literal:
            for (auto index = node.first; index < node.last; ++index) {
                if (text.tokens[index].kind != expression_token_kind::string) continue;
                for (const auto& nested : interpolated_texts(text, index)) {
                    for (const auto& child : nested.root.children) read(nested, child, reader);
                }
            }
            return result;
        case expression_kind::group:
            // A list `(a, b)` initializes a borrow that refers into what its values do.
            for (const auto& child : node.children) add(result.to, read(text, child, reader).to);
            return result;
        case expression_kind::argument: {
            if (node.children.empty()) return result;
            const auto& keyword = text.tokens[node.op].text;
            result = read(text, node.children.front(), reader, keyword == "out");
            // `move x` moves what `x` owns away; a smart pointer's object stays.
            const auto type = keyword == "move" ? type_of(text, node.children.front()) : std::nullopt;
            if (keyword == "move" && !(type && info(*type).handle)) {
                end(reader.state.facts, result.in, 1, false, reader.conditional,
                    std::make_shared<const ending>(ending{token_at(text, node.first, reader.statement),
                                                          spelled(text, node), spelled(text, node.children.front()),
                                                          true, false}));
            }
            return result;
        }
        case expression_kind::typed_value: {
            if (node.children.size() < 2) return result;
            const auto value = read(text, node.children.back(), reader);
            const auto made = type_of(text, node);
            if (made) result.to = stored(*made, initialized{value, &text, &node.children.back()});
            return result;
        }
        case expression_kind::binary: {
            const auto& op = node.children.size() == 2 ? text.tokens[node.children[0].last].text : std::string{};
            if (op == "&&" || op == "||") {
                children(0, true);
                return result;
            }
            break;
        }
        case expression_kind::inspect:
        case expression_kind::alternative:
        case expression_kind::comprehension:
        case expression_kind::conditional:
        case expression_kind::fold:
            children(0, true);
            return result;
        case expression_kind::requires_expression:
        case expression_kind::parameter:
        case expression_kind::requirement:
            return result;
        default: break;
        }
        const auto callee = callee_of(text, node);
        if (callee && callee->constructor) {
            // `T(args)`: a borrow constructed from one value refers into what it does.
            auto values = std::vector<referents>{};
            for (std::size_t index = 1; index < node.children.size(); ++index) {
                values.push_back(read(text, node.children[index], reader));
            }
            const auto made = type_of(text, node);
            if (made && node.children.size() == 2) {
                result.to = stored(*made, initialized{values.front(), &text, &node.children[1]});
            }
            else if (made && borrow(*made)) {
                for (const auto& value : values) add(result.to, value.to);
            }
            return result;
        }
        if (node.kind == expression_kind::assignment && node.children.size() == 2) {
            return read_assignment(text, node, callee, reader);
        }
        if (callee && node.kind != expression_kind::member) return read_call(text, node, *callee, reader);
        switch (node.kind) {
        case expression_kind::member: {
            if (node.children.size() != 2 || text.tokens[node.op].text != ".") break;
            const auto object = read(text, node.children.front(), reader, writes);
            const auto& member = node.children.back();
            result.in = member_of(object.in, spelled(text, member));
            const auto type = type_of(text, node);
            if (type && (info(*type).refers || borrow(*type))) result.to = object.to;
            return result;
        }
        case expression_kind::postfix: {
            if (node.children.size() != 1) break;
            const auto& op = text.tokens[node.op].text;
            const auto operand = read(text, node.children.front(), reader, writes && op == "*");
            if (op == "&") result.to = operand.in;
            else if (op == "*") result.in = operand.to;
            return result;
        }
        case expression_kind::subscript: {
            if (node.children.empty()) break;
            const auto operand = read(text, node.children.front(), reader, writes);
            children(1, false);
            const auto type = type_of(text, node.children.front());
            result.in = type && info(*type).pointer ? operand.to : operand.in;
            return result;
        }
        case expression_kind::is_as:
            if (node.children.empty()) break;
            result = read(text, node.children.front(), reader);
            result.in.clear();
            return result;
        default: break;
        }
        // Pointer arithmetic refers into what its pointer operand does.
        const auto type = type_of(text, node);
        const auto pointer = type && info(*type).pointer;
        for (const auto& child : node.children) {
            const auto value = read(text, child, reader);
            const auto child_type = type_of(text, child);
            if (pointer && child_type && info(*child_type).pointer) add(result.to, value.to);
        }
        return result;
    }

    // `target = value`: the value first, then the target's invalidation or new loans.
    auto read_assignment(const expression_text& text, const expression& node, const std::optional<callee_info>& callee,
                         reading& reader) -> referents {
        const auto& target = ungrouped(text.tokens, node.children.front());
        const auto& value = node.children.back();
        const auto& op = text.tokens[node.children[0].last].text;
        const auto* entry = target.kind == expression_kind::name ? local_entry(text, target, reader) : nullptr;
        const auto assigns = op == "=" && entry != nullptr;
        auto result = referents{};
        if (callee && !assigns) {
            result = read_call(text, node, *callee, reader);
        }
        else if (callee) {
            // Assigning a followed local: its own invalidation, then its loans.
            const auto right = read(text, value, reader);
            const auto type = type_of(text, target);
            if (type && owner(*type) && !callee->accessor) {
                end(reader.state.facts, {loan{entry, "", 0}}, 1, false, reader.conditional,
                    std::make_shared<const ending>(ending{token_at(text, node.first, reader.statement),
                                                          spelled(text, node), spelled(text, target), false, false}));
            }
            assign(entry, text, target, initialized{right, &text, &value}, reader);
            result.in = {loan{entry, "", 0}};
        }
        else {
            const auto right = read(text, value, reader);
            read(text, target, reader, true);
            if (assigns) assign(entry, text, target, initialized{right, &text, &value}, reader);
            if (entry != nullptr) result.in = {loan{entry, "", 0}};
        }
        return result;
    }

    auto assign(const scope_entry* entry, const expression_text& text, const expression& target,
                const initialized& value, reading& reader) -> void {
        const auto* local = reader.state.facts.locals.find(entry);
        if (local == nullptr || !local->borrow) return;
        const auto type = type_of(text, target);
        if (!type) return;
        auto loans = stored(*type, value);
        auto& changed = reader.state.facts.locals.edit(entry);
        if (reader.conditional) {
            add(changed.held, loans);
            return;
        }
        changed.held = std::move(loans);
        changed.state = validity::valid;
        changed.ended.reset();
        changed.carried.reset();
    }

    [[nodiscard]] auto local_entry(const expression_text& text, const expression& node, const reading& reader) const
        -> const scope_entry* {
        if (node.last != node.first + 1) return nullptr;
        const auto* entry = name_at(text, node.first, reader.point);
        return entry != nullptr && reader.state.facts.locals.contains(entry) ? entry : nullptr;
    }

    auto read_name(const expression_text& text, const expression& node, reading& reader, bool writes) -> referents {
        auto result = referents{};
        if (node.last == node.first + 1 && text.tokens[node.first].text == "this") {
            result.in = {loan{&this_object, "", 0}};
            return result;
        }
        if (node.last != node.first + 1) return result;
        const auto* entry = name_at(text, node.first, reader.point);
        if (entry == nullptr) return result;
        if (const auto* local = reader.state.facts.locals.find(entry)) {
            if (!writes && (local->borrow || local->reference) && local->state != validity::valid) {
                report_use(entry, *local, token_at(text, node.first, reader.statement), reader.context);
            }
            else if (!writes && local->carried && reader.context.loop_diagnostics != nullptr) {
                report_use(entry, *local, token_at(text, node.first, reader.statement), reader.context);
            }
            if (local->reference) result.in = local->held.empty() ? loans{loan{entry, "", 0}} : local->held;
            else result.in = {loan{entry, "", 0}};
            if (local->borrow) result.to = local->held;
            return result;
        }
        // A data member of the object of a member function.
        const auto name = expression_node(text, node);
        const auto declaration = name ? in_.known.declaration(*name, context_) : std::nullopt;
        if (declaration && in_.known.decl(*declaration).field) {
            result.in = {loan{&this_object, text.tokens[node.first].text, 0}};
            return result;
        }
        if (entry->kind == scope_model::entry_kind::object) result.in = {loan{entry, "", 0}};
        return result;
    }
};

auto is_view_code(std::string_view code) -> bool {
    return code == "invalidated-view" || code == "maybe-invalidated-view" || code == "range-invalidated";
}

auto analyze_function(const ir_declaration& declaration, view_inputs& inputs, context_id context)
    -> std::vector<diagnostic> {
    const auto& scopes = inputs.input.scopes;
    auto diagnostics = std::vector<diagnostic>{};
    auto analysis = view_analysis{inputs, context, nullptr};
    analysis.set_function(declaration);
    auto walk = view_analysis::walk{analysis, scopes};
    auto state = view_analysis::path{};
    auto run = view_context{&diagnostics};
    for (const auto& parameter : declaration.parameters) {
        const auto* entry = scopes.declared_as(parameter);
        if (entry != nullptr && !is_this_parameter(parameter) && parameter.name != "_") {
            analysis.declare(state.facts, *entry, 0);
        }
    }
    if (!declaration.function_statements) {
        analysis.analyze_expression_body(walk, declaration, state, run);
    }
    else {
        auto brace = declaration.span.end;
        if (brace.column > 1) --brace.column;
        walk.analyze_body(declaration.function_statements->statements, state, run, source_span{brace, brace}, false);
    }
    std::erase_if(diagnostics, [](const diagnostic& value) { return !is_view_code(value.code); });
    return diagnostics;
}

}  // namespace

}  // namespace cppfrontier::safety_detail

namespace cppfrontier {

auto check_invalidated_view(const check_input& input, std::vector<diagnostic>& diagnostics) -> void {
    using namespace safety_detail;
    if (input.types == nullptr) return;
    const auto& program = input.program;
    const auto names = name_table{program, input.scopes, input.tokens, nullptr};
    const auto entities = typed_entities{program};
    auto inputs = view_inputs{input, names, *input.types};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind != declaration_kind::function) return;
        if (const auto node = declaration_node(declaration)) inputs.functions.emplace(*node, &declaration);
    });
    auto analyzed = std::set<const function_body*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind != declaration_kind::function || declaration.is_generated) return;
        const auto expression_body = !declaration.function_statements && !declaration.body.empty();
        if (!expression_body && (!declaration.function_statements ||
                                 !analyzed.insert(declaration.function_statements.get()).second)) {
            return;
        }
        const auto run = [&](context_id context) { return analyze_function(declaration, inputs, context); };
        const auto entity = entities.entity_of(declaration);
        const auto found = entity ? for_each_instantiation(*input.types, *entity, run) : run(pattern_context);
        diagnostics.insert(diagnostics.end(), found.begin(), found.end());
    });
}

}
