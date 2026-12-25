#include "last_use.hpp"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <string_view>
#include <tuple>

#include "../ir_walk.hpp"
#include "../mentions.hpp"
#include "dataflow.hpp"

namespace cppfrontier::flow {
namespace {

// Whether `a` is evaluated before `b` whenever both are: `a` is in the
// pattern or guard of an alternative of an inspect, and `b` in the value of
// one, since an inspect tests its alternatives in turn until it evaluates the
// value of one.
auto tested_before(const use_site& a, const use_site& b) -> bool {
    return std::ranges::any_of(a.tests, [&](const expression* inspect) {
        return std::ranges::any_of(b.alternatives,
                                   [&](const auto& value) { return value.first == inspect; });
    });
}

// Whether at most one of two mentions is evaluated: they are in the values of
// different alternatives of one inspect.
auto exclusive(const use_site& a, const use_site& b) -> bool {
    return std::ranges::any_of(a.alternatives, [&](const auto& first) {
        return std::ranges::any_of(b.alternatives, [&](const auto& second) {
            return first.first == second.first && first.second != second.second;
        });
    });
}

// Whether `entry` is a member of `owner` or of its bases whose mention uses an
// object of it: not a nested type, an `==` member, a function none of whose
// overloads has `this` or a template parameter.
auto object_member(const scope_model& scopes, const scope_entry& entry, const scope_entry& owner)
    -> bool {
    using enum scope_model::entry_kind;
    return entry.kind != template_parameter && entry.kind != type &&
        entry.kind != concept_declaration && !(entry.kind == object && entry.is_static_or_alias) &&
        !(entry.kind == function && !scopes.overload_has_this(entry)) &&
        (scopes.declared_in(entry, owner) || scopes.member(owner, entry.name) == &entry ||
         std::ranges::any_of(owner.bases, [&](const type_id& base) {
             return scopes.base_member(base, entry.name, owner.point()) == &entry;
         }));
}

// The name a returned expression consists of, which Cpp1 moves implicitly, or
// empty. A grouped `(x)` initializes a declared return type as `T{x}`, which it does not move.
auto implicitly_moved_name(const parsed_expression& text) -> std::string_view {
    const auto& tree = text.tree();
    const auto* value = whole_expression(tree);
    return value != nullptr && value == &tree.root.children.front() && is_single_name(*value)
        ? tree.tokens[value->first].text
        : std::string_view{};
}

struct last_use_candidate final {
    const scope_entry* target = nullptr;
    last_use_kind kind = last_use_kind::move;
    // `return name;` of an initialized local or a `copy` or `move` parameter is
    // left to Cpp1's implicit move.
    bool initialized_local = false;
    // For a `move this` receiver, the type whose members are named without `this.`.
    const scope_entry* type = nullptr;
    // Mentioned by a postcondition, a use after every exit (checked after the
    // returned value is computed), so the name is live throughout the body.
    bool in_postcondition = false;
    // The postconditions are checked before a returned name is moved, unless
    // a defer holds them until the defers have run.
    bool checked_before_return = false;
    // A local of a standard type that cannot be moved, as `std::mutex`: an
    // `inout` last use is reported, and no last use is recorded, since the
    // standard functions take it by lvalue reference.
    bool immovable = false;
    // A destructor's receiver: an `inout` last use of it or a member is not
    // moved and not reported, since a call there is made for its effect.
    bool destructor = false;
};

// Finds the definite last uses of one candidate at a time, walking backward
// from the end of its scope (`backward_analysis`): a mention where the name
// is not live is a definite last use.
class last_use_finder final {
public:
    last_use_finder(const scope_model& scopes, last_use_sources& sources,
                    initialization_plan& plan, std::vector<diagnostic>& diagnostics)
        : scopes_{scopes}, sources_{sources}, plan_{plan}, diagnostics_{diagnostics} {}

    auto find(const last_use_candidate& candidate, const statement_list& statements,
              std::size_t begin) -> void {
        run(candidate, [&] {
            static_cast<void>(walk_.walk_statements(statements, begin, false));
        });
    }

    // Records the last uses in `output` instead of the plan.
    auto find(const last_use_candidate& candidate, const statement_list& statements,
              last_use_map& output) -> void {
        output_ = &output;
        find(candidate, statements, 0);
        output_ = &plan_.last_uses;
    }

    auto find(const last_use_candidate& candidate, const text_key& key,
              const parsed_expression& text, scope_point point) -> void {
        run(candidate, [&] { static_cast<void>(returned(key, text, point, false)); });
    }

    // Whether the body of `function` mentions the candidate.
    auto mentioned_in(const last_use_candidate& candidate, const ir_declaration& function)
        -> bool {
        candidate_ = &candidate;
        if (const auto* body = function.function_statements.get()) {
            return walk_.probe(body->statements);
        }
        const auto before = mentions_found_;
        static_cast<void>(scan_text({function.symbol, text_key::part::body},
                                    expression_body_text(function.body),
                                    scopes_.inside(function.symbol), true));
        return mentions_found_ != before;
    }

    // The client of `backward_analysis`.

    auto text(const statement& owner, const text_key& key, const parsed_expression& text,
              scope_point point, bool live, const type_id* constructed) -> bool {
        // A discard `_ = x;` of a name.
        const auto* whole = owner.kind == statement_kind::discard_statement
            ? whole_expression(text.tree()) : nullptr;
        discarding_ = whole != nullptr && is_single_name(*whole);
        live = scan_text(key, text, point, live, false, constructed);
        discarding_ = false;
        return live;
    }

    // Scans a returned `text`: a name, grouped or not, is returned after the
    // postconditions are checked, and one not grouped is left to Cpp1's
    // implicit move.
    auto returned(const text_key& key, const parsed_expression& text, scope_point point,
                  bool live) -> bool {
        const auto* value = whole_expression(text.tree());
        const auto checked_before = candidate_->checked_before_return && value != nullptr &&
            is_single_name(*value) &&
            text.tree().tokens[value->first].text == candidate_->target->name;
        returning_ = true;
        point_ = point;
        live = scan_sites(sources_.sites(key, text, point, nullptr), live,
                          returns_candidate(text), checked_before);
        returning_ = false;
        return live;
    }

    [[nodiscard]] auto uses_found() const -> std::size_t { return mentions_found_; }

    [[nodiscard]] auto stops(const parsed_expression& text, scope_point point) const -> bool {
        return sources_.stops(text, point);
    }

    // The statements that mention a declaration the candidate matches: all,
    // for a `move this` receiver.
    auto scanned(const statement_list& statements) -> const std::vector<std::size_t>* {
        static const auto none = std::vector<std::size_t>{};
        if (candidate_->type != nullptr) return nullptr;
        const auto& mentions = mentions_in(statements);
        const auto found = mentions.find(candidate_->target);
        return found != mentions.end() ? &found->second : &none;
    }

    // A local which joins at the end of its scope (`joined_in`) and refers to
    // the name, or to a member of a `move this` receiver, uses it there
    // through a holder.
    auto live_at_end(const statement_list& statements, std::size_t begin) -> bool {
        for (const auto& [target, joined] : sources_.joined_in(statements)) {
            if (!without_holders_ && joined.index >= begin &&
                (target == candidate_->target ||
                 (candidate_->type != nullptr &&
                  object_member(scopes_, *target, *candidate_->type)))) {
                if (held_later_ == nullptr) held_later_ = &joined.site;
                return true;
            }
        }
        return false;
    }

    auto enter_range_loop(const statement& loop) -> void {
        range_loops_.push_back(&loop);
        direct_mentions_before_.push_back(direct_mentions_found_);
    }

    auto leave_range_loop() -> bool {
        range_loops_.pop_back();
        const auto before = direct_mentions_before_.back();
        direct_mentions_before_.pop_back();
        return direct_mentions_found_ != before;
    }

private:
    // Scans with `scan`. When a `move` argument (`use_site::move_argument`),
    // a move-only argument a callee may copy (`use_site::move_only_argument`)
    // or a discard `_ = x;` that its last use would move or forward is not
    // moved and a holder of it is used later, scans again without the uses
    // through holders, and of the uses that the second scan moves, which the
    // holder keeps from moving, reports each argument and records each
    // discard, which moves nothing.
    //
    // The uses through holders whose types decide whether they refer
    // (`reachable_list::deciders`) are left out; when some are found, the
    // scan is repeated with those of each set of deciders, and a last use
    // that is no longer one with them, which they may use later, moves only
    // when one of each set owns its data (`last_use::holders`), and an `inout`
    // one is not reported.
    template<class Scan>
    auto run(const last_use_candidate& candidate, const Scan& scan) -> void {
        candidate_ = &candidate;
        held_later_ = nullptr;
        pinned_.clear();
        held_uses_.clear();
        deciders_seen_.clear();
        found_.clear();
        deciders_hold_ = false;
        scan();
        // Past a few sets of deciders, whose rescans and text grow with their
        // number, their holders hold it as surely: the scan is repeated so.
        if (deciders_seen_.size() > max_decider_sets) {
            for (auto last = found_.rbegin(); last != found_.rend(); ++last) {
                if (last->report || last->output == nullptr) continue;
                auto& recorded = last->output->at(last->use->text);
                recorded.erase(recorded.begin() + static_cast<std::ptrdiff_t>(last->index));
                if (recorded.empty()) last->output->erase(last->use->text);
            }
            held_later_ = nullptr;
            pinned_.clear();
            held_uses_.clear();
            deciders_seen_.clear();
            found_.clear();
            deciders_hold_ = true;
            scan();
        }
        if (!pinned_.empty()) {
            without_holders_ = true;
            scan();
            without_holders_ = false;
        }
        if (found_.empty()) return;
        auto found = std::move(found_);
        auto holders = std::vector<std::vector<const std::vector<const scope_entry*>*>>(found.size());
        if (!deciders_seen_.empty()) {
            auto* output = output_;
            auto ignored = last_use_map{};
            output_ = &ignored;
            for (const auto& deciders : deciders_seen_) {
                counting_ = &deciders;
                rescan_last_.clear();
                held_later_ = nullptr;
                pinned_.clear();
                scan();
                for (auto index = std::size_t{0}; index < found.size(); ++index) {
                    if (!rescan_last_.contains(found[index].use)) holders[index].push_back(&deciders);
                }
            }
            counting_ = nullptr;
            output_ = output;
        }
        // Removed in reverse, so the indices of the others stay.
        for (auto index = found.size(); index-- > 0;) {
            const auto& last = found[index];
            if (last.report) {
                if (holders[index].empty()) report_inout(*last.use, last.returning);
                continue;
            }
            // A discard moves nothing, so it keeps its move.
            if (holders[index].empty() || last.discard) continue;
            auto& uses = last.output->at(last.use->text);
            auto& use = uses[last.index];
            if (!add_holders(use, holders[index], last.use->text, last.point)) {
                uses.erase(uses.begin() + static_cast<std::ptrdiff_t>(last.index));
                continue;
            }
            use.move_argument = last.use->move_argument.has_value();
            use.move_only_argument = last.use->move_only_argument.has_value();
        }
    }

    // Adds to `use`, in `text` at `point`, each set of `holders` of its name,
    // of those in scope there, whose type its initializer may decide; whether
    // each set has one, so that the use may move. A set with a holder that
    // `text` declares, which its own last use initializes, is left out, as
    // is one through the name itself, `a` after `std::swap(a, h);`.
    auto add_holders(last_use& use,
                     const std::vector<const std::vector<const scope_entry*>*>& holders,
                     const text_key& text, scope_point point) const -> bool {
        for (const auto* through : holders) {
            auto added = std::vector<last_use_holder>{};
            auto declared = false;
            for (const auto* holder : *through) {
                if (const auto* taken = sources_.taken_over(*holder)) {
                    if (scopes_.lookup(taken->name, point) == taken) {
                        added.push_back({taken->name, taken->declared_parameter != nullptr, true});
                    }
                }
                else if (holder == candidate_->target ||
                    (holder->declaring_statement != nullptr &&
                     holder->declaring_statement->id == text.node) ||
                    (holder->point().scope == point.scope &&
                     holder->point().ordinal == point.ordinal)) {
                    declared = true;
                }
                else if (scopes_.lookup(holder->name, point) == holder) {
                    added.push_back({holder->name, holder->declared_parameter != nullptr});
                }
            }
            if (declared) continue;
            if (added.empty()) return false;
            if (std::ranges::find(use.holders, added) == use.holders.end()) {
                use.holders.push_back(std::move(added));
            }
        }
        return true;
    }

    const scope_model& scopes_;
    last_use_sources& sources_;
    initialization_plan& plan_;
    std::vector<diagnostic>& diagnostics_;
    backward_analysis<last_use_finder> walk_{*this, scopes_};
    // The `inout` last uses reported, each once.
    std::set<std::pair<std::uint32_t, std::uint32_t>> reported_;
    // Whether a returned value is being scanned, after which no statement runs.
    bool returning_ = false;
    last_use_map* output_ = &plan_.last_uses;
    const last_use_candidate* candidate_ = nullptr;
    // The mentions found, so that a probe can tell whether it found one.
    std::size_t mentions_found_ = 0;
    // Of the uses scanned, which follow the current point, the one through a
    // holder (`use_site::holder`) nearest to it, or a local that joins at the
    // end of its scope (`joined_in`), which no reordering can use before it.
    const use_site* held_later_ = nullptr;
    // The whole `move` arguments and discards not moved, each with
    // `held_later_` where it is scanned; whether a scan leaves out the uses
    // through holders; and whether a discard `_ = x;` of a name is scanned.
    struct pin final {
        const use_site* holder;
        bool discard;
        // The holder is used in the pinned use's statement, not later.
        bool same_statement = false;
    };
    std::unordered_map<const use_site*, pin> pinned_;
    bool without_holders_ = false;
    // The sets of deciders of the uses through holders found
    // (`reachable_list::deciders`); while scanning again with the uses of
    // one, that set, and the last uses that scan finds.
    std::vector<std::vector<const scope_entry*>> deciders_seen_;
    // Whether the holders whose types decide hold as surely (`run`).
    bool deciders_hold_ = false;
    static constexpr std::size_t max_decider_sets = 8;
    const std::vector<const scope_entry*>* counting_ = nullptr;
    std::set<const use_site*> rescan_last_;
    // The point of the text being scanned.
    scope_point point_{};
    // The last uses recorded, at `index` of `output`'s list for their text,
    // and the `inout` ones to report, which the holders that types decide
    // may keep from being last uses.
    struct found_last final {
        const use_site* use;
        last_use_map* output = nullptr;
        std::size_t index = 0;
        scope_point point{};
        bool discard = false;
        bool report = false;
        bool returning = false;
    };
    std::vector<found_last> found_;
    bool discarding_ = false;
    // The range `for` loops whose body is being scanned, and the mentions
    // found other than the uses through their parameters, also when each
    // loop was entered.
    std::vector<const statement*> range_loops_;
    std::size_t direct_mentions_found_ = 0;
    std::vector<std::size_t> direct_mentions_before_;
    // For each statement list, the statements that may mention each declaration.
    std::unordered_map<const statement_list*,
                       std::unordered_map<const scope_entry*, std::vector<std::size_t>>>
        mentions_;
    // The uses through holders that the scans of a candidate found.
    std::deque<use_site> held_uses_;

    [[nodiscard]] auto matches(const use_site& site) const -> bool {
        return !site.function_name ? matches(site.target)
                                   : site.target != nullptr && site.target == candidate_->target;
    }

    [[nodiscard]] auto matches(const scope_entry* target) const -> bool {
        if (target == nullptr) return false;
        if (target == candidate_->target) return true;
        return candidate_->type != nullptr && object_member(scopes_, *target, *candidate_->type);
    }

    // Records the last mention in `sites` unless `live`, `returned` or it is not
    // safe to move. Returns whether the name is live before `sites`. A
    // postcondition does not use a returned name later, since it is checked first.
    auto scan_sites(const site_list& listed, bool live, bool returned,
                    bool checked_before = false) -> bool {
        const auto& sites = listed.sites;
        static const auto none = std::vector<std::size_t>{};
        const auto of_target = [&](const scope_entry* target) -> const std::vector<std::size_t>& {
            const auto found = listed.by_target.find(target);
            return found != listed.by_target.end() ? found->second : none;
        };
        const auto counted = [&](const use_site& site) {
            return !site.compile_time && !(without_holders_ && !site.holder.empty());
        };
        // The uses through holders, each with the site it precedes.
        auto held = std::vector<std::pair<std::size_t, const use_site*>>{};
        for (const auto& record : listed.held) {
            if (!counted(record.use)) continue;
            const auto add = [&](std::size_t index) {
                // A `move this` member's last use is moved by name, not
                // by `last_use`, so its holders whose types decide hold it.
                const auto& deciders = record.reached->deciders[index];
                if (!deciders.empty() && candidate_->kind != last_use_kind::this_member &&
                    !deciders_hold_) {
                    if (counting_ == nullptr &&
                        std::ranges::find(deciders_seen_, deciders) == deciders_seen_.end()) {
                        deciders_seen_.push_back(deciders);
                    }
                    if (counting_ == nullptr || *counting_ != deciders) return;
                }
                const auto& item = *record.reached->items[index];
                auto& use = held_uses_.emplace_back(record.use);
                use.path = item.path;
                use.name = item.name;
                use.target = item.target;
                use.via_loop = item.via_loop;
                held.emplace_back(record.at, &use);
            };
            if (candidate_->type == nullptr) {
                const auto found = record.reached->by_target.find(candidate_->target);
                if (found == record.reached->by_target.end()) continue;
                for (const auto index : found->second) add(index);
            }
            else {
                for (auto index = std::size_t{0}; index < record.reached->items.size(); ++index) {
                    if (matches(record.reached->items[index]->target)) add(index);
                }
            }
        }
        auto direct = std::vector<std::size_t>{};
        if (candidate_->type == nullptr) {
            for (const auto index : of_target(candidate_->target)) {
                if (counted(sites[index])) direct.push_back(index);
            }
        }
        else {
            for (auto index = std::size_t{0}; index < sites.size(); ++index) {
                if (matches(sites[index]) && counted(sites[index])) direct.push_back(index);
            }
        }
        auto uses = std::vector<const use_site*>{};
        auto next = held.begin();
        for (const auto index : direct) {
            for (; next != held.end() && next->first <= index; ++next) uses.push_back(next->second);
            uses.push_back(&sites[index]);
        }
        for (; next != held.end(); ++next) uses.push_back(next->second);
        if (uses.empty()) return live;
        ++mentions_found_;
        if (!without_holders_ && counting_ == nullptr) {
            // A holder used later, or else, for a `move` argument, one used
            // in the same statement.
            const auto here = std::ranges::find_if(uses, [](const use_site* use) {
                return !use->holder.empty();
            });
            const auto* holder = held_later_ != nullptr ? held_later_
                : here != uses.end() && !discarding_ ? *here : nullptr;
            for (const auto* use : uses) {
                if (holder != nullptr && (held_later_ != nullptr || use->holder.empty()) &&
                    (use->target == candidate_->target || use->target == holder->target) &&
                    (discarding_ || ((use->move_argument || use->move_only_argument) &&
                                     (candidate_->kind == last_use_kind::forward ||
                                      moves_object(*use))))) {
                    pinned_.emplace(use, pin{holder, discarding_, held_later_ == nullptr});
                }
            }
            if ((held_later_ == nullptr || held_later_->holder_at.line != 0) &&
                std::ranges::all_of(uses,
                                    [](const use_site* use) { return !use->holder.empty(); })) {
                held_later_ = uses.front();
            }
        }
        if (std::ranges::any_of(uses, [&](const use_site* use) {
                return std::ranges::find(range_loops_, use->via_loop) == range_loops_.end();
            })) {
            ++direct_mentions_found_;
        }
        if (live || returned || (candidate_->in_postcondition && !checked_before)) return true;
        // A definite last use is the only use of the name in its statement,
        // except for uses in other alternatives of an inspect, which are not
        // evaluated with it, so each alternative may hold one, and uses in the
        // patterns and guards of an inspect whose alternative's value holds
        // it, which are evaluated before it. Of the members of a `move this`
        // receiver, it is one mentioned last on its path.
        for (auto index = std::size_t{0}; index < uses.size(); ++index) {
            const auto* use = uses[index];
            if (std::any_of(uses.begin() + static_cast<std::ptrdiff_t>(index) + 1, uses.end(),
                            [&](const use_site* later) {
                                return !exclusive(*later, *use) && !tested_before(*later, *use);
                            })) {
                continue;
            }
            // The subject of an inspect whose alternative holds the use is
            // evaluated before it.
            const auto other = [&](const use_site& site) {
                return &site != use && counted(site) && !exclusive(site, *use) &&
                    !tested_before(site, *use) &&
                    !(site.subject_of != nullptr &&
                      std::ranges::find(use->after_subject, site.subject_of) !=
                          use->after_subject.end());
            };
            const auto alone =
                std::ranges::none_of(of_target(use->target),
                                     [&](std::size_t index) { return other(sites[index]); }) &&
                std::ranges::none_of(held, [&](const auto& through) {
                    return through.second->target == use->target && other(*through.second);
                });
            // A pack parameter in its own expansion names each element once.
            const auto pack = use->target->declared_parameter != nullptr &&
                use->target->declared_parameter->is_variadic;
            if (!alone || (use->expanded && !pack) || use->unmoved_argument) continue;
            // The object itself, or a call of a member function, overlaps every
            // member, so it does not move beside another use of the object.
            const auto whole = [&](const use_site& site) {
                return site.target == candidate_->target ||
                    site.target->kind == scope_model::entry_kind::function;
            };
            if (candidate_->kind == last_use_kind::this_member &&
                std::ranges::any_of(uses, [&](const use_site* other) {
                    return other != use && !exclusive(*other, *use) &&
                        (whole(*other) || whole(*use));
                })) {
                continue;
            }
            if (counting_ != nullptr) {
                rescan_last_.insert(use);
                continue;
            }
            const auto kind = candidate_->kind == last_use_kind::this_member &&
                    use->target == candidate_->target
                ? last_use_kind::move : candidate_->kind;
            // An rvalue does not bind to an `inout` parameter, and the value
            // the callee leaves would be discarded. A `const` object binds to
            // none either way, which the Cpp1 compiler reports as written.
            if (use->inout_argument &&
                unaliased(candidate_->target->type, scopes_, candidate_->target->point()).kind ==
                    type_kind::constant) {
                continue;
            }
            // A destructured name of unknown type is passed as is, and the
            // compiler reports it unless it is a reference.
            if (use->inout_argument && unknown_element(*use)) {
                if (!without_holders_) {
                    auto& recorded = (*output_)[use->text];
                    recorded.push_back({use->path, use->name, kind});
                    recorded.back().inout_element = true;
                }
                continue;
            }
            if (use->inout_argument && moves_object(*use)) {
                if (candidate_->destructor || without_holders_) continue;
                if (deciders_seen_.empty()) report_inout(*use, returning_);
                else found_.push_back({use, nullptr, 0, point_, false, true, returning_});
                continue;
            }
            if (!candidate_->immovable && !immovable_member(*use)) {
                const auto pinned = pinned_.find(use);
                if (without_holders_ && pinned != pinned_.end() && !pinned->second.discard) {
                    report_pinned(*use, pinned->second);
                }
                else if (!without_holders_ || pinned != pinned_.end()) {
                    if (pinned != pinned_.end() && !without_holders_) pinned_.erase(pinned);
                    auto& recorded = (*output_)[use->text];
                    found_.push_back({use, output_, recorded.size(), point_, discarding_});
                    recorded.push_back({use->path, use->name, kind});
                }
            }
        }
        return true;
    }

    // Reports `use`, an `inout` argument at its last use.
    auto report_inout(const use_site& use, bool returning) -> void {
        const auto at = use.inout_argument->begin;
        if (!reported_.insert({at.line, at.column}).second) return;
        const auto& name = use.target->kind == scope_model::entry_kind::function
            ? std::string{"this"} : use.name;
        const auto pack = use.target->declared_parameter != nullptr &&
            use.target->declared_parameter->is_variadic;
        const auto discard = "'_ = " + (pack ? "(" + name + ", ...)" : name) + ";'";
        diagnostics_.push_back({"inout-last-use", diagnostic_severity::error,
            *use.inout_argument,
            "'" + name + "' is passed 'inout' at its last use, so the value "
            "the call leaves in it is never used - to discard it, " +
            (returning ? "declare the returned value, add " + discard +
                              " after it, then return it"
                        : "add " + discard + " after the call")});
    }

    // Reports `use`, an argument every candidate takes `move`, which a
    // holder used later or in its statement keeps from moving (`run`): an
    // lvalue binds no `move` parameter. Or a move-only argument a callee may
    // copy, which cannot be copied.
    auto report_pinned(const use_site& use, const pin& pinned) -> void {
        const auto& span = use.move_argument ? *use.move_argument : *use.move_only_argument;
        if (!reported_.insert({span.begin.line, span.begin.column}).second) return;
        const auto& held = *pinned.holder;
        // A local that joins at the end of its scope (`joined_in`) has no position.
        const auto joins = held.holder_at.line == 0;
        const auto used = joins ? std::string{"is used until the end of its scope"}
            : (pinned.same_statement ? "is used in the same statement, on line "
                                     : "is used later, on line ") +
                std::to_string(held.holder_at.line);
        const auto before = joins ? "end the scope of '" + held.holder + "' before this call"
            : "use '" + held.holder + "' before this " +
                (pinned.same_statement ? "statement" : "call");
        if (!use.move_argument) {
            diagnostics_.push_back({"move-only-held", diagnostic_severity::error, span,
                "'" + use.name + "' is not moved at its last use, since '" + held.holder +
                    "', which may refer to it, " + used + ", and its type cannot be copied - " +
                    before + ", or write 'move " + use.name + "'"});
            return;
        }
        diagnostics_.push_back({"move-argument-held", diagnostic_severity::error, span,
            "'" + use.name + "' is passed 'move' while '" + held.holder +
                "', which refers to it, " + used + ", so it is not moved - " + before +
                ", or write 'copy " + use.name + "'"});
    }

    // Whether the last use `use` of a `move this` receiver is a member of a
    // standard lock type or a standard type that cannot be moved, which,
    // as such a local, is not moved: the standard functions take it by
    // lvalue reference.
    [[nodiscard]] auto immovable_member(const use_site& use) const -> bool {
        if (candidate_->kind != last_use_kind::this_member || use.target == candidate_->target ||
            use.target->kind != scope_model::entry_kind::object) {
            return false;
        }
        return sources_.standard_lock(*use.target) || sources_.immovable_standard(*use.target);
    }

    // Whether the last use `use` moves an object: a moved name, or a `move
    // this` receiver, as itself, `f()` or a member whose declared type is
    // an object type as for a forwarded name. Another member may be a
    // reference, which stays an lvalue.
    // Whether `use` forwards a destructured name of unknown type.
    [[nodiscard]] auto unknown_element(const use_site& use) const -> bool {
        const auto* declaring = use.target->declaring_statement;
        return candidate_->kind == last_use_kind::forward && use.target == candidate_->target &&
            use.target->declared_parameter == nullptr && declaring != nullptr &&
            declaring->kind == statement_kind::destructuring_statement &&
            !sources_.forwards_element(*use.target);
    }

    [[nodiscard]] auto moves_object(const use_site& use) const -> bool {
        if (candidate_->kind == last_use_kind::move) return true;
        if (candidate_->kind == last_use_kind::forward) {
            // A `forward` parameter is a reference, which binds as it was
            // passed, unless it is a statement parameter constructed from a list.
            const auto* parameter = use.target->declared_parameter;
            const auto* declaring = use.target->declaring_statement;
            const auto constructed = [&] {
                if (declaring == nullptr || declaring->kind != statement_kind::block) return false;
                const auto& parameters = declaring->as<statement::block_form>().parameters;
                return std::ranges::any_of(parameters, [&](const initialized_parameter& value) {
                    return &value.value == parameter && constructs_from_list(value);
                });
            };
            if (use.target != candidate_->target ||
                (parameter != nullptr && parameter->passing == passing_style::forward &&
                 !constructed())) {
                return false;
            }
            // A destructured name has its element's type, which may be a reference.
            if (declaring != nullptr &&
                declaring->kind == statement_kind::destructuring_statement) {
                return sources_.forwards_element(*use.target).value_or(false);
            }
            return sources_.forwards_object(use.target->type,
                                            {use.target->scope, use.target->ordinal});
        }
        if (candidate_->kind != last_use_kind::this_member) return false;
        const auto& target = *use.target;
        using enum scope_model::entry_kind;
        const auto point = target.point();
        return &target == candidate_->target || target.kind == function ||
            (target.kind == object && (!sources_.may_be_reference(target.type, point) ||
                                       sources_.forwards_object(target.type, point)));
    }

    auto scan_text(const text_key& key, const parsed_expression& text, scope_point point,
                   bool live, bool returned = false, const type_id* constructed = nullptr)
        -> bool {
        point_ = point;
        return scan_sites(sources_.sites(key, text, point, constructed), live, returned);
    }

    [[nodiscard]] auto returns_candidate(const parsed_expression& text) const -> bool {
        return candidate_->initialized_local &&
            implicitly_moved_name(text) == candidate_->target->name;
    }

    // For each declaration, the statements of `statements` that may mention it:
    // directly, through a holder, or in a nested list.
    auto mentions_in(const statement_list& statements)
        -> const std::unordered_map<const scope_entry*, std::vector<std::size_t>>& {
        if (const auto found = mentions_.find(&statements); found != mentions_.end()) {
            return found->second;
        }
        auto result = std::unordered_map<const scope_entry*, std::vector<std::size_t>>{};
        auto targets = std::vector<const scope_entry*>{};
        for (auto index = std::size_t{0}; index < statements.size(); ++index) {
            targets.clear();
            backward_analysis<last_use_finder>::for_each_text(scopes_, *statements[index],
                [&](const text_key& key, const parsed_expression& text, scope_point point,
                    const type_id* constructed) {
                    const auto& listed = sources_.sites(key, text, point, constructed);
                    for (const auto& site : listed.sites) {
                        if (site.target != nullptr) targets.push_back(site.target);
                    }
                    for (const auto& held : listed.held) {
                        for (const auto& [target, items] : held.reached->by_target) {
                            targets.push_back(target);
                        }
                    }
                },
                [&](const statement_list& nested) {
                    for (const auto& [target, indices] : mentions_in(nested)) {
                        targets.push_back(target);
                    }
                });
            for (const auto* target : targets) {
                auto& indices = result[target];
                if (indices.empty() || indices.back() != index) indices.push_back(index);
            }
        }
        return mentions_[&statements] = std::move(result);
    }
};

// How a parameter's definite last use passes it on: a `copy` or `move` parameter
// is moved unless its type may be a reference, and a `forward` one is forwarded.
auto movable_kind(const parameter& value, const scope_model& scopes,
                  const last_use_sources& sources) -> std::optional<last_use_kind> {
    if (value.passing == passing_style::forward) return last_use_kind::forward;
    if (value.passing != passing_style::copy && value.passing != passing_style::move) {
        return std::nullopt;
    }
    const auto* entry = scopes.declared_as(value);
    return entry != nullptr &&
            sources.may_be_reference(value.type, entry->point())
        ? last_use_kind::forward : last_use_kind::move;
}

// `guard`-prefixed names are never moved or forwarded; their destruction is their last use.
auto movable_name(std::string_view name) -> bool {
    return !name.empty() && name != "_" && name != "this" && !name.starts_with("guard");
}

// A local of a standard lock type is never moved or forwarded either: its
// scope is its purpose.
auto movable_local(const last_use_sources& sources, const scope_entry& entry,
                   std::string_view name) -> bool {
    return movable_name(name) && !sources.standard_lock(entry);
}

// The candidate for the last uses of the local or statement parameter `entry`.
auto local_candidate(const last_use_sources& sources, const scope_entry& entry,
                     last_use_kind kind, bool initialized) -> last_use_candidate {
    auto candidate = last_use_candidate{&entry, kind, initialized, nullptr};
    candidate.immovable = sources.immovable_standard(entry);
    return candidate;
}

// The locals and statement and catch parameters declared in `statements`, with their scopes.
auto find_local_last_uses(last_use_finder& finder, const last_use_sources& sources,
                          const scope_model& scopes, const statement_list& statements) -> void {
    for (auto index = std::size_t{0}; index < statements.size(); ++index) {
        const auto& statement = *statements[index];
        if (const auto* form = std::get_if<statement::declaration_form>(&statement.form)) {
            if (form->declaration) {
                const auto& data = *form->declaration;
                const auto* entry = scopes.declared_by(statement);
                // A let-else name refers into its value, and a reference refers
                // to another object, which only forwarding leaves alone. A
                // deferred local is held by value, never as a reference.
                const auto kind = form->is_let_else ||
                        (entry != nullptr && !data.initializer.empty() &&
                         sources.may_be_reference(data.type, scopes.at(statement)))
                    ? last_use_kind::forward : last_use_kind::move;
                // A `static` local outlives the call, so no use of it is a last use.
                if (entry != nullptr && data.kind == declaration_kind::object && !data.is_alias &&
                    !data.is_static && !data.is_named_return &&
                    movable_local(sources, *entry, data.name)) {
                    finder.find(local_candidate(sources, *entry, kind,
                                                !data.initializer.empty() && !form->is_let_else),
                                statements, index + 1);
                }
            }
        }
        else if (const auto* form = std::get_if<statement::destructuring_form>(&statement.form)) {
            // A binding may name an element of a reference, which only forwarding
            // leaves alone, and is not moved implicitly by `return`. A let-else
            // binding names an element of its value, and is never moved.
            for (const auto& binding : form->bindings) {
                const auto* entry = scopes.declared_by(binding);
                if (entry != nullptr && !form->is_let_else &&
                    movable_name(binding.name)) {
                    finder.find({entry, last_use_kind::forward, false, nullptr}, statements,
                                index + 1);
                }
            }
        }
        else if (const auto* form = std::get_if<statement::block_form>(&statement.form)) {
            for (const auto& parameter : form->parameters) {
                const auto kind = movable_kind(parameter.value, scopes, sources);
                const auto* entry = scopes.declared_as(parameter.value);
                if (entry != nullptr && kind &&
                    movable_local(sources, *entry, parameter.value.name)) {
                    finder.find(local_candidate(sources, *entry, *kind, true), form->body, 0);
                }
            }
            for (const auto& handler : form->handlers) {
                const auto kind = movable_kind(handler.caught, scopes, sources);
                const auto* entry = scopes.declared_as(handler.caught);
                if (entry != nullptr && kind && movable_name(handler.caught.name)) {
                    finder.find({entry, *kind, true, nullptr}, handler.body, 0);
                }
            }
        }
        if (const auto* condition = condition_of(statement)) {
            // An `as` binding may bind a temporary, which only forwarding moves;
            // a destructured name is an element of the subject.
            const auto& body = statement.is<statement::if_form>()
                ? statement.as<statement::if_form>().body
                : statement.as<statement::loop_form>().body;
            const auto& bindings = statement.is<statement::if_form>()
                ? statement.as<statement::if_form>().bindings
                : statement.as<statement::loop_form>().bindings;
            for (const auto& binding : bindings) {
                const auto* entry = scopes.declared_by(binding);
                const auto& tree = condition->tree();
                if (entry != nullptr && bound_subject(tree, tree.root, binding.name).second &&
                    movable_name(binding.name)) {
                    finder.find({entry, last_use_kind::forward, false, nullptr}, body, 0);
                }
            }
        }
        if (const auto* form = std::get_if<statement::loop_form>(&statement.form)) {
            const auto kind = form->range_parameter
                ? movable_kind(*form->range_parameter, scopes, sources) : std::nullopt;
            const auto* entry = kind ? scopes.declared_as(*form->range_parameter) : nullptr;
            if (entry != nullptr && movable_name(form->range_parameter->name)) {
                finder.find({entry, *kind,
                             form->range_parameter->passing != passing_style::forward, nullptr},
                            form->body, 0);
            }
        }
        for_each_nested_list(statement, [&](const statement_list& nested) {
            find_local_last_uses(finder, sources, scopes, nested);
        });
    }
}

// Whether a checked postcondition (a precondition, with `post` false) of
// `declaration` has a mention that `named` accepts, in a constructor also by
// a capture, which follows the member initializers.
auto in_postcondition(const ir_declaration& declaration, const scope_model& scopes,
                      const auto& named, bool post = true) -> bool {
    const auto mentions = [&](const parsed_expression& text) {
        auto found = false;
        for_each_mention(text.tree(), scopes, [&](const mention& value) {
            found = found || named(value);
        });
        return found;
    };
    return std::any_of(declaration.contracts.begin(), declaration.contracts.end(),
        [&](const function_contract& contract) {
            return contract.is_post == post && !contract.is_unevaluated() &&
                (mentions(contract.condition) || mentions(contract.message) ||
                 mentions(contract.group_expression()) ||
                 std::any_of(contract.flags.begin(), contract.flags.end(), mentions) ||
                 (is_constructor(declaration) &&
                  std::any_of(contract.captures.begin(), contract.captures.end(),
                      [&](const auto& capture) { return mentions(capture.expression); })));
        });
}

// The member `m` of `x.m` when token `index` is its object `x`, unless it is called.
auto accessed_member(const expression_text& text, std::size_t index)
    -> std::optional<std::string> {
    const auto find = [&](const auto& self, const expression& node,
                          bool callee) -> std::optional<std::string> {
        if (node.kind == expression_kind::member && text.tokens[node.op].text == "." &&
            is_single_name(node.children[0]) && node.first == index) {
            const auto& member = text.tokens[node.children[1].first];
            if (callee || member.kind != expression_token_kind::identifier) return std::nullopt;
            return member.text;
        }
        for (auto child = std::size_t{0}; child < node.children.size(); ++child) {
            const auto& value = node.children[child];
            if (value.first > index || value.last <= index) continue;
            return self(self, value, node.kind == expression_kind::call && child == 0 &&
                                         text.tokens[node.op].text == "(");
        }
        return std::nullopt;
    };
    return find(find, text.root, false);
}

// Member initializers run in declaration order, so a generated copy from `that`
// may follow a leading `member = value;` statement. A last use of `that` there
// is not moved when a later generated initializer reads the same part of `that`.
auto keep_generated_reads(const ir_declaration& function,
                          last_use_map& uses) -> void {
    const auto sources = initializer_sources{function};
    for (const auto* list : {&function.member_initializers, &function.that_assignments}) {
        // What the generated initializers after the current one read of `that`.
        auto reads_base = false;
        auto reads_member = false;
        auto read_values = std::set<std::string, std::less<>>{};
        for (auto initializer = list->rbegin(); initializer != list->rend(); ++initializer) {
            if (!initializer->source) {
                if (initializer->is_base) {
                    reads_base = reads_base ||
                        (initializer->value == "that" && !initializer->move_that);
                }
                else {
                    reads_member = reads_member || initializer->value.starts_with("that.");
                    read_values.insert(initializer->value);
                }
                continue;
            }
            const auto* source = sources.find(*initializer);
            if (source == nullptr) continue;
            const auto& text = source->as<statement::expression_form>().text;
            const auto found = uses.find(statement_key(*source));
            if (found == uses.end()) continue;
            std::erase_if(found->second, [&](const last_use& use) {
                const auto member = use.path.size() == 1
                    ? accessed_member(text.tree(), use.path.front()) : std::nullopt;
                return reads_base ||
                    (member ? read_values.contains("that." + cpp1_identifier(*member))
                            : reads_member);
            });
            if (found->second.empty()) uses.erase(found);
        }
    }
}

// A constructor whose preconditions name the object checks them after its
// bases, so a base's initializer does not move a parameter they mention.
auto keep_precondition_reads(const ir_declaration& function, const scope_model& scopes,
                             const scope_entry& parameter, last_use_map& uses) -> void {
    if (!is_constructor(function) ||
        !precondition_names_object(function, scopes, scopes.inside(function.symbol)) ||
        !in_postcondition(function, scopes, [&](const mention& value) {
            return value.name() == parameter.name;
        }, false)) {
        return;
    }
    const auto sources = initializer_sources{function};
    for (const auto& initializer : function.member_initializers) {
        const auto* source = initializer.is_base ? sources.find(initializer) : nullptr;
        if (source == nullptr) continue;
        const auto found = uses.find(statement_key(*source));
        if (found == uses.end()) continue;
        std::erase_if(found->second, [&](const last_use& use) {
            return use.name == parameter.name;
        });
        if (found->second.empty()) uses.erase(found);
    }
}

}

auto find_last_uses(const ir_program& program, const scope_model& scopes,
                    last_use_sources& sources, initialization_plan& plan,
                    std::vector<diagnostic>& diagnostics) -> void {
    auto finder = last_use_finder{scopes, sources, plan, diagnostics};
    auto visited = std::set<const function_body*>{};
    const auto visit = [&](const auto& self, const ir_declaration& declaration) -> void {
        for (const auto& member : declaration.members) self(self, member);
        if (declaration.kind != declaration_kind::function) return;
        const auto* body = declaration.function_statements.get();
        const auto expression_body = body == nullptr && !declaration.body.empty() &&
            declaration.symbol != invalid_symbol;
        if (body == nullptr && !expression_body) return;
        const auto first_visit = body == nullptr || visited.insert(body).second;

        // A returned name is left to Cpp1's implicit move; where the return type is
        // `decltype(auto)`, the result of `cpp2::move(x)` would be a reference to `x`.
        auto candidates = std::vector<last_use_candidate>{};
        const auto checked_before_return =
            body == nullptr || !ir_detail::has_defer(body->statements);
        for (const auto& parameter : declaration.parameters) {
            const auto kind = movable_kind(parameter, scopes, sources);
            const auto* entry = scopes.declared_as(parameter);
            if (entry != nullptr && kind && movable_name(parameter.name)) {
                candidates.push_back({entry, *kind, parameter.passing != passing_style::forward,
                                      nullptr, in_postcondition(declaration, scopes,
                                          [&](const mention& value) {
                                              return value.name() == parameter.name;
                                          }), checked_before_return});
            }
        }
        const auto inside = scopes.inside(declaration.symbol);
        if (const auto* type = scopes.enclosing_type(inside);
            type != nullptr && declaration.is_type_member &&
            has_receiver(declaration, passing_style::move)) {
            // A function expression in the function captures `this` by
            // reference, so after one that names a member, the object may be
            // read wherever it is called: no member is moved.
            const auto* self = scopes.declared_as(declaration.parameters.front());
            // A postcondition that mentions a member uses the object after every exit.
            const auto candidate = last_use_candidate{self, last_use_kind::this_member, false, type,
                in_postcondition(declaration, scopes, [&](const mention& value) {
                    const auto* target = named_at(scopes, value.name(), inside);
                    return target != nullptr &&
                        (target == self || object_member(scopes, *target, *type));
                }), false, false, is_destructor(declaration)};
            if (self != nullptr && std::ranges::none_of(program.declarations,
                    [&](const ir_declaration& lambda) {
                        return is_function_expression_name(lambda.name) &&
                            ir_detail::inside_any({declaration.span}, lambda.span) &&
                            finder.mentioned_in(candidate, lambda);
                    })) {
                candidates.push_back(candidate);
            }
        }
        if (body != nullptr) {
            for (auto candidate : candidates) {
                if (candidate.target->name != "that") {
                    if (first_visit) finder.find(candidate, body->statements, 0);
                    if (first_visit) keep_precondition_reads(declaration, scopes, *candidate.target,
                                                             plan.last_uses);
                }
                else if (!body->statements.empty() && declaration.symbol != invalid_symbol) {
                    // The body's mentions name the `that` of the function whose scope holds it.
                    candidate.target =
                        scopes.lookup("that", scopes.at(*body->statements.front()));
                    if (candidate.target == nullptr) continue;
                    auto& uses = plan.that_last_uses[declaration.symbol];
                    finder.find(candidate, body->statements, uses);
                    keep_generated_reads(declaration, uses);
                }
            }
            if (first_visit) find_local_last_uses(finder, sources, scopes, body->statements);
            return;
        }
        const auto text = expression_body_text(declaration.body);
        const auto key = text_key{declaration.symbol, text_key::part::body};
        for (const auto& candidate : candidates) finder.find(candidate, key, text, inside);
    };
    for (const auto& declaration : program.declarations) visit(visit, declaration);
    for (auto& [function, texts] : plan.that_last_uses) {
        for (auto& [text, uses] : texts) {
            if (const auto* others = plan.last_uses_in(text)) {
                uses.insert(uses.end(), others->begin(), others->end());
            }
        }
    }
}

}
