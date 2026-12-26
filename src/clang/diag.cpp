#include "diag.hpp"

#include "declared_noexcept.hpp"
#include "delete_through_base.hpp"
#include "trait_phrasing.hpp"
#include "type_printer.hpp"
#include "type_shape.hpp"
#include "unknown_holder.hpp"

#include <cppfrontier/token.hpp>

#include <clang/AST/ASTDiagnostic.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/Expr.h>
#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Basic/DiagnosticParse.h>
#include <clang/Basic/DiagnosticSema.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Basic/TokenKinds.h>
#include <clang/Sema/Overload.h>
#include <clang/Sema/Sema.h>
#include <llvm/ADT/SmallString.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <span>

namespace cppfrontier {

using namespace clang;

namespace {

// Formats a diagnostic argument as Clang does, but a type as Cpp2 spells it.
void cpp2_argument(DiagnosticsEngine::ArgumentKind kind, intptr_t value, StringRef modifier, StringRef argument,
                   ArrayRef<DiagnosticsEngine::ArgumentValue> previous, SmallVectorImpl<char>& output,
                   void* cookie, ArrayRef<intptr_t> types) {
    auto& context = *static_cast<ASTContext*>(cookie);
    // `%diff{$ to $|...}` asks for each type in turn, which is printed without a template diff.
    if (kind == DiagnosticsEngine::ak_qualtype_pair) {
        auto& pair = *reinterpret_cast<TemplateDiffTypes*>(value);
        pair.TemplateDiffUsed = false;
        if (pair.PrintTree) return;
        value = pair.PrintFromType ? pair.FromType : pair.ToType;
        kind = DiagnosticsEngine::ak_qualtype;
        modifier = {};
        argument = {};
    }
    if (kind == DiagnosticsEngine::ak_qualtype && modifier.empty() && argument.empty()) {
        const auto text = "'" + cpp2_type_name(QualType::getFromOpaquePtr(reinterpret_cast<void*>(value)), context) + "'";
        output.append(text.begin(), text.end());
        return;
    }
    FormatASTNodeDiagnosticArgument(kind, value, modifier, argument, previous, output, cookie, types);
}

// Whether `location` is in the main file, or in a preamble's part of it,
// which is a file of its own.
auto in_main_file(const SourceManager& sources, SourceLocation location) -> bool {
    if (sources.isInMainFile(location)) return true;
    const auto preamble = sources.getPreambleFileID();
    return preamble.isValid() && location.isValid() && sources.getFileID(sources.getExpansionLoc(location)) == preamble;
}

auto main_offset(const SourceManager& sources, SourceLocation location) -> std::optional<std::uint32_t> {
    if (location.isInvalid()) return std::nullopt;
    // A macro argument, such as the function name of CPP2_UFCS(f), is spelled in the main file.
    if (const auto spelling = sources.getSpellingLoc(location); in_main_file(sources, spelling)) {
        return sources.getFileOffset(spelling);
    }
    if (const auto expansion = sources.getExpansionLoc(location); in_main_file(sources, expansion)) {
        return sources.getFileOffset(expansion);
    }
    return std::nullopt;
}

// The offset of `location` in `file`, a lowered header, as main_offset's in the main file.
auto header_offset(const SourceManager& sources, SourceLocation location, FileID file) -> std::optional<std::uint32_t> {
    if (location.isInvalid()) return std::nullopt;
    for (const auto at : {sources.getSpellingLoc(location), sources.getExpansionLoc(location)}) {
        if (sources.getFileID(at) == file) return sources.getFileOffset(at);
    }
    return std::nullopt;
}

// A qualified name without template arguments, `cpp2::impl::` as `cpp2::`.
auto without_angles(std::string name) -> std::string {
    for (auto at = name.find("cpp2::impl::"); at != std::string::npos; at = name.find("cpp2::impl::")) {
        name.replace(at, 12, "cpp2::");
    }
    auto result = std::string{};
    auto depth = 0;
    for (std::size_t at = 0; at < name.size(); ++at) {
        // `operator<` and the like are names, not argument lists.
        if (name.compare(at, 8, "operator") == 0) {
            const auto end = name.find('(', at + 8);
            const auto length = (end == std::string::npos ? name.size() : end + 2) - at;
            if (depth == 0) result += name.substr(at, length);
            at += length - 1;
            continue;
        }
        if (name[at] == '<') ++depth;
        else if (name[at] == '>') --depth;
        else if (depth == 0) result += name[at];
    }
    return result;
}

auto type_list(ArrayRef<TemplateArgument> arguments, const ASTContext& context) -> std::vector<std::string> {
    auto result = std::vector<std::string>{};
    for (const auto& value : arguments) {
        if (value.getKind() == TemplateArgument::Pack) {
            for (auto&& element : type_list(value.pack_elements(), context)) result.push_back(std::move(element));
        }
        else {
            result.push_back(cpp2_template_arguments(value, context));
        }
    }
    return result;
}

auto joined(const std::vector<std::string>& values) -> std::string {
    auto text = std::string{};
    for (const auto& value : values) text += (text.empty() ? "" : ", ") + value;
    return text;
}

// The call whose callee is at a main-file offset, and its arguments, in an
// instantiation too; a call that failed overload resolution is a RecoveryExpr.
class call_finder final : public RecursiveASTVisitor<call_finder> {
public:
    call_finder(const SourceManager& sources, std::uint32_t callee) : sources_{sources}, callee_{callee} {}

    bool shouldVisitTemplateInstantiations() const { return true; }

    bool TraverseDecl(Decl* declaration) {
        if (found_ || (declaration && !isa<TranslationUnitDecl>(declaration) &&
                       !in_main_file(sources_, declaration->getLocation()))) {
            return true;
        }
        return RecursiveASTVisitor::TraverseDecl(declaration);
    }

    bool VisitCallExpr(CallExpr* call) {
        if (!found_ && call->getCallee() && main_offset(sources_, call->getCallee()->getExprLoc()) == callee_) {
            found_ = true;
            arguments_.assign(call->arg_begin(), call->arg_end());
        }
        return true;
    }

    bool VisitRecoveryExpr(RecoveryExpr* recovery) {
        const auto parts = recovery->subExpressions();
        if (!found_ && !parts.empty() && parts[0] && main_offset(sources_, parts[0]->getExprLoc()) == callee_) {
            found_ = true;
            arguments_.assign(parts.begin() + 1, parts.end());
        }
        return true;
    }

    [[nodiscard]] auto argument(unsigned index) const -> const Expr* {
        return index < arguments_.size() ? arguments_[index] : nullptr;
    }

private:
    const SourceManager& sources_;
    std::uint32_t callee_;
    bool found_ = false;
    std::vector<const Expr*> arguments_;
};

// The innermost function defined in the main file, or in the lowered header
// `header`, whose body holds `offset`.
class function_finder final : public RecursiveASTVisitor<function_finder> {
public:
    function_finder(const SourceManager& sources, std::uint32_t offset, FileID header = {})
        : sources_{sources}, offset_{offset}, header_{header} {}

    bool shouldVisitTemplateInstantiations() const { return false; }

    bool VisitFunctionDecl(FunctionDecl* function) {
        const auto* body = function->getBody();
        if (body == nullptr) return true;
        const auto begin = at(body->getBeginLoc());
        const auto end = at(body->getEndLoc());
        if (begin && end && *begin <= offset_ && offset_ <= *end &&
            (found_ == nullptr || *end - *begin < size_)) {
            found_ = function;
            size_ = *end - *begin;
        }
        return true;
    }

    [[nodiscard]] auto found() const -> const FunctionDecl* { return found_; }

private:
    const SourceManager& sources_;
    std::uint32_t offset_;
    FileID header_;
    const FunctionDecl* found_ = nullptr;
    std::uint32_t size_ = 0;

    [[nodiscard]] auto at(SourceLocation location) const -> std::optional<std::uint32_t> {
        return header_.isValid() ? header_offset(sources_, location, header_) : main_offset(sources_, location);
    }
};

// The calls of `callee` in the main file, outside unevaluated operands, by
// the offset of the callee's unqualified name.
class call_sites final : public RecursiveASTVisitor<call_sites> {
public:
    call_sites(const SourceManager& sources, const FunctionDecl* callee) : sources_{sources}, callee_{callee} {}

    bool shouldVisitTemplateInstantiations() const { return true; }

    bool TraverseDecl(Decl* declaration) {
        if (declaration && !isa<TranslationUnitDecl>(declaration) &&
            !in_main_file(sources_, declaration->getLocation())) {
            return true;
        }
        return RecursiveASTVisitor::TraverseDecl(declaration);
    }
    bool TraverseDecltypeTypeLoc(DecltypeTypeLoc) { return true; }
    bool TraverseRequiresExpr(RequiresExpr*, DataRecursionQueue* = nullptr) { return true; }
    bool TraverseUnaryExprOrTypeTraitExpr(UnaryExprOrTypeTraitExpr*, DataRecursionQueue* = nullptr) { return true; }

    bool VisitCallExpr(CallExpr* call) {
        if (call->getDirectCallee() == callee_) {
            // Where the instantiation is requested: the name, after its qualifiers.
            const auto* name = dyn_cast<DeclRefExpr>(call->getCallee()->IgnoreImplicit());
            const auto location = name != nullptr ? name->getLocation() : call->getCallee()->getExprLoc();
            if (const auto at = main_offset(sources_, location)) found_.insert(*at);
        }
        return true;
    }

    [[nodiscard]] auto found() const -> const std::set<std::uint32_t>& { return found_; }

private:
    const SourceManager& sources_;
    const FunctionDecl* callee_;
    std::set<std::uint32_t> found_;
};

// A Cpp2 position in the translated file and the range of the lowered map it comes from.
struct located final {
    source_position position;
    const lowered_range* range = nullptr;
    // The Cpp2 token there, when the output copies it.
    std::string token;
};

}

diag_translator::diag_translator(const lowered_unit& lowered)
    : lowered_{lowered}, main_{lowered.main} {
    result_.headers.resize(lowered.headers.size());
}

auto diag_translator::begin(ASTContext& context) -> void { context_ = &context; }

void diag_translator::HandleDiagnostic(DiagnosticsEngine::Level level, const Diagnostic& info) {
    DiagnosticConsumer::HandleDiagnostic(level, info);
    if (level == DiagnosticsEngine::Ignored || level == DiagnosticsEngine::Remark) return;
    auto* engine = const_cast<DiagnosticsEngine*>(info.getDiags());
    if (context_ != nullptr) engine->SetArgToStringFn(cpp2_argument, context_);
    auto report = clang_report{.level = level, .id = info.getID()};
    auto message = SmallString<256>{};
    info.FormatDiagnostic(message);
    report.message = message.str().str();
    for (unsigned index = 0; index < info.getNumArgs(); ++index) {
        auto text = std::string{};
        auto spelled = std::optional<std::string>{};
        switch (const auto kind = info.getArgKind(index)) {
        case DiagnosticsEngine::ak_std_string: text = info.getArgStdStr(index); break;
        case DiagnosticsEngine::ak_c_string: text = info.getArgCStr(index); break;
        case DiagnosticsEngine::ak_sint: text = std::to_string(info.getArgSInt(index)); break;
        case DiagnosticsEngine::ak_uint: text = std::to_string(info.getArgUInt(index)); break;
        case DiagnosticsEngine::ak_identifierinfo:
            if (const auto* identifier = info.getArgIdentifier(index)) text = identifier->getName().str();
            spelled = "'" + text + "'";
            break;
        // Not an AST node, which ConvertArgToString formats.
        case DiagnosticsEngine::ak_tokenkind: {
            const auto token = static_cast<tok::TokenKind>(info.getRawArg(index));
            const auto* spelling = tok::getPunctuatorSpelling(token);
            if (spelling == nullptr) spelling = tok::getKeywordSpelling(token);
            text = spelling != nullptr ? spelling : tok::getTokenName(token);
            break;
        }
        default: {
            if (context_ == nullptr) break;
            if (kind == DiagnosticsEngine::ak_qualtype) {
                const auto type = QualType::getFromOpaquePtr(reinterpret_cast<void*>(info.getRawArg(index)));
                if (!type.isNull() && type_shape::held_type(type) != type) report.out_types.push_back(index);
            }
            auto output = SmallString<64>{};
            engine->ConvertArgToString(kind, info.getRawArg(index), {}, {}, {}, output, {});
            text = output.str().str();
            spelled = text;
            if (text.size() >= 2 && text.front() == '\'' && text.back() == '\'') text = text.substr(1, text.size() - 2);
            break;
        }
        }
        report.spelled.push_back(spelled ? std::move(*spelled) : text);
        report.arguments.push_back(std::move(text));
    }
    if (info.hasSourceManager()) {
        const auto& sources = info.getSourceManager();
        report.offset = main_offset(sources, info.getLocation());
        if (!report.offset && info.getLocation().isValid()) {
            const auto spelling = sources.getSpellingLoc(info.getLocation());
            if (!sources_) sources_.emplace(sources, lowered_);
            if (const auto file = sources_->file_of(sources.getFileID(spelling)); file && *file > 0) {
                report.header = {*file - 1, sources.getFileOffset(spelling)};
            }
        }
        if (info.getNumRanges() > 0) report.range = main_offset(sources, info.getRange(0).getBegin());
        if (info.getLocation().isValid()) {
            const auto presumed = sources.getPresumedLoc(sources.getExpansionLoc(info.getLocation()));
            if (presumed.isValid()) {
                report.file = presumed.getFilename();
                report.line = presumed.getLine();
                report.column = presumed.getColumn();
            }
        }
        // The arguments of a class template specialization that a call failed on.
        if (report.id == diag::err_ovl_no_viable_object_call && context_ != nullptr && info.getNumArgs() > 0 &&
            info.getArgKind(0) == DiagnosticsEngine::ak_qualtype) {
            const auto type = QualType::getFromOpaquePtr(reinterpret_cast<void*>(info.getRawArg(0)));
            if (const auto* record = dyn_cast_or_null<ClassTemplateSpecializationDecl>(type->getAsCXXRecordDecl())) {
                report.function = without_angles(record->getQualifiedNameAsString());
                report.class_types = type_list(record->getTemplateArgs().asArray(), *context_);
            }
        }
        // Where a function template was instantiated: the function and its arguments.
        if (report.id == diag::note_function_template_spec_here && context_ != nullptr && info.getNumArgs() > 0 &&
            info.getArgKind(0) == DiagnosticsEngine::ak_nameddecl) {
            const auto* named = reinterpret_cast<const NamedDecl*>(info.getRawArg(0));
            if (const auto* function = dyn_cast_or_null<FunctionDecl>(named)) {
                report.function = without_angles(function->getQualifiedNameAsString());
                report.user = in_main_file(sources, function->getLocation());
                if (const auto* arguments = function->getTemplateSpecializationArgs()) {
                    report.types = type_list(arguments->asArray(), *context_);
                }
                if (const auto* owner = dyn_cast<ClassTemplateSpecializationDecl>(function->getParent())) {
                    report.class_types = type_list(owner->getTemplateArgs().asArray(), *context_);
                }
                report.instantiated = function->getNameAsString() + "<" + joined(report.types) + ">";
                report.specialization = function;
            }
        }
    }
    if (level == DiagnosticsEngine::Note) {
        ++result_.counts.clang_notes;
        if (!groups_.empty()) groups_.back().notes.push_back(std::move(report));
        return;
    }
    ++result_.counts.clang_reports;
    // Clang explains a note "because 'is_constructible_v<T, X>' evaluated to
    // false" by an error at the same place, which is part of the group.
    if (!groups_.empty() && !groups_.back().notes.empty()) {
        const auto& note = groups_.back().notes.back();
        if (!report.offset && note.line == report.line && note.column == report.column && note.file == report.file &&
            note.message.ends_with("evaluated to false")) {
            groups_.back().notes.push_back(std::move(report));
            return;
        }
    }
    groups_.push_back({std::move(report), {}});
}

auto diag_translator::translate(ASTContext& context, Sema& sema) -> void {
    sema_ = &sema;
    for (; translated_ < groups_.size(); ++translated_) translate_group(groups_[translated_], &context);
}

namespace {

class placement final {
public:
    explicit placement(const lowered_file& main) : main_{main} {}

    // The Cpp2 position of a main-file offset: within a verbatim or Cpp1
    // range, the same column; else where the range's node begins. A UFCS
    // call is placed on its function's name: CPP2_UFCS's argument, or after
    // the `.` of a namespace-scope call `__cpp2_ufcs_f(obj)(args)`.
    [[nodiscard]] auto at(std::uint32_t offset) const -> std::optional<located> {
        const auto* range = main_.innermost(offset);
        if (range == nullptr || range->role == piece_role::directive) return std::nullopt;
        const auto text = std::string_view{main_.text};
        // The call's macro or function object begins its text.
        if (const auto* member = main_.innermost(range->begin); const auto* call = member->note_as<ufcs_note>()) {
            if (text.substr(member->begin).starts_with(ufcs_object_prefix)) {
                return located{member->node.span.end, member, call->name};
            }
            // The macro's argument, when the output copies it.
            const auto name = static_cast<std::uint32_t>(std::min(text.find(call->name, member->end), text.size()));
            if (const auto* copied = main_.innermost(name); copied != nullptr && copied->begin == name &&
                    copied->role == piece_role::verbatim) {
                range = copied;
                offset = name;
            }
        }
        auto result = located{range->node.span.begin, range};
        if (range->role == piece_role::verbatim) {
            result.token = std::string{text.substr(range->begin, range->end - range->begin)};
        }
        if (range->role == piece_role::verbatim || range->role == piece_role::cpp1) {
            const auto before = text.substr(range->begin, std::max(offset, range->begin) - range->begin);
            if (before.find('\n') == std::string_view::npos) {
                result.position.column += static_cast<std::uint32_t>(before.size());
            }
        }
        return result;
    }

    // The Cpp2 statement that `place` is in, or else its innermost declaration.
    [[nodiscard]] auto statement(const located& place) const -> cpp2_ref {
        const auto begin = place.range->begin;
        const auto end = place.range->end;
        const lowered_range* declaration = nullptr;
        const lowered_range* statement = nullptr;
        for (const auto& range : main_.map) {
            if (range.begin > begin) break;
            if (range.end < end) continue;
            if (range.node.kind == node_kind::statement) statement = &range;
            else if (range.node.kind == node_kind::declaration || range.node.kind == node_kind::local ||
                     range.node.kind == node_kind::parameter) {
                declaration = &range;
            }
        }
        if (statement != nullptr && (declaration == nullptr || statement->begin >= declaration->begin)) return statement->node;
        return declaration != nullptr ? declaration->node : place.range->node;
    }

private:
    const lowered_file& main_;
};

}

namespace {

// The first use of one of the variables `names` in the main file after `offset`.
class use_finder final : public RecursiveASTVisitor<use_finder> {
public:
    use_finder(const SourceManager& sources, std::uint32_t offset, const std::vector<std::string>& names)
        : sources_{sources}, offset_{offset} {
        for (const auto& name : names) names_.insert(cpp1_identifier(name));
    }

    bool TraverseDecltypeTypeLoc(DecltypeTypeLoc) { return true; }
    bool VisitDeclRefExpr(DeclRefExpr* use) {
        const auto* variable = dyn_cast<ValueDecl>(use->getDecl());
        const auto at = main_offset(sources_, use->getLocation());
        if (variable != nullptr && at && *at >= offset_ && names_.contains(variable->getNameAsString())) {
            found_ = std::min(found_.value_or(*at), *at);
        }
        return true;
    }

    [[nodiscard]] auto found() const -> std::optional<std::uint32_t> { return found_; }

private:
    const SourceManager& sources_;
    std::uint32_t offset_;
    std::set<std::string> names_;
    std::optional<std::uint32_t> found_;
};

// The calls in the body of a CPP2_UFCS lambda's template: each form's.
class call_collector final : public RecursiveASTVisitor<call_collector> {
public:
    auto VisitCallExpr(CallExpr* value) -> bool {
        if (isa<CXXDependentScopeMemberExpr, UnresolvedLookupExpr>(value->getCallee()->IgnoreParens())) {
            found.push_back(value);
        }
        return true;
    }

    std::vector<const CallExpr*> found;
};

// The expression that stands for the failed call of a `ufcs_receiver` at
// `offset` of the lowered file `file`, whose parts are the receiver and the
// arguments.
class failed_call_finder final : public RecursiveASTVisitor<failed_call_finder> {
public:
    failed_call_finder(const SourceManager& sources, unit_sources& files, std::uint32_t file, std::uint32_t offset)
        : sources_{sources}, files_{files}, file_{file}, offset_{offset} {}

    auto VisitRecoveryExpr(RecoveryExpr* value) -> bool {
        const auto location = sources_.getSpellingLoc(value->getBeginLoc());
        if (value->subExpressions().empty() || sources_.getFileOffset(location) != offset_ ||
            files_.file_of(sources_.getFileID(location)) != file_) {
            return true;
        }
        const auto* record = value->subExpressions().front()->getType()->getAsCXXRecordDecl();
        if (record == nullptr || without_angles(record->getQualifiedNameAsString()) != "cpp2::ufcs_receiver") return true;
        found = value;
        return false;
    }

    const RecoveryExpr* found = nullptr;

private:
    const SourceManager& sources_;
    unit_sources& files_;
    std::uint32_t file_;
    std::uint32_t offset_;
};

// The type and the name of the `int::make` at `offset` of `text`, the offset of
// `int` or of `::`; empty for other text.
auto member_of_type(const std::string& text, std::size_t offset) -> std::pair<std::string, std::string> {
    static const auto after = std::regex{R"(^((?:::)?[A-Za-z_]\w*)?\s*::\s*([A-Za-z_]\w*))"};
    const auto is_word = [](char value) { return std::isalnum(static_cast<unsigned char>(value)) != 0 || value == '_'; };
    if (offset >= text.size()) return {};
    if (text[offset] == ':') {
        while (offset > 0 && is_word(text[offset - 1])) --offset;
    }
    auto match = std::smatch{};
    const auto line = text.substr(offset, text.find('\n', offset) - offset);
    if (!std::regex_search(line, match, after)) return {};
    return {match.str(1), match.str(2)};
}

// The name bound by a pattern that leads the expression at `offset`, as `s` of
// `s.x` or an element access of `s`, or empty.
auto pattern_name_at(const lowered_file& file, std::uint32_t offset) -> std::string {
    const auto name = std::ranges::find_if(file.map, [&](const lowered_range& range) {
        return range.begin >= offset && range.node.kind == node_kind::name;
    });
    const auto* around = file.innermost(offset);
    if (name == file.map.end() || name->note_as<pattern_name_note>() == nullptr || around == nullptr ||
        name->end > around->end) {
        return {};
    }
    return file.text.substr(name->begin, name->end - name->begin);
}

// The type that a structured binding could not take apart, as Clang's
// error names it, or empty.
auto undecomposed_type(const clang_report& report) -> std::string {
    static const auto index = std::map<unsigned, std::size_t>{
        {diag::err_decomp_decl_ambiguous_base, 0}, {diag::err_decomp_decl_anon_union_member, 0},
        {diag::err_decomp_decl_inaccessible_base, 0}, {diag::err_decomp_decl_inaccessible_field, 3},
        {diag::err_decomp_decl_multiple_bases_with_members, 1}, {diag::err_decomp_decl_std_tuple_size_not_constant, 0},
        {diag::err_decomp_decl_unbindable_type, 2}, {diag::err_decomp_decl_wrong_number_bindings, 0}};
    const auto found = index.find(report.id);
    return found != index.end() && found->second < report.arguments.size() ? report.arguments[found->second]
                                                                             : std::string{};
}

}

// The form of a failed UFCS call that the call is meant to be, 0 for
// `obj.f(...)` and 1 for `f(obj, ...)`, and its report: the one with candidates
// that the program declares, or else the first with any.
static auto failed_form(const std::array<std::vector<clang_report_group>, 2>& forms)
    -> std::pair<std::size_t, const clang_report_group*> {
    for (const auto own : {true, false}) {
        for (auto form = std::size_t{0}; form < forms.size(); ++form) {
            for (const auto& group : forms[form]) {
                if (std::ranges::any_of(group.notes, [&](const clang_report& note) {
                        return candidate_note(note.id) && (!own || note.offset || note.header);
                    })) {
                    return {form, &group};
                }
            }
        }
    }
    return {};
}

auto diag_translator::constraint_messages(const clang_report_group& group) const -> std::vector<std::string> {
    auto result = std::vector<std::string>{};
    for (const auto& note : group.notes) {
        const auto* file = note.offset ? &main_ : note.header ? &lowered_.headers[note.header->first] : nullptr;
        if (file == nullptr || file->constraint_messages.empty() || candidate_note(note.id)) continue;
        const auto place = placement{*file}.at(note.offset ? *note.offset : note.header->second);
        if (!place) continue;
        for (const auto& [span, message] : file->constraint_messages) {
            if (!(place->position < span.begin) && place->position < span.end &&
                std::ranges::find(result, message) == result.end()) {
                result.push_back(message);
            }
        }
    }
    return result;
}

auto diag_translator::ufcs_reports(const clang_report_group& group) -> std::array<std::vector<clang_report_group>, 2> {
    // The `ufcs_receiver<F, Obj>`, and the types of the arguments.
    const ClassTemplateSpecializationDecl* record = nullptr;
    auto types = std::vector<std::pair<QualType, ExprValueKind>>{};
    const auto forwarded = [](QualType type) {
        return std::pair{type.getNonReferenceType(), type->isLValueReferenceType() ? VK_LValue : VK_XValue};
    };
    const auto receiver = std::ranges::find_if(group.notes, [](const clang_report& note) {
        return note.function == "cpp2::ufcs_receiver::operator()" && note.specialization != nullptr;
    });
    if (receiver != group.notes.end()) {
        record = dyn_cast<ClassTemplateSpecializationDecl>(receiver->specialization->getParent());
        const auto* passed = receiver->specialization->getTemplateSpecializationArgs();
        if (passed == nullptr || passed->size() != 1) return {};
        for (const auto& type : passed->get(0).pack_elements()) types.push_back(forwarded(type.getAsType()));
    }
    else if (group.primary.function == "cpp2::ufcs_receiver" && (group.primary.offset || group.primary.header)) {
        // A namespace-scope call.
        const auto [file, offset] = group.primary.offset ? std::pair{std::size_t{0}, *group.primary.offset}
                                                         : std::pair{group.primary.header->first + 1, group.primary.header->second};
        auto finder = failed_call_finder{context_->getSourceManager(), *sources_, static_cast<std::uint32_t>(file), offset};
        finder.TraverseDecl(context_->getTranslationUnitDecl());
        if (finder.found == nullptr) return {};
        const auto written = finder.found->subExpressions();
        record = dyn_cast_or_null<ClassTemplateSpecializationDecl>(written.front()->getType()->getAsCXXRecordDecl());
        for (const auto* argument : written.drop_front(1)) {
            types.emplace_back(argument->getType(), argument->isLValue() ? VK_LValue : VK_XValue);
        }
    }
    if (record == nullptr || record->getTemplateArgs().size() < 2) return {};
    const auto* closure = record->getTemplateArgs()[0].getAsType()->getAsCXXRecordDecl();
    const auto* form = closure != nullptr && closure->isLambda() ? closure->getLambdaCallOperator() : nullptr;
    if (form == nullptr) return {};
    const auto location = closure->getLocation();
    const auto value = [&](const std::pair<QualType, ExprValueKind>& type) -> Expr* {
        return new (*context_) OpaqueValueExpr{location, type.first, type.second};
    };
    auto* object = value(forwarded(record->getTemplateArgs()[1].getAsType()));
    auto arguments = SmallVector<Expr*>{};
    for (const auto& type : types) arguments.push_back(value(type));

    // The diagnostics of the calls are groups of their own; a swap keeps the
    // group being translated where it is.
    auto parsed = std::vector<clang_report_group>{};
    std::swap(groups_, parsed);
    const auto counts = result_.counts;
    auto result = std::array<std::vector<clang_report_group>, 2>{};
    auto calls = call_collector{};
    calls.TraverseStmt(form->getBody());
    for (const auto* call : calls.found) {
        auto* callee = const_cast<Expr*>(call->getCallee()->IgnoreParens());
        auto passed = arguments;
        const auto* member = dyn_cast<CXXDependentScopeMemberExpr>(callee);
        if (member != nullptr) {
            auto qualifier = CXXScopeSpec{};
            qualifier.Adopt(member->getQualifierLoc());
            auto written = TemplateArgumentListInfo{};
            if (member->hasExplicitTemplateArgs()) member->copyTemplateArgumentsInto(written);
            const auto reference = sema_->BuildMemberReferenceExpr(
                object, object->getType(), location, false, qualifier, SourceLocation{}, nullptr,
                member->getMemberNameInfo(), member->hasExplicitTemplateArgs() ? &written : nullptr, nullptr);
            callee = reference.isInvalid() ? nullptr : reference.get();
        }
        else if (isa<UnresolvedLookupExpr>(callee)) passed.insert(passed.begin(), object);
        else continue;
        // Clang words the failed call of a lone member function in its own way;
        // as a candidate, it gives the reason that one of several would.
        const auto* lone = dyn_cast_or_null<MemberExpr>(callee);
        auto* method = lone != nullptr ? dyn_cast<CXXMethodDecl>(lone->getMemberDecl()) : nullptr;
        if (method != nullptr) {
            auto candidates = OverloadCandidateSet{location, OverloadCandidateSet::CSK_Normal};
            sema_->AddMethodCandidate(lone->getFoundDecl(), object->getType(), object->Classify(*context_),
                                      passed, candidates);
            auto best = OverloadCandidateSet::iterator{};
            if (candidates.BestViableFunction(*sema_, location, best) == OR_No_Viable_Function) {
                candidates.NoteCandidates(
                    PartialDiagnosticAt{location, sema_->PDiag(diag::err_ovl_no_viable_member_function_in_call)
                                                      << method->getDeclName()},
                    *sema_, OCD_AllCandidates, passed);
            }
        }
        else if (callee != nullptr) {
            static_cast<void>(sema_->BuildCallExpr(nullptr, callee, location, passed, location));
        }
        std::ranges::move(groups_, std::back_inserter(result[member != nullptr ? 0 : 1]));
        groups_.clear();
    }
    std::swap(groups_, parsed);
    result_.counts = counts;
    return result;
}

auto diag_translator::translate_group
(const clang_report_group& group, ASTContext* context) -> void {
    translate_at(group, context, std::nullopt);
    // A runtime function template's static assertion fails once, at the
    // first call of its specialization; each other call in the translated
    // file is the same error.
    const auto& primary = group.primary;
    if (context == nullptr || primary.offset ||
        (primary.id != diag::err_static_assert_failed && primary.id != diag::err_static_assert_requirement_failed)) {
        return;
    }
    const auto first = std::ranges::find_if(group.notes, [](const clang_report& note) { return note.offset.has_value(); });
    if (first == group.notes.end() || first->id != diag::note_function_template_spec_here ||
        first->specialization == nullptr || first->user) {
        return;
    }
    auto finder = call_sites{context->getSourceManager(), first->specialization};
    finder.TraverseDecl(context->getTranslationUnitDecl());
    for (const auto call : finder.found()) {
        if (call != *first->offset) translate_at(group, context, call);
    }
}

auto diag_translator::translate_at
(const clang_report_group& group, ASTContext* context, std::optional<std::uint32_t> call) -> void {
    const auto& primary = group.primary;
    // An error in a header belongs where the instantiation that failed was requested.
    auto offset = call ? call : primary.offset;
    for (const auto& note : group.notes) {
        if (offset) break;
        offset = note.offset;
    }
    // Else, in a lowered header, at its location, without notes.
    const auto header = !offset && primary.header ? std::optional{primary.header->first} : std::nullopt;
    if (header) offset = primary.header->second;
    const auto places = placement{header ? lowered_.headers[*header] : main_};
    auto& output = header ? result_.headers[*header] : result_.diagnostics;
    auto place = offset ? places.at(*offset) : std::nullopt;
    auto phrasing = phrase(group, place ? place->range->node.kind : node_kind::generated);
    // Of a UFCS call, the notes on the candidates of the form that has some,
    // and whether it is of a member function that a const object does not have.
    auto candidates = std::vector<clang_report>{};
    auto changes_constant = false;
    // The message of a constraint that fails says why better than its text.
    if (primary.level >= DiagnosticsEngine::Error) {
        auto messages = constraint_messages(group);
        auto forms = std::array<std::vector<clang_report_group>, 2>{};
        if (phrasing.code == "ufcs-no-viable" && context != nullptr && sema_ != nullptr) forms = ufcs_reports(group);
        for (const auto& form : forms) {
            for (const auto& call : form) {
                for (auto& message : constraint_messages(call)) {
                    if (std::ranges::find(messages, message) == messages.end()) messages.push_back(std::move(message));
                }
            }
        }
        if (!messages.empty()) {
            if (phrasing.code == "constraint-not-satisfied") phrasing.message.resize(phrasing.message.find(": "));
            phrasing.message += ": " + messages.front();
            for (const auto& other : std::span{messages}.subspan(1)) phrasing.message += "; " + other;
        }
        else if (phrasing.code == "ufcs-no-viable" && context != nullptr) {
            // The message begins `no 'f'`.
            const auto written = std::string{phrasing.message, 4, phrasing.message.find('\'', 4) - 4};
            changes_constant = std::ranges::any_of(forms[0], changes_const_object);
            const auto suggestion = trait_phrasing::call_suggestion(*context, written);
            const auto [form, failed] = failed_form(forms);
            const auto reason = failed != nullptr ? call_failure(*failed) : std::string{};
            // Of a member that the object has, why it does not fit says more.
            if (changes_constant) {
                phrasing.message = "no '" + written + "' can be called as 'obj." + written +
                    "(...)': it changes the object, which is const here";
            }
            else if (reason.empty() || (form != 0 && !suggestion.empty())) {
                phrasing.message += suggestion;
            }
            else {
                phrasing.message = "no '" + written + "' can be called as '" +
                    (form == 0 ? "obj." + written + "(...)" : written + "(obj, ...)") + "': " + reason;
            }
            if (failed != nullptr) candidates = failed->notes;
        }
    }
    // `int::make` is a syntax error, and `i32::make` names no class.
    const auto of_type = (primary.id == diag::err_expected_lparen_after_type ||
                          primary.id == diag::err_expected_class_or_namespace) && offset && !header
        ? member_of_type(main_.text, *offset) : std::pair<std::string, std::string>{};
    if (!of_type.first.empty()) {
        phrasing.code = "no-member";
        phrasing.message = "'" + of_type.first + "' has no member '" + of_type.second + "'";
    }
    if ((primary.id == diag::err_no_member && !primary.arguments.empty()) || !of_type.first.empty()) {
        const auto name = of_type.first.empty() ? primary.arguments.front() : of_type.second;
        if (context != nullptr) phrasing.message += trait_phrasing::member_suggestion(*context, name);
    }
    if (phrasing.code == "no-member" && offset && !header) {
        // The error is at the `.` or at the name after it.
        const auto text = std::string_view{main_.text};
        const auto name = text.find_first_not_of(" \n", *offset + (text[*offset] == '.' ? 1 : 0));
        const auto* range = name == std::string_view::npos ? nullptr
            : main_.innermost(static_cast<std::uint32_t>(name), [](const lowered_range& value) {
                  return value.note_as<member_only_note>() != nullptr;
              });
        if (range != nullptr) {
            phrasing.message += "; a member function of the enclosing type is called with 'this' - write '" +
                range->note_as<member_only_note>()->this_call + "'";
        }
    }
    // What a value that cannot be copied is: already moved, or of a Cpp2 type, which declares its copy.
    if (phrasing.code == "deleted-copy" && primary.range && !header) {
        const auto type = phrasing.message.substr(0, phrasing.message.find(" cannot be copied"));
        const auto value = std::string_view{main_.text}.substr(*primary.range);
        const auto declared = std::ranges::any_of(group.notes, [&](const clang_report& note) {
            return note.offset && main_.innermost(*note.offset) != nullptr;
        });
        if (value.starts_with("cpp2::move(") || value.starts_with("std::move(")) {
            phrasing.message = type + (declared ? " can be neither copied nor moved here: it declares no copy, as "
                                                  "'operator=: (out this, that) = { }' or '@value' does"
                                                : " cannot be moved here: it has no move constructor to call, or the "
                                                  "value is const, and its copy constructor is deleted");
        }
        else if (declared) {
            phrasing.message = type + " cannot be copied: it declares no copy, as 'operator=: (out this, that) = { }' or "
                "'@value' does; to move it instead, write 'move'";
        }
    }
    // The last use that the error is about.
    const auto* use_range = offset && !header ? main_.innermost(*offset, [](const lowered_range& range) {
        return range.note_as<last_use_note>() != nullptr;
    }) : nullptr;
    const auto* use = use_range != nullptr ? use_range->note_as<last_use_note>() : nullptr;
    // `, on line N`: the first use of one of `holders` after it in its function's body.
    const auto later_line = [&](const std::vector<std::string>& holders) -> std::string {
        if (context == nullptr) return {};
        auto finder = function_finder{context->getSourceManager(), *offset};
        finder.TraverseDecl(context->getTranslationUnitDecl());
        if (finder.found() == nullptr) return {};
        auto uses = use_finder{context->getSourceManager(), use_range->end, holders};
        uses.TraverseStmt(finder.found()->getBody());
        const auto at = uses.found() ? places.at(*uses.found()) : std::nullopt;
        return at ? ", on line " + std::to_string(at->position.line) : std::string{};
    };
    // A held last use, which the runtime's assertion reports, named as the
    // translator does (flow/last_use.cpp `report_pinned`), by the holders
    // the call names.
    if ((phrasing.code == "move-argument-held" || phrasing.code == "move-only-held") && use && !use->holders.empty()) {
        const auto line = later_line(use->holders);
        const auto names = quoted_names(use->holders);
        const auto before = "use " + names + " before this call";
        phrasing.message = phrasing.code == "move-argument-held"
            ? "'" + use->name + "' is passed 'move' while " + names + ", which may refer to it, is used later" + line +
              ", so it is not moved - " + before + ", or write 'copy " + use->name + "'"
            : "'" + use->name + "' is not moved at its last use, since " + names + ", which may refer to it, is used "
              "later" + line + ", and its type cannot be copied - " + before + ", or write 'move " + use->name + "'";
    }
    // A last use moved from under a holder that may refer
    // (`report_unknown_holders`), with the line of the holder's later use.
    if (phrasing.code == unknown_holder_code) {
        const auto line = use != nullptr && primary.arguments.size() > 1 ? later_line({primary.arguments[1]})
                                                                         : std::string{};
        if (const auto at = phrasing.message.find("$LATER"); at != std::string::npos) phrasing.message.replace(at, 6, line);
    }
    // A tuple pattern, or a destructuring `is T(a, b)`, whose value a
    // structured binding cannot take apart; outside a template the binding
    // that `destructurable` leaves out is still checked.
    if (primary.level >= DiagnosticsEngine::Error && offset && !header) {
        const auto* range = main_.innermost(*offset);
        if (const auto* parts = range != nullptr && range->begin == *offset ? range->note_as<destructuring_note>() : nullptr) {
            const auto names = joined(parts->names);
            auto type = undecomposed_type(primary);
            if (type.starts_with("const ")) type.erase(0, 6);
            phrasing = {.code = "invalid-inspect",
                        .message = (parts->whole_subject ? "the tuple pattern '(" + names + ")' cannot take apart the subject"
                                                        : "the destructuring '(" + names + ")' cannot take apart its value") +
                            (type.empty() ? std::string{} : ", of type '" + type + "',") +
                            " which is not a tuple-like type, an array or an aggregate of " + std::to_string(parts->names.size()) +
                            " elements"};
        }
    }
    // A destructured name passed `inout` at its last use, as the translator
    // words it (flow/last_use.cpp `report_inout`).
    if (phrasing.code == "inout-last-use" && use) {
        phrasing.message = "'" + use->name + "' is passed 'inout' at its last use, so the value the call leaves in "
            "it is never used - to discard it, add '_ = " + use->name + ";' after the call";
    }
    // On a Cpp2 line of the main file or a lowered header, where the warning
    // itself is, Clang's warnings of undefined behavior are
    // `undefined-behavior` warnings, and `delete-through-base`, the
    // translator's own, is an error; on a Cpp1 line of a mixed file they stay
    // Clang's warnings. Clang measures the count of a compound `<<=` or `>>=`
    // against the unpromoted left operand, a `u8`'s 8 bits, so that warning
    // may be of defined behavior.
    const auto* own_file = primary.offset ? &main_ : primary.header ? &lowered_.headers[primary.header->first] : nullptr;
    const auto own_offset = primary.offset ? *primary.offset : primary.header ? primary.header->second : 0;
    const auto own = own_file ? placement{*own_file}.at(own_offset) : std::nullopt;
    const auto own_text = own_file ? std::string_view{own_file->text}.substr(own_offset) : std::string_view{};
    const auto compound_shift = primary.id == diag::warn_shift_gt_typewidth &&
        (own_text.starts_with("<<=") || own_text.starts_with(">>="));
    if (own && own->range->role != piece_role::cpp1 && !compound_shift && undefined_behavior(primary)) {
        if (phrasing.code == delete_through_base_code) phrasing.error = true;
        if (phrasing.clang_text) phrasing.code = "undefined-behavior";
        // -Wreturn-stack-address: a returned pointer to, or view of, a local
        // or a parameter, which the safety check reports by its own rules
        // (owned_return_message in check/dangling.cpp); Clang's report of
        // another is a warning. One of a temporary is `dangling-view`'s.
        if (primary.id == diag::warn_ret_stack_addr_ref && context != nullptr) {
            auto finder = function_finder{context->getSourceManager(), own_offset,
                                          primary.offset ? FileID{} : sources_->found(static_cast<std::uint32_t>(primary.header->first + 1))};
            finder.TraverseDecl(context->getTranslationUnitDecl());
            const auto* function = finder.found();
            const auto pointer = function != nullptr && function->getReturnType()->isPointerType();
            phrasing = {.code = "owned-address-return",
                        .message = pointer ? "a return cannot return the address of a local variable or an 'in', "
                                             "'copy', or 'move' parameter - return the value instead, or take the "
                                             "object as an 'in_ref' or 'inout' parameter so the caller owns it"
                                           : "a return cannot return a view of a local variable, a temporary, or "
                                             "an 'in', 'copy', or 'move' parameter - return an owning value, as a "
                                             "std::string, or take the object as an 'in_ref' or 'inout' parameter "
                                             "so the caller owns it"};
        }
    }
    // Where the const object that the code changes is written.
    auto constant_at = std::optional<std::uint32_t>{};
    if (changes_constant && !header && offset) {
        // The object of `CPP2_UFCS(f)(x)(args)`, whose error is at the arguments.
        const auto* call = main_.innermost(*offset);
        const auto object = call != nullptr ? main_.text.find(")(", call->begin) : std::string::npos;
        if (object < *offset) constant_at = static_cast<std::uint32_t>(object + 2);
    }
    if (phrasing.at == phrased::place::range && primary.range && !header) {
        if (auto better = places.at(*primary.range)) place = better;
        if (phrasing.code == "assign-to-const") constant_at = primary.range;
    }
    if (phrasing.at == phrased::place::argument && context != nullptr && primary.offset && !header) {
        auto finder = call_finder{context->getSourceManager(), *primary.offset};
        finder.TraverseDecl(context->getTranslationUnitDecl());
        if (const auto* value = finder.argument(phrasing.argument)) {
            if (const auto at = main_offset(context->getSourceManager(), value->getBeginLoc())) {
                if (auto better = places.at(*at)) place = better;
                if (phrasing.code == "argument-const") constant_at = at;
            }
        }
    }
    if (const auto name = constant_at ? pattern_name_at(main_, *constant_at) : std::string{}; !name.empty()) {
        phrasing.message += " - '" + name + "' names a part of the value it was bound to; change that value itself, or a "
            "copy of '" + name + "'";
    }
    const auto error = primary.level >= DiagnosticsEngine::Error || phrasing.error;
    if (!place) {
        result_.elsewhere.push_back({.severity = error ? clang_severity::error : clang_severity::warning,
                                     .file = primary.file, .line = primary.line, .column = primary.column,
                                     .message = primary.message});
        return;
    }
    // A `= default` and a `[[nodiscard]]` in a Cpp2 declaration are generated.
    const auto generated = own && own->range->role != piece_role::cpp1 && own_file->declaration_at(own_offset);
    if (generated && (primary.id == diag::warn_defaulted_method_deleted ||
                      primary.id == diag::warn_attribute_void_function_method)) {
        return;
    }
    // Clang's warning of a `throw` that `report_declared_noexcept` reports.
    if (primary.id == diag::warn_throw_in_noexcept_func && own_file && own_file->in_declared_noexcept(own_offset)) return;
    // Each expression that may throw is an error of its own.
    if (error && phrasing.code != noexcept_throws_code) {
        const auto statement = places.statement(*place);
        if (std::ranges::find(failed_, statement) != failed_.end()) {
            ++result_.counts.cascades;
            return;
        }
        failed_.push_back(statement);
    }
    result_.counts.clang_text += phrasing.clang_text ? 1 : 0;
    auto message = phrasing.message;
    for (auto at = message.find("$NAME"); at != std::string::npos; at = message.find("$NAME", at)) {
        message.replace(at, 5, place->token);
    }
    auto result = diagnostic{.code = phrasing.code,
                             .severity = error ? diagnostic_severity::error : diagnostic_severity::warning,
                             .span = {place->position, place->position},
                             .message = std::move(message)};
    // A note's place is in the translated file.
    candidates.insert(candidates.begin(), group.notes.begin(), group.notes.end());
    for (const auto& note : header || call ? std::span<const clang_report>{} : std::span<const clang_report>{candidates}) {
        auto text = std::string{};
        auto at = note.offset ? places.at(*note.offset) : std::nullopt;
        if (note.id == diag::note_function_template_spec_here && note.user && at) {
            // Where user code instantiated a user template, other than at the error.
            if (at->position.line == place->position.line) continue;
            text = "instantiated here as '" + note.instantiated + "'";
        }
        else if (!at || context_note(note.id) || (generated && note.id == diag::note_replace_equals_default_to_delete)) {
            ++result_.counts.context_notes;
            continue;
        }
        else if (phrasing.notes_explain) {
            text = note.message;
        }
        else {
            // A phrased diagnostic says why; its notes only point at
            // candidates and declarations, other than the members that a Cpp2
            // type has without declaring them.
            const auto candidate = candidate_note(note.id);
            if ((!candidate && !declaration_note(note.id)) || note.message.find("(the implicit") != std::string::npos) {
                continue;
            }
            const auto named = at->token.empty() ? std::string{} : "'" + at->token + "' ";
            text = candidate ? "candidate " + named : named + "declared here";
            while (text.ends_with(' ')) text.pop_back();
        }
        const auto same = [&](const diagnostic_note& other) {
            return other.span.begin == at->position && other.message == text;
        };
        if (std::ranges::none_of(result.notes, same)) {
            result.notes.push_back({.span = {at->position, at->position}, .message = std::move(text)});
        }
    }
    // The same diagnostic in another instantiation.
    const auto same = [&](const diagnostic& other) {
        return other.span == result.span && other.code == result.code && other.message == result.message;
    };
    if (std::ranges::none_of(output, same)) output.push_back({std::move(result), rule_of(primary)});
}

auto diag_translator::results() -> compiled_translation {
    for (; translated_ < groups_.size(); ++translated_) translate_group(groups_[translated_], nullptr);
    // Clang warns of a constant that a braced initialization, an error, narrows.
    const auto drop_narrowed = [](std::vector<compiled_diagnostic>& diagnostics) {
        std::erase_if(diagnostics, [&](const compiled_diagnostic& value) {
            return value.rule == clang_rule::narrowing && value.severity == diagnostic_severity::warning &&
                std::ranges::any_of(diagnostics, [&](const diagnostic& error) {
                    return error.code == "narrowing-conversion" && error.span.begin == value.span.begin;
                });
        });
    };
    drop_narrowed(result_.diagnostics);
    std::ranges::for_each(result_.headers, drop_narrowed);
    std::stable_sort(result_.diagnostics.begin(), result_.diagnostics.end(), compare_by_source);
    for (auto& diagnostics : result_.headers) std::stable_sort(diagnostics.begin(), diagnostics.end(), compare_by_source);
    return std::move(result_);
}

auto diag_translator::error_places() const -> std::vector<std::pair<std::uint32_t, std::uint32_t>> {
    auto result = std::vector<std::pair<std::uint32_t, std::uint32_t>>{};
    for (const auto& group : groups_) {
        if (group.primary.level < DiagnosticsEngine::Error) continue;
        auto offset = group.primary.offset;
        for (const auto& note : group.notes) {
            if (offset) break;
            offset = note.offset;
        }
        if (offset) result.emplace_back(0, *offset);
        else if (group.primary.header) {
            result.emplace_back(static_cast<std::uint32_t>(group.primary.header->first + 1),
                                group.primary.header->second);
        }
    }
    return result;
}

}
