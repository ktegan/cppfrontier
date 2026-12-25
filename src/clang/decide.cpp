#include "decide.hpp"

#include "diag.hpp"
#include "idioms.hpp"
#include "oracle.hpp"
#include "unit_sources.hpp"

#include <clang/AST/ParentMapContext.h>
#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Lex/Lexer.h>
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
    // The first use that is copied.
    const DeclRefExpr* copied = nullptr;
    // That use is the receiver of a UFCS call.
    bool receiver = false;
};

// The last uses of one lowered file, by offset, and its lines.
struct file_sites final {
    std::vector<site> sites;
    std::vector<std::uint32_t> line_starts;
    // The function expressions lowered without `mutable` that a use of a
    // capture may need to be, with where their lambdas end, by where they begin.
    std::map<std::uint32_t, std::pair<cpp2_ref, std::uint32_t>> assumed_const;

    // Those that `file` moves, or, with `unmoved`, keeps unmoved.
    file_sites(const lowered_file& file, bool unmoved) {
        for (const auto& lambda : file.assumed_const) {
            for (const auto* range : file.ranges_of(lambda)) {
                assumed_const.try_emplace(range->begin, lambda, range->end);
            }
        }
        line_starts.push_back(0);
        for (std::uint32_t at = 0; at < file.text.size(); ++at) {
            if (file.text[at] == '\n') line_starts.push_back(at + 1);
        }
        for (const auto& range : file.map) {
            if (range.node.kind != node_kind::last_use || (range.note_as<unmoved_note>() != nullptr) != unmoved) continue;
            // No name holds a member moved through its object.
            if (const auto* use = range.note_as<last_use_note>(); use != nullptr && use->through_this) continue;
            sites.push_back({range.node, range.begin, range.end, line(range.begin), {}, nullptr, false});
        }
        std::ranges::sort(sites, {}, &site::begin);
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
    // Of the last uses that the unit moves, or, with `unmoved`, keeps unmoved.
    analysis(ASTContext& context, Sema& sema, const lowered_unit& lowered, bool unmoved = false)
        : context_{context}, lowered_{lowered}, sources_{context.getSourceManager()}, unit_{sources_, lowered},
          oracle_{context, sema, [this](const Expr* value) { return last_use_name(value) != nullptr; }} {
        files_.emplace_back(lowered.main, unmoved);
        for (const auto& header : lowered.headers) files_.emplace_back(header, unmoved);
    }

    auto run(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& errors, const decisions& current,
             std::vector<decided_site>& added) -> decisions {
        auto next = current;
        decide_mutable(errors, next);
        if (std::ranges::none_of(files_, [](const file_sites& file) { return !file.sites.empty(); })) return next;
        find_uses();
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
        return next;
    }

    // The last uses kept unmoved that are copied: those to move again in
    // another round, or none, when those that failed so again are reported.
    // Then the parse is final, and reports each `move x` that copies.
    auto copies(const decisions* current) -> std::optional<decisions> {
        find_uses();
        auto next = current != nullptr ? *current : decisions{};
        auto failed = std::vector<const site*>{};
        for (const auto& file : files_) {
            for (const auto& value : file.sites) {
                if (value.copied == nullptr) continue;
                if (next.retried(value.node)) failed.push_back(&value);
                else next.retry(value.node);
            }
        }
        if (current != nullptr && next != *current) return next;
        for (const auto* value : failed) report_last_use(*value->copied, value->receiver);
        for (const auto* moved : copying_moves_) report_move(*moved);
        return std::nullopt;
    }

private:
    // Classifies the uses in the unit's files, whose declarations the
    // traversal covers, and the parent map with it.
    auto find_uses() -> void {
        auto scope = std::vector<Decl*>{};
        for (auto* declaration : context_.getTranslationUnitDecl()->decls()) {
            if (file_of(sources_.getExpansionLoc(declaration->getLocation()))) scope.push_back(declaration);
        }
        const auto saved = context_.getTraversalScope().vec();
        context_.setTraversalScope(scope);
        auto finder = use_finder{*this};
        for (auto* declaration : scope) finder.TraverseDecl(declaration);
        context_.setTraversalScope(saved);
    }

    auto report_last_use(const DeclRefExpr& use, bool receiver) -> void {
        static constexpr char message[] =
            "cpp2:%3: this is the last use of '%0', which moves it, but %1 can only be copied here - write "
            "%select{'copy %0'|the call as 'f(copy %0)'}2 to copy it";
        auto& diagnostics = context_.getDiagnostics();
        diagnostics.Report(use.getLocation(), diagnostics.getCustomDiagID(DiagnosticsEngine::Error, message))
            << use.getDecl()->getName() << use.getType().getNonReferenceType().getUnqualifiedType()
            << (receiver ? 1 : 0) << llvm::StringRef{last_use_copied_code};
    }

    auto report_move(const CallExpr& move) -> void {
        static constexpr char message[] =
            "cpp2:%3: 'move %0' copies '%0', %select{since %1 has no move constructor|which is const here}2 - "
            "write 'copy %0' if a copy is meant";
        const auto* moved = move.getArg(0);
        const auto type = moved->getType().getNonReferenceType();
        const auto name = Lexer::getSourceText(CharSourceRange::getTokenRange(moved->getSourceRange()), sources_,
                                               context_.getLangOpts());
        auto& diagnostics = context_.getDiagnostics();
        diagnostics.Report(move.getBeginLoc(), diagnostics.getCustomDiagID(DiagnosticsEngine::Warning, message))
            << name << type.getUnqualifiedType() << (type.isConstQualified() ? 1 : 0) << llvm::StringRef{move_copies_code};
    }

    // Whether `call`, outside template instantiations, is a `move x` as written.
    auto is_written_move(const CallExpr* call) -> bool {
        const auto* function = call->getDirectCallee();
        if (!function || !function->getIdentifier() || function->getName() != "move" || call->getNumArgs() != 1) return false;
        const auto at = sources_.getSpellingLoc(call->getBeginLoc());
        const auto file = file_of(at);
        if (!file) return false;
        const auto& text = *file == 0 ? lowered_.main : lowered_.headers[*file - 1];
        const auto offset = sources_.getFileOffset(at);
        const auto* range = text.innermost(offset, [](const lowered_range& each) { return each.note_as<move_note>() != nullptr; });
        if (range == nullptr || range->begin != offset) return false;
        for (const DeclContext* scope = enclosing_function(call); scope; scope = scope->getParent()) {
            const auto* holder = dyn_cast<FunctionDecl>(scope);
            if ((holder && holder->isTemplateInstantiation()) || isa<ClassTemplateSpecializationDecl>(scope)) return false;
        }
        return true;
    }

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
                owner_.site_ = found;
                if (auto use = owner_.classify(reference)) {
                    if (use->copies && found->copied == nullptr) {
                        found->copied = reference;
                        found->receiver = use->receiver;
                    }
                    found->uses.push_back(std::move(*use));
                }
            }
            return true;
        }

        auto VisitCallExpr(CallExpr* call) -> bool {
            if (!owner_.is_written_move(call) || !seen_.insert(call).second) return true;
            owner_.site_ = nullptr;
            const auto use = owner_.classify(call);
            if (use && use->copies) owner_.copying_moves_.insert(call);
            return true;
        }

        // An item of a list, whose parent is the list as written, is found here.
        auto VisitCXXConstructExpr(CXXConstructExpr* construct) -> bool {
            if (!copies_object(construct->getConstructor())) return true;
            const auto* value = construct->getArg(0)->IgnoreParenImpCasts();
            if (const auto* reference = dyn_cast<DeclRefExpr>(value)) {
                auto* found = owner_.site_of(reference);
                if (found && found->copied == nullptr) found->copied = reference;
            }
            const auto* call = dyn_cast<CallExpr>(value);
            if (call && owner_.is_written_move(call)) owner_.copying_moves_.insert(call);
            return true;
        }

    private:
        analysis& owner_;
        std::set<const Expr*> seen_;
    };

    // The unit's file that `location` is in.
    auto file_of(SourceLocation location) -> std::optional<std::uint32_t> {
        return unit_.file_of(sources_.getFileID(location));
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
        // A deferred local's `x.value()`, whose site's text is the whole call.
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

    static auto copyable(QualType type) -> bool {
        const auto* record = type.getNonReferenceType()->getAsCXXRecordDecl();
        if (record == nullptr || !record->hasDefinition()) return true;
        if (record->needsImplicitCopyConstructor()) return !record->defaultedCopyConstructorIsDeleted();
        return std::ranges::any_of(record->ctors(), [](const CXXConstructorDecl* each) {
            return each->isCopyConstructor() && !each->isDeleted();
        });
    }

    // What the use `value` of a last use's name, or a `move x`, tells, or none
    // when it is not evaluated (`decltype(x)` in `CPP2_FORWARD(x)`).
    auto classify(const Expr* value) -> std::optional<argument_fate> {
        const Expr* current = value;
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
                    return oracle_.ufcs(call, static_cast<int>(index) - 1, enclosing_function(call));
                }
                if (function->isInvalidDecl() || function->isDeleted()) {
                    if (auto fate = oracle_.requery_call(call, index, enclosing_function(call))) return *fate;
                }
                auto position = index;
                if (isa<CXXOperatorCallExpr>(call) && isa<CXXMethodDecl>(function) &&
                    !cast<CXXMethodDecl>(function)->isStatic()) {
                    if (index == 0) return other("object");
                    position = index - 1;
                }
                return oracle_.parameter(function, position);
            }
            if (const auto* construct = dyn_cast<CXXConstructExpr>(above)) {
                unsigned index = 0;
                while (index < construct->getNumArgs() && construct->getArg(index) != current) ++index;
                return oracle_.parameter(construct->getConstructor(), index);
            }
            if (const auto* member = dyn_cast<MemberExpr>(above)) {
                // A deferred local's `x.value()`: the last use is the whole call.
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
                // A construction whose type is lost, `std::span(x)`, which
                // begins before its first argument, or `box{x}`, is tried unmoved.
                if (recovery->getType()->isDependentType() && copyable(value->getType()) &&
                    (isa<InitListExpr>(current) || recovery->getBeginLoc() != parts.front()->getBeginLoc())) {
                    return argument_fate{.ill_formed = true, .binding = argument_binding::lvalue_reference,
                                         .reason = "in a failed construction"};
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
                auto fate = oracle_.ufcs(outer, -1, enclosing_function(outer));
                fate.receiver = true;
                return fate;
            }
            if (const auto* recovery = dyn_cast<RecoveryExpr>(above)) {
                return oracle_.requery(recovery->subExpressions(), -1, enclosing_function(recovery));
            }
            if (!isa<Expr>(above)) break;
            current = cast<Expr>(above);
        }
        return {.binding = argument_binding::other, .reason = "UFCS call not found"};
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

    ASTContext& context_;
    const lowered_unit& lowered_;
    const SourceManager& sources_;
    unit_sources unit_;
    std::vector<file_sites> files_;
    call_oracle oracle_;
    // The site of the use being classified.
    const site* site_ = nullptr;
    std::set<const CallExpr*> copying_moves_;
};

}

auto decide(ASTContext& context, Sema& sema, const lowered_unit& lowered,
            const std::vector<std::pair<std::uint32_t, std::uint32_t>>& errors, const decisions& current,
            std::vector<decided_site>& sites) -> decisions {
    return analysis{context, sema, lowered}.run(errors, current, sites);
}

auto report_copies(ASTContext& context, Sema& sema, const lowered_unit& lowered, const decisions* current)
    -> std::optional<decisions> {
    const auto noted = [](const lowered_file& file) {
        return std::ranges::any_of(file.map, [](const lowered_range& range) {
            return range.note_as<unmoved_note>() != nullptr || range.note_as<move_note>() != nullptr;
        });
    };
    if (context.getDiagnostics().hasErrorOccurred() || (current != nullptr && current->at_bound()) ||
        (!noted(lowered.main) && std::ranges::none_of(lowered.headers, noted))) {
        return std::nullopt;
    }
    return analysis{context, sema, lowered, true}.copies(current);
}

}
