#include "decide.hpp"

#include "diag.hpp"
#include "idioms.hpp"
#include "oracle.hpp"

#include <clang/AST/ParentMapContext.h>
#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Sema/Sema.h>

#include <algorithm>
#include <map>
#include <optional>
#include <set>

namespace cppfrontier {

using namespace clang;

namespace {

// A definite last use that lowering moved, and what each use of its name in
// the AST, one per context, tells.
struct site final {
    cpp2_ref node;
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
    std::uint32_t line = 0;
    std::vector<argument_fate> uses;
    // Whether the Cpp2 source has it as a call's argument, `f(x)`, `x.f()` or
    // `T(x)`, rather than as an operand that lowering calls with, `x < 0`.
    bool call_argument = false;
};

// The last uses of one lowered file, by offset, and its lines.
struct file_sites final {
    std::vector<site> sites;
    std::vector<std::uint32_t> line_starts;
    // The function expressions lowered without `mutable` that a use of a
    // capture may need to be, with where their lambdas end, by where they begin.
    std::map<std::uint32_t, std::pair<cpp2_ref, std::uint32_t>> assumed_const;

    explicit file_sites(const lowered_file& file) {
        for (const auto& lambda : file.assumed_const) {
            for (const auto* range : file.ranges_of(lambda)) {
                assumed_const.try_emplace(range->begin, lambda, range->end);
            }
        }
        line_starts.push_back(0);
        for (std::uint32_t at = 0; at < file.text.size(); ++at) {
            if (file.text[at] == '\n') line_starts.push_back(at + 1);
        }
        const auto text = std::string_view{file.text};
        auto open = std::vector<const lowered_range*>{};
        for (const auto& range : file.map) {
            while (!open.empty() && open.back()->end <= range.begin) open.pop_back();
            open.push_back(&range);
            if (range.node.kind != node_kind::last_use) continue;
            // `cpp2::move(*this).x` moves a member through its object, which no name holds.
            if (text.substr(range.begin, range.end - range.begin).starts_with("cpp2::move(*this)")) continue;
            sites.push_back({range.node, range.begin, range.end, line(range.begin), {}});
            sites.back().call_argument = whole_argument(open, range.node);
        }
        std::ranges::sort(sites, {}, &site::begin);
    }

    // Whether the innermost Cpp2 node that `open`, the output ranges around
    // `name`'s, makes `name` part of is a call, or the member `x.f` of a call.
    static auto whole_argument(const std::vector<const lowered_range*>& open, const cpp2_ref& name) -> bool {
        auto inner = name;
        auto member = false;
        for (auto at = open.rbegin(); at != open.rend(); ++at) {
            const auto& node = (*at)->node;
            const auto contains = node.file == inner.file && node.span.begin <= inner.span.begin &&
                inner.span.end <= node.span.end && node.span != inner.span;
            if (!contains) continue;
            if (node.kind == node_kind::call) return true;
            if (node.kind != node_kind::member || member) return false;
            member = true;
            inner = node;
        }
        return false;
    }

    [[nodiscard]] auto line(std::uint32_t offset) const -> std::uint32_t {
        return static_cast<std::uint32_t>(std::ranges::upper_bound(line_starts, offset) - line_starts.begin());
    }

    [[nodiscard]] auto at(std::uint32_t offset) -> site* {
        auto found = std::ranges::upper_bound(sites, offset, {}, &site::begin);
        while (found != sites.begin()) {
            --found;
            if (offset < found->end) return &*found;
        }
        return nullptr;
    }
};

class analysis final {
public:
    analysis(ASTContext& context, Sema& sema, const lowered_unit& lowered)
        : context_{context}, sources_{context.getSourceManager()}, lowered_{lowered},
          oracle_{context, sema, [this](const Expr* value) { return last_use_name(value) != nullptr; }} {
        files_.emplace_back(lowered.main);
        for (const auto& header : lowered.headers) files_.emplace_back(header);
    }

    auto run(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& errors, const decisions& current,
             bool move_only_to_known_callees, std::vector<decided_site>& added) -> decisions {
        auto next = current;
        move_only_ = move_only_to_known_callees;
        decide_mutable(errors, next);
        if (std::ranges::none_of(files_, [](const file_sites& file) { return !file.sites.empty(); })) return next;
        // The traversal, and the parent map with it, covers the declarations of the unit's files.
        auto* unit = context_.getTranslationUnitDecl();
        auto scope = std::vector<Decl*>{};
        for (auto* declaration : unit->decls()) {
            if (file_of(sources_.getExpansionLoc(declaration->getLocation()))) scope.push_back(declaration);
        }
        const auto saved = context_.getTraversalScope().vec();
        context_.setTraversalScope(scope);
        auto finder = use_finder{*this};
        for (auto* declaration : scope) finder.TraverseDecl(declaration);
        auto error_lines = std::set<std::pair<std::uint32_t, std::uint32_t>>{};
        for (const auto& [file, offset] : errors) {
            if (file < files_.size()) error_lines.emplace(file, files_[file].line(offset));
        }
        // An error on a line where a call is decided is taken to be that call's.
        auto decided = std::vector<std::vector<std::optional<decided_site>>>{};
        for (std::uint32_t file = 0; file < files_.size(); ++file) {
            auto& own = decided.emplace_back();
            for (const auto& value : files_[file].sites) {
                own.push_back(decide_site(value));
                if (!own.back() && move_only_to_known_callees) own.back() = decide_argument(value);
                if (own.back()) error_lines.erase({file, value.line});
            }
        }
        for (std::uint32_t file = 0; file < files_.size(); ++file) {
            for (std::size_t index = 0; index < files_[file].sites.size(); ++index) {
                const auto& value = files_[file].sites[index];
                auto& verdict = decided[file][index];
                if (!verdict && error_lines.contains({file, value.line}) &&
                    std::ranges::all_of(value.uses, &argument_fate::dependent)) {
                    verdict = decided_site{value.node, true,
                                           value.uses.empty() ? "no use on a line with an error"
                                                              : "only dependent uses on a line with an error"};
                }
                if (verdict) {
                    next.unmove(value.node);
                    added.push_back(std::move(*verdict));
                }
            }
        }
        context_.setTraversalScope(saved);
        return next;
    }

private:
    // A function expression lowered without `mutable` (`lowered_file::assumed_const`)
    // that holds an error, the innermost such around it, is `mutable` next
    // round: as a call of a member that is not `const` on a capture, a
    // subscript or a range `for` without a `const` overload, a capture of
    // class type without a `const` call operator, a capture bound to a
    // non-const lvalue reference, or a use of what such a call returned. All
    // are decided from this one parse; an error that `mutable` does not fix
    // is reported by the next. A lambda that captures one and calls it may
    // then fail as const in turn, and is decided by a later round.
    auto decide_mutable(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& errors, decisions& next)
        -> void {
        for (const auto& [file, offset] : errors) {
            if (file >= files_.size()) continue;
            const auto& lambdas = files_[file].assumed_const;
            const std::pair<cpp2_ref, std::uint32_t>* innermost = nullptr;
            for (auto at = lambdas.begin(); at != lambdas.end() && at->first <= offset; ++at) {
                if (offset < at->second.second) innermost = &at->second;
            }
            if (innermost) next.make_mutable(innermost->first);
        }
    }

    class use_finder final : public RecursiveASTVisitor<use_finder> {
    public:
        explicit use_finder(analysis& owner) : owner_{owner} {}

        [[nodiscard]] auto shouldVisitTemplateInstantiations() const -> bool { return true; }
        [[nodiscard]] auto shouldVisitImplicitCode() const -> bool { return true; }

        // A generic lambda's specializations, which the traversal of the lambda omits.
        auto TraverseLambdaExpr(LambdaExpr* lambda) -> bool {
            const auto ok = RecursiveASTVisitor::TraverseLambdaExpr(lambda);
            if (auto* pattern = lambda->getDependentCallOperator()) {
                for (auto* specialization : pattern->specializations()) TraverseDecl(specialization);
            }
            return ok;
        }

        auto VisitDeclRefExpr(DeclRefExpr* reference) -> bool {
            if (!seen_.insert(reference).second) return true;
            if (auto* found = owner_.site_of(reference)) {
                owner_.ask_ = owner_.move_only_ && found->call_argument;
                owner_.site_ = found;
                if (auto use = owner_.classify(reference)) found->uses.push_back(std::move(*use));
            }
            return true;
        }

    private:
        analysis& owner_;
        std::set<const DeclRefExpr*> seen_;
    };

    // The unit's file that `location` is in: 0 for the translated file, n for header n - 1.
    auto file_of(SourceLocation location) -> std::optional<std::uint32_t> {
        if (location.isInvalid()) return std::nullopt;
        const auto file = sources_.getFileID(location);
        if (file == sources_.getMainFileID()) return 0;
        if (lowered_.headers.empty()) return std::nullopt;
        const auto [at, inserted] = headers_.try_emplace(file, std::nullopt);
        if (!inserted) return at->second;
        const auto entry = sources_.getFileEntryRefForID(file);
        if (!entry) return std::nullopt;
        for (std::size_t index = 0; index < lowered_.headers.size(); ++index) {
            const auto header = sources_.getFileManager().getOptionalFileRef(lowered_.headers[index].path);
            if (header && &header->getFileEntry() == &entry->getFileEntry()) {
                at->second = static_cast<std::uint32_t>(index + 1);
                break;
            }
        }
        return at->second;
    }

    // The site whose moved name `reference` is, where it is spelled.
    auto site_of(const DeclRefExpr* reference) -> site* {
        if (!isa<VarDecl, BindingDecl>(reference->getDecl())) return nullptr;
        const auto spelling = sources_.getSpellingLoc(reference->getLocation());
        const auto file = file_of(spelling);
        return file ? files_[*file].at(sources_.getFileOffset(spelling)) : nullptr;
    }

    // `value`, the operand of a move, when it names a last use's variable.
    auto last_use_name(const Expr* value) -> site* {
        value = idioms::strip(value);
        // A let-else name's `x.value()`, whose site's text is the whole call.
        if (const auto* call = dyn_cast_or_null<CXXMemberCallExpr>(value); call && call->getNumArgs() == 0) {
            const auto* member = dyn_cast<MemberExpr>(call->getCallee()->IgnoreParens());
            const auto* reference = member ? dyn_cast<DeclRefExpr>(idioms::strip(member->getBase())) : nullptr;
            auto* found = reference ? site_of(reference) : nullptr;
            const auto end = sources_.getSpellingLoc(call->getEndLoc());
            if (!found || end.isInvalid()) return nullptr;
            const auto offset = sources_.getFileOffset(end);
            return found->begin <= offset && offset < found->end ? found : nullptr;
        }
        const auto* reference = dyn_cast_or_null<DeclRefExpr>(value);
        return reference ? site_of(reference) : nullptr;
    }

    auto parent(const Stmt* value, const Decl** declaration = nullptr) -> const Stmt* {
        const auto parents = context_.getParents(*value);
        if (parents.empty()) return nullptr;
        if (declaration) *declaration = parents[0].get<Decl>();
        return parents[0].get<Stmt>();
    }

    // The function whose body holds `value`: a lambda's call operator inside a lambda.
    auto enclosing_function(const Stmt* value) -> const FunctionDecl* {
        auto node = DynTypedNode::create(*value);
        while (true) {
            const auto parents = context_.getParents(node);
            if (parents.empty()) return nullptr;
            if (const auto* function = parents[0].get<FunctionDecl>()) return function;
            if (const auto* lambda = parents[0].get<LambdaExpr>()) return lambda->getCallOperator();
            node = parents[0];
        }
    }

    // What the use `reference` of a last use's name tells, or none when it is
    // not evaluated (`decltype(x)` in `CPP2_FORWARD(x)`).
    auto classify(const DeclRefExpr* reference) -> std::optional<argument_fate> {
        const Expr* current = reference;
        const auto other = [](std::string reason) {
            return argument_fate{.binding = argument_binding::other, .reason = std::move(reason)};
        };
        while (true) {
            const Decl* declaration = nullptr;
            const auto* above = parent(current, &declaration);
            if (!above) {
                if (!declaration) return std::nullopt;
                return other("initializes a declaration");
            }
            // An item of a braced initializer of a variable that no constructor
            // accepts, `h: two = (a, b);`: the constructor it would call unmoved.
            if (const auto* list = dyn_cast<InitListExpr>(above); list && list->getType()->isVoidType()) {
                const Decl* holder = nullptr;
                const auto* recovery = dyn_cast_or_null<RecoveryExpr>(parent(list));
                if (recovery && !parent(recovery, &holder)) {
                    const auto* variable = dyn_cast_or_null<VarDecl>(holder);
                    const auto items = llvm::ArrayRef<const Expr*>{list->getInits(), list->getNumInits()};
                    const auto found = std::ranges::find(items, current);
                    if (variable && found != items.end()) {
                        if (auto constructed = oracle_.construct(variable->getType(), items,
                                                                 static_cast<unsigned>(found - items.begin()),
                                                                 enclosing_function(recovery))) {
                            return *constructed;
                        }
                    }
                }
            }
            if (isa<ImplicitCastExpr, ParenExpr, MaterializeTemporaryExpr, CXXBindTemporaryExpr, ExprWithCleanups,
                    ConstantExpr, CXXFunctionalCastExpr, InitListExpr>(above)) {
                current = cast<Expr>(above);
                continue;
            }
            if (const auto* call = dyn_cast<CallExpr>(above)) {
                if (idioms::strip(call->getCallee()) == idioms::strip(current)) return other("callee");
                unsigned index = 0;
                while (index < call->getNumArgs() && call->getArg(index) != current) ++index;
                if (index == call->getNumArgs()) return other("not an argument");
                const auto* function = call->getDirectCallee();
                if (!function) {
                    if (call->isTypeDependent()) return argument_fate{.dependent = true, .reason = "dependent"};
                    return other("indirect call");
                }
                if (is_move_helper(function)) {
                    current = call;
                    continue;
                }
                if (is_ufcs_member(function, "ufcs_function")) return ufcs_object(call);
                if (is_ufcs_member(function, "ufcs_receiver")) {
                    const auto position = static_cast<int>(index) - 1;
                    return argument(oracle_.ufcs(call, position, enclosing_function(call)), call, position);
                }
                if (function->isInvalidDecl() || function->isDeleted()) {
                    if (auto fate = oracle_.requery_call(call, index, enclosing_function(call))) return *fate;
                }
                auto position = index;
                const auto* operator_call = dyn_cast<CXXOperatorCallExpr>(call);
                if (operator_call && isa<CXXMethodDecl>(function) && !cast<CXXMethodDecl>(function)->isStatic()) {
                    if (index == 0) return other("object");
                    position = index - 1;
                }
                // An operator's operand is not a call argument, unless the operator is `()`.
                auto result = oracle_.parameter(function, position);
                if (operator_call && operator_call->getOperator() != OO_Call) return result;
                return argument(std::move(result), call, static_cast<int>(position));
            }
            if (const auto* construct = dyn_cast<CXXConstructExpr>(above)) {
                // The initialization of a by-value parameter: the call's argument.
                if (move_only_ && initializes_argument(construct)) {
                    current = construct;
                    continue;
                }
                unsigned index = 0;
                while (index < construct->getNumArgs() && construct->getArg(index) != current) ++index;
                auto result = oracle_.parameter(construct->getConstructor(), index);
                // `T(x)` and `new<T>(x)` call a constructor; `:T = x`, `T{x}`, and a
                // member's initializer initialize.
                result.call_argument = !construct->isListInitialization() && explicit_construction(construct);
                if (ask_ && result.call_argument && !result.ill_formed && index < construct->getNumArgs() &&
                    !construct->isTypeDependent()) {
                    const auto takes = oracle_.construct_takes_unmoved(construct, index, enclosing_function(construct));
                    result.binds_unmoved = takes && !*takes;
                }
                return result;
            }
            if (const auto* member = dyn_cast<MemberExpr>(above)) {
                // A let-else name's `x.value()`: the last use is the whole call.
                const auto* call = dyn_cast_or_null<CXXMemberCallExpr>(parent(member));
                if (call && call->getNumArgs() == 0 && within_site(call)) {
                    current = call;
                    continue;
                }
                return other("object");
            }
            if (const auto* recovery = dyn_cast<RecoveryExpr>(above)) {
                const auto parts = recovery->subExpressions();
                const auto found = std::ranges::find(parts, current);
                const auto at = static_cast<int>(found - parts.begin());
                if (found == parts.end()) {
                    return argument_fate{.ill_formed = true, .binding = argument_binding::unknown,
                                         .reason = "in a failed expression"};
                }
                if (auto constructed = oracle_.construct(recovery->getType(), parts, static_cast<unsigned>(at),
                                                         enclosing_function(recovery))) {
                    return *constructed;
                }
                return oracle_.requery(parts, at - 1, enclosing_function(recovery));
            }
            if (isa<CXXUnresolvedConstructExpr, ParenListExpr, UnresolvedMemberExpr, CXXDependentScopeMemberExpr>(above) ||
                (isa<Expr>(above) && cast<Expr>(above)->isTypeDependent())) {
                return argument_fate{.dependent = true, .reason = "dependent"};
            }
            return other(std::string{"in "} + above->getStmtClassName());
        }
    }

    // Whether `value` ends within the text of the site being classified.
    auto within_site(const Expr* value) -> bool {
        const auto end = sources_.getSpellingLoc(value->getEndLoc());
        if (site_ == nullptr || end.isInvalid() || !file_of(end)) return false;
        const auto offset = sources_.getFileOffset(end);
        return site_->begin <= offset && offset < site_->end;
    }

    // The object of a UFCS call, `inner` being its `ufcs_function` call: the
    // fate the receiver's call gives it.
    auto ufcs_object(const CallExpr* inner) -> argument_fate {
        const Expr* current = inner;
        while (true) {
            const auto* above = parent(current);
            if (!above) break;
            if (const auto* outer = dyn_cast<CallExpr>(above);
                outer && is_ufcs_member(outer->getDirectCallee(), "ufcs_receiver")) {
                return argument(oracle_.ufcs(outer, -1, enclosing_function(outer)), outer, -1);
            }
            if (const auto* recovery = dyn_cast<RecoveryExpr>(above)) {
                return oracle_.requery(recovery->subExpressions(), -1, enclosing_function(recovery));
            }
            if (!isa<Expr>(above)) break;
            current = cast<Expr>(above);
        }
        return {.binding = argument_binding::other, .reason = "UFCS call not found"};
    }

    // Whether `construct` is written as a construction, `T(x, y)`, `T(x)` or `new T(x)`.
    auto explicit_construction(const CXXConstructExpr* construct) -> bool {
        if (isa<CXXTemporaryObjectExpr>(construct)) return true;
        const Stmt* value = construct;
        while (true) {
            const auto* above = parent(value);
            if (!above) return false;
            if (!isa<ImplicitCastExpr, MaterializeTemporaryExpr, CXXBindTemporaryExpr>(above)) {
                return isa<CXXFunctionalCastExpr, CXXNewExpr>(above);
            }
            value = above;
        }
    }

    // Whether `construct` initializes a parameter from an argument of the call above it.
    auto initializes_argument(const CXXConstructExpr* construct) -> bool {
        if (isa<CXXTemporaryObjectExpr>(construct)) return false;
        const Stmt* value = construct;
        while (true) {
            const auto* above = parent(value);
            if (!above) return false;
            if (!isa<ImplicitCastExpr, MaterializeTemporaryExpr, CXXBindTemporaryExpr>(above)) {
                return isa<CallExpr, CXXConstructExpr>(above);
            }
            value = above;
        }
    }

    // `fate`, of argument `index` of the call `call` (-1 for a UFCS call's
    // object), as a call argument; under `move-only-to-known-callees`, with
    // what the call does unmoved when it is well-formed.
    auto argument(argument_fate fate, const CallExpr* call, int index) -> argument_fate {
        fate.call_argument = true;
        if (ask_ && !fate.ill_formed && !fate.dependent && !call->isTypeDependent()) {
            const auto takes = oracle_.takes_unmoved(call, index, enclosing_function(call));
            fate.binds_unmoved = takes && !*takes;
        }
        return fate;
    }

    // Policy M, from the uses of `value`: whether it is kept unmoved next round, and why.
    static auto decide_site(const site& value) -> std::optional<decided_site> {
        for (const auto& use : value.uses) {
            if (use.ill_formed && use.binding == argument_binding::lvalue_reference) {
                return decided_site{value.node, false, use.reason};
            }
        }
        for (const auto& use : value.uses) {
            if (use.ill_formed && use.binding == argument_binding::unknown) {
                return decided_site{value.node, true, use.reason};
            }
        }
        return std::nullopt;
    }

    // Experiment `move-only-to-known-callees`: a last use that is an argument
    // of a well-formed call that, in some context, binds it neither by value
    // nor by rvalue reference with its last uses unmoved, is kept unmoved.
    static auto decide_argument(const site& value) -> std::optional<decided_site> {
        for (const auto& use : value.uses) {
            if (use.call_argument && use.binds_unmoved) {
                return decided_site{value.node, false, "move-only-to-known-callees: " + use.reason};
            }
        }
        return std::nullopt;
    }

    ASTContext& context_;
    const SourceManager& sources_;
    const lowered_unit& lowered_;
    std::vector<file_sites> files_;
    std::map<FileID, std::optional<std::uint32_t>> headers_;
    call_oracle oracle_;
    bool move_only_ = false;
    // Whether the call of the use being classified is asked about with it unmoved.
    bool ask_ = false;
    // The site of the use being classified.
    const site* site_ = nullptr;
};

}

auto decide(ASTContext& context, Sema& sema, const lowered_unit& lowered,
            const std::vector<std::pair<std::uint32_t, std::uint32_t>>& errors, const decisions& current,
            bool move_only_to_known_callees, std::vector<decided_site>& sites) -> decisions {
    return analysis{context, sema, lowered}.run(errors, current, move_only_to_known_callees, sites);
}

auto compile_decided(const clang_session& session, const std::string& path,
                     const std::function<lowered_input(const decisions&)>& lower, const compile_options& options)
    -> decided_translation {
    auto result = decided_translation{};
    for (;;) {
        const auto input = lower(result.decided);
        auto round = options;
        round.decided = &result.decided;
        result.compiled = compile_lowered(session, input.lowered, path, input.files, round);
        ++result.rounds;
        result.sites.insert(result.sites.end(), result.compiled.sites.begin(), result.compiled.sites.end());
        if (!result.compiled.next || result.decided.at_bound()) break;
        result.decided = std::move(*result.compiled.next);
        if (result.rounds + 1 == max_rounds) result.decided.reach_bound();
    }
    if (result.decided.at_bound()) {
        result.compiled.diagnostics.push_back(
            {.code = "decision-round-bound", .severity = diagnostic_severity::warning,
             .message = "the decision round reached its bound of " + std::to_string(max_rounds) +
                 " parses: every last use is unmoved and every function "
                 "expression whose body may change a capture is mutable"});
    }
    return result;
}

}
