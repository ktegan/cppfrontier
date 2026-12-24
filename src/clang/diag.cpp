#include "diag.hpp"

#include "backend.hpp"
#include "binder.hpp"
#include "decide.hpp"
#include "declared_noexcept.hpp"
#include "delete_through_base.hpp"
#include "unknown_holder.hpp"
#include "type_printer.hpp"

#include <clang/AST/ASTDiagnostic.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/Expr.h>
#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Basic/DiagnosticParse.h>
#include <clang/Basic/DiagnosticSema.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Basic/TokenKinds.h>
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

auto diag_translator::header_of(const SourceManager& sources, FileID file) -> int {
    if (lowered_.headers.empty() || file.isInvalid()) return -1;
    const auto [at, inserted] = headers_.try_emplace(file, -1);
    if (!inserted) return at->second;
    const auto entry = sources.getFileEntryRefForID(file);
    if (!entry) return -1;
    for (std::size_t index = 0; index < lowered_.headers.size(); ++index) {
        const auto header = sources.getFileManager().getOptionalFileRef(lowered_.headers[index].path);
        if (header && &header->getFileEntry() == &entry->getFileEntry()) {
            at->second = static_cast<int>(index);
            break;
        }
    }
    return at->second;
}

auto diag_translator::header_file(std::size_t header) const -> FileID {
    for (const auto& [file, index] : headers_) {
        if (index == static_cast<int>(header)) return file;
    }
    return {};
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
            if (const auto header = header_of(sources, sources.getFileID(spelling)); header >= 0) {
                report.header = {static_cast<std::size_t>(header), sources.getFileOffset(spelling)};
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
        const auto from = text.substr(range->begin);
        if (from.starts_with("CPP2_UFCS")) {
            if (const auto* name = ufcs_name(range->begin)) {
                range = name;
                offset = name->begin;
            }
        }
        else if (constexpr auto prefix = std::string_view{"__cpp2_ufcs_"}; from.starts_with(prefix)) {
            const auto* member = main_.innermost(range->begin);
            if (member->node.kind == node_kind::member) {
                const auto end = from.find_first_not_of(
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789", prefix.size());
                return located{member->node.span.end, member,
                               std::string{from.substr(prefix.size(), end - prefix.size())}};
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
    // The verbatim range of the function name of the CPP2_UFCS macro at
    // `macro`: its first argument, or its second after a qualifier,
    // CPP2_UFCS_QUALIFIED_TEMPLATE((ns::),f).
    [[nodiscard]] auto ufcs_name(std::uint32_t macro) const -> const lowered_range* {
        const auto text = std::string_view{main_.text};
        auto name = text.find('(', macro);
        if (name == std::string_view::npos || ++name >= text.size()) return nullptr;
        if (text[name] == '(') {
            auto depth = 0;
            for (; name < text.size(); ++name) {
                if (text[name] == '(') ++depth;
                else if (text[name] == ')' && --depth == 0) break;
            }
            name = text.find_first_not_of(", ", name + 1);
            if (name == std::string_view::npos) return nullptr;
        }
        const auto* range = main_.innermost(static_cast<std::uint32_t>(name));
        return range != nullptr && range->begin == name && range->role == piece_role::verbatim ? range : nullptr;
    }

    const lowered_file& main_;
};

}

namespace {

// The argument and the holders of the trait call that begins before
// `offset` of `text`: `w` and `p` of `cpp2::impl::last_use_argument<decltype(p)>(w)`,
// and the offset after the call.
struct trait_call final {
    std::string name;
    std::vector<std::string> holders;
    std::size_t end = 0;
};

auto trait_holders(std::string_view text, std::uint32_t offset, std::string_view trait) -> trait_call {
    auto result = std::vector<std::string>{};
    const auto begin = text.rfind(trait, offset);
    if (begin == std::string_view::npos || offset - begin > 4096) return {};
    auto end = begin + trait.size() - 1;
    for (auto depth = 0; end < text.size(); ++end) {
        if (text[end] == '<') ++depth;
        else if (text[end] == '>' && --depth == 0) break;
    }
    static const auto named = std::regex{R"(decltype\(([A-Za-z_][A-Za-z_0-9]*)\))"};
    const auto arguments = std::string{text.substr(begin, end - begin)};
    for (auto it = std::sregex_iterator{arguments.begin(), arguments.end(), named}; it != std::sregex_iterator{}; ++it) {
        if (std::ranges::find(result, (*it)[1].str()) == result.end()) result.push_back((*it)[1].str());
    }
    const auto open = end + 1;
    const auto close = open < text.size() && text[open] == '(' ? text.find(')', open) : std::string_view::npos;
    if (close == std::string_view::npos) return {};
    return {std::string{text.substr(open + 1, close - open - 1)}, std::move(result), close + 1};
}

// The offset of the first use of one of `names` in `text` from `begin` to
// `end`, other than in a `decltype(...)` of a trait's holder.
auto first_use(std::string_view text, std::size_t begin, std::size_t end, const std::vector<std::string>& names)
    -> std::optional<std::uint32_t> {
    const auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; };
    auto result = std::optional<std::uint32_t>{};
    for (const auto& name : names) {
        for (auto at = text.find(name, begin); at != std::string_view::npos && at + name.size() <= end;
             at = text.find(name, at + 1)) {
            const auto before = at > 0 ? text[at - 1] : ' ';
            if (word(before) || before == '.' || (at + name.size() < text.size() && word(text[at + name.size()])) ||
                text.substr(0, at).ends_with("decltype(") || text.substr(0, at).ends_with("->") ||
                text.substr(0, at).ends_with("::")) {
                continue;
            }
            if (!result || at < *result) result = static_cast<std::uint32_t>(at);
            break;
        }
    }
    return result;
}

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

struct visible_trait final {
    std::string name;
    // `T, N` for a generic trait.
    std::string parameters;
    // The function takes no `this`.
    bool is_static = false;
};

// The traits of this program that have a function `name`, by the function
// templates `@trait` generates in `Trait_functions`.
auto traits_with(const ASTContext& context, const std::string& name) -> std::vector<visible_trait> {
    auto result = std::vector<visible_trait>{};
    const auto visit = [&](const auto& self, const DeclContext& scope) -> void {
        for (const auto* declaration : scope.noload_decls()) {
            const auto* space = dyn_cast<NamespaceDecl>(declaration);
            if (space == nullptr) continue;
            constexpr auto suffix = std::string_view{"_functions"};
            auto trait = space->getQualifiedNameAsString();
            if (!trait.ends_with(suffix)) {
                self(self, *space);
                continue;
            }
            trait.resize(trait.size() - suffix.size());
            const auto functions = space->noload_decls();
            const auto function = std::ranges::find_if(functions, [&](const Decl* member) {
                const auto* value = dyn_cast<FunctionTemplateDecl>(member);
                return value != nullptr && value->getNameAsString() == name;
            });
            const auto short_name = space->getName().drop_back(suffix.size());
            const auto declared = scope.lookup(&context.Idents.get(short_name));
            const auto found = std::ranges::find_if(declared, [](const NamedDecl* member) { return isa<ConceptDecl>(member); });
            if (function == functions.end() || found == declared.end() ||
                std::ranges::find(result, trait, &visible_trait::name) != result.end()) {
                continue;
            }
            auto parameters = std::string{};
            const auto* list = cast<ConceptDecl>(*found)->getTemplateParameters();
            for (auto index = 1u; index < list->size(); ++index) {
                parameters += (parameters.empty() ? "" : ", ") + list->getParam(index)->getNameAsString();
            }
            const auto taken = cast<FunctionTemplateDecl>(*function)->getTemplatedDecl()->parameters();
            result.push_back({trait, parameters, taken.empty() || taken.front()->getName() != "__cpp2_self"});
        }
    };
    visit(visit, *context.getTranslationUnitDecl());
    return result;
}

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

auto has_constraint_messages(const lowered_unit& lowered) -> bool {
    return !lowered.main.constraint_messages.empty() ||
        std::ranges::any_of(lowered.headers, [](const auto& header) { return !header.constraint_messages.empty(); });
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

// The names of an inspect alternative's structured binding that begins at
// `offset` of `text`, `[[maybe_unused]] auto&& [x, __cpp2_unused_0] = v;`,
// as Cpp2 spells them, `x, _`, and whether it takes apart the subject itself
// (a tuple pattern) rather than `v as T`; empty for another declaration.
auto inspect_destructuring(std::string_view text, std::uint32_t offset) -> std::pair<std::string, bool> {
    if (!text.substr(0, offset).ends_with("[[maybe_unused]] auto&& ") || text.substr(offset, 1) != "[") return {};
    const auto close = text.find("] = ", offset);
    const auto end = close == std::string_view::npos ? close : text.find(';', close);
    if (end == std::string_view::npos) return {};
    static const auto unused = std::regex{"__cpp2_unused_[0-9]+"};
    const auto names = std::regex_replace(std::string{text.substr(offset + 1, close - offset - 1)}, unused, "_");
    return {names, !text.substr(close + 4, end - close - 4).starts_with("cpp2::impl::bound_value<")};
}

// `'a'`, `'a' or 'b'`.
auto quoted_names(const std::vector<std::string>& names) -> std::string {
    auto result = std::string{};
    for (std::size_t index = 0; index < names.size(); ++index) {
        if (index > 0) result += index + 1 == names.size() ? " or " : ", ";
        result += "'" + names[index] + "'";
    }
    return result;
}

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

auto diag_translator::ufcs_reports(const FunctionDecl& receiver) -> clang_report_group {
    const auto* record = dyn_cast<ClassTemplateSpecializationDecl>(receiver.getParent());
    const auto* types = receiver.getTemplateSpecializationArgs();
    if (record == nullptr || types == nullptr || types->size() != 1 || record->getTemplateArgs().size() < 2) return {};
    const auto* closure = record->getTemplateArgs()[0].getAsType()->getAsCXXRecordDecl();
    const auto* form = closure != nullptr && closure->isLambda() ? closure->getLambdaCallOperator() : nullptr;
    if (form == nullptr) return {};
    const auto location = closure->getLocation();
    const auto value = [&](QualType type) -> Expr* {
        return new (*context_) OpaqueValueExpr{location, type.getNonReferenceType(),
                                               type->isLValueReferenceType() ? VK_LValue : VK_XValue};
    };
    auto* object = value(record->getTemplateArgs()[1].getAsType());
    auto arguments = SmallVector<Expr*>{};
    for (const auto& type : types->get(0).pack_elements()) arguments.push_back(value(type.getAsType()));

    // The diagnostics of the calls are groups of their own; a swap keeps the
    // group being translated where it is.
    auto parsed = std::vector<clang_report_group>{};
    std::swap(groups_, parsed);
    const auto counts = result_.counts;
    auto calls = call_collector{};
    calls.TraverseStmt(form->getBody());
    for (const auto* call : calls.found) {
        auto* callee = const_cast<Expr*>(call->getCallee()->IgnoreParens());
        auto passed = arguments;
        if (const auto* member = dyn_cast<CXXDependentScopeMemberExpr>(callee)) {
            auto qualifier = CXXScopeSpec{};
            qualifier.Adopt(member->getQualifierLoc());
            auto written = TemplateArgumentListInfo{};
            if (member->hasExplicitTemplateArgs()) member->copyTemplateArgumentsInto(written);
            const auto reference = sema_->BuildMemberReferenceExpr(
                object, object->getType(), location, false, qualifier, SourceLocation{}, nullptr,
                member->getMemberNameInfo(), member->hasExplicitTemplateArgs() ? &written : nullptr, nullptr);
            if (reference.isInvalid()) continue;
            callee = reference.get();
        }
        else if (isa<UnresolvedLookupExpr>(callee)) passed.insert(passed.begin(), object);
        else continue;
        static_cast<void>(sema_->BuildCallExpr(nullptr, callee, location, passed, location));
    }
    auto result = clang_report_group{};
    for (auto& group : groups_) std::ranges::move(group.notes, std::back_inserter(result.notes));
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
    // The message of a constraint that fails says why better than its text.
    if (primary.level >= DiagnosticsEngine::Error) {
        auto messages = constraint_messages(group);
        const auto receiver = std::ranges::find_if(group.notes, [](const clang_report& note) {
            return note.function == "cpp2::ufcs_receiver::operator()" && note.specialization != nullptr;
        });
        if (messages.empty() && phrasing.code == "ufcs-no-viable" && context != nullptr && sema_ != nullptr &&
            receiver != group.notes.end() && has_constraint_messages(lowered_)) {
            messages = constraint_messages(ufcs_reports(*receiver->specialization));
        }
        if (!messages.empty()) {
            if (phrasing.code == "constraint-not-satisfied") phrasing.message.resize(phrasing.message.find(": "));
            phrasing.message += ": " + messages.front();
            for (const auto& other : std::span{messages}.subspan(1)) phrasing.message += "; " + other;
        }
        else if (phrasing.code == "ufcs-no-viable" && context != nullptr) {
            // The message begins `no 'f'`.
            const auto written = std::string{phrasing.message, 4, phrasing.message.find('\'', 4) - 4};
            const auto name = written.substr(0, written.find('<'));
            const auto traits = traits_with(*context, name);
            if (const auto found = std::ranges::find_if(traits, &visible_trait::is_static); found != traits.end()) {
                phrasing.message += "; the function '" + name + "' of the trait '" + found->name +
                    "' takes no 'this' - call it on the type, as in 'T::" + name + "(...)'";
            }
            else if (!traits.empty()) {
                auto names = std::vector<std::string>{};
                for (const auto& trait : traits) names.push_back(trait.name);
                phrasing.message += "; the trait " + quoted_names(names) + " has a function '" + name +
                    "', which a call finds where the trait is in scope, as after 'using " + names.front() +
                    ";', and the type implements it";
                const auto generic = std::ranges::find_if(traits, [](const visible_trait& trait) { return !trait.parameters.empty(); });
                if (generic != traits.end() && name == written) {
                    phrasing.message += "; for a type that implements '" + generic->name +
                        "' several times, write 'obj." + name + "<" + generic->parameters + ">(...)'";
                }
            }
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
        const auto traits = context == nullptr ? std::vector<visible_trait>{} : traits_with(*context, name);
        if (const auto found = std::ranges::find_if(traits, &visible_trait::is_static); found != traits.end()) {
            phrasing.message += "; 'T::" + name + "(...)' calls the function '" + name + "' of the trait '" +
                found->name + "' where the trait constrains the template parameter 'T', or is in scope and 'T' is a "
                "fundamental type or declared in Cpp2, as an alias is";
        }
    }
    // `, on line N`: the first use of one of `holders` after `end`, the end
    // of the trait call at `offset`, in its function's body.
    const auto later_line = [&](std::size_t end, const std::vector<std::string>& holders) -> std::string {
        if (context == nullptr) return {};
        auto finder = function_finder{context->getSourceManager(), *offset};
        finder.TraverseDecl(context->getTranslationUnitDecl());
        const auto body = finder.found() != nullptr
            ? main_offset(context->getSourceManager(), finder.found()->getBody()->getEndLoc())
            : std::nullopt;
        const auto used = body ? first_use(main_.text, end, *body, holders) : std::nullopt;
        const auto at = used ? places.at(*used) : std::nullopt;
        return at ? ", on line " + std::to_string(at->position.line) : std::string{};
    };
    // A held last use, which the runtime's assertion reports, named as the
    // translator does (flow/last_use.cpp `report_pinned`), by the holders
    // the call names.
    if ((phrasing.code == "move-argument-held" || phrasing.code == "move-only-held") && offset && !header) {
        const auto argument = phrasing.code == "move-argument-held";
        const auto [name, holders, end] = trait_holders(main_.text, *offset,
                                                        argument ? "last_use_argument<" : "last_use_move_only<");
        if (!holders.empty()) {
            const auto line = later_line(end, holders);
            const auto names = quoted_names(holders);
            const auto before = "use " + names + " before this call";
            phrasing.message = argument
                ? "'" + name + "' is passed 'move' while " + names + ", which may refer to it, is used later" + line +
                  ", so it is not moved - " + before + ", or pass a copy"
                : "'" + name + "' is not moved at its last use, since " + names + ", which may refer to it, is used "
                  "later" + line + ", and its type cannot be copied - " + before + ", or write 'move " + name + "'";
        }
    }
    // A last use moved from under a holder that may refer
    // (`report_unknown_holders`), with the line of the holder's later use.
    if (phrasing.code == unknown_holder_code) {
        auto line = std::string{};
        if (offset && !header && primary.arguments.size() > 1) {
            if (const auto end = trait_holders(main_.text, *offset, "last_use").end; end != 0) {
                line = later_line(end, {primary.arguments[1]});
            }
        }
        if (const auto at = phrasing.message.find("$LATER"); at != std::string::npos) phrasing.message.replace(at, 6, line);
    }
    // A tuple pattern, or a destructuring `is T(a, b)`, whose value a
    // structured binding cannot take apart; outside a template the binding
    // that `destructurable` leaves out is still checked.
    if (primary.level >= DiagnosticsEngine::Error && offset && !header) {
        if (const auto [names, tuple] = inspect_destructuring(main_.text, *offset); !names.empty()) {
            const auto count = std::ranges::count(names, ',') + 1;
            auto type = undecomposed_type(primary);
            if (type.starts_with("const ")) type.erase(0, 6);
            phrasing = {.code = "invalid-inspect",
                        .message = (tuple ? "the tuple pattern '(" + names + ")' cannot take apart the subject"
                                          : "the destructuring '(" + names + ")' cannot take apart its value") +
                            (type.empty() ? std::string{} : ", of type '" + type + "',") +
                            " which is not a tuple-like type, an array or an aggregate of " + std::to_string(count) +
                            " elements"};
        }
    }
    // A destructured name passed `inout` at its last use, as the translator
    // words it (flow/last_use.cpp `report_inout`).
    if (phrasing.code == "inout-last-use" && offset && !header) {
        if (const auto name = trait_holders(main_.text, *offset, "inout_element<").name; !name.empty()) {
            phrasing.message = "'" + name + "' is passed 'inout' at its last use, so the value the call leaves in "
                "it is never used - to discard it, add '_ = " + name + ";' after the call";
        }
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
                                          primary.offset ? FileID{} : header_file(primary.header->first)};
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
    if (phrasing.at == phrased::place::range && primary.range && !header) {
        if (auto better = places.at(*primary.range)) place = better;
    }
    if (phrasing.at == phrased::place::argument && context != nullptr && primary.offset && !header) {
        auto finder = call_finder{context->getSourceManager(), *primary.offset};
        finder.TraverseDecl(context->getTranslationUnitDecl());
        if (const auto* value = finder.argument(phrasing.argument)) {
            if (const auto at = main_offset(context->getSourceManager(), value->getBeginLoc())) {
                if (auto better = places.at(*at)) place = better;
            }
        }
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
    for (const auto& note : header || call ? std::span<const clang_report>{} : std::span{group.notes}) {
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
    if (std::ranges::none_of(output, same)) output.push_back(std::move(result));
}

auto diag_translator::results() -> compiled_translation {
    for (; translated_ < groups_.size(); ++translated_) translate_group(groups_[translated_], nullptr);
    // Clang warns of a constant that a braced initialization, an error, narrows.
    const auto drop_narrowed = [](std::vector<diagnostic>& diagnostics) {
        std::erase_if(diagnostics, [&](const diagnostic& value) {
            return value.code == "compiler-warning" && value.message.starts_with("implicit conversion from ") &&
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

auto compiled_translation::has_errors() const -> bool {
    const auto error = [](const diagnostic& value) { return value.severity == diagnostic_severity::error; };
    return std::ranges::any_of(diagnostics, error) ||
        std::ranges::any_of(headers, [&](const auto& list) { return std::ranges::any_of(list, error); }) ||
        std::ranges::any_of(elsewhere, [](const clang_diagnostic& value) {
            return value.severity >= clang_severity::error;
        });
}

auto compile_lowered(const clang_session& session, const lowered_unit& lowered, const std::string& path,
                     const std::vector<clang_file>& files, const compile_options& options) -> compiled_translation {
    auto translator = diag_translator{lowered};
    auto next = std::optional<decisions>{};
    auto sites = std::vector<decided_site>{};
    const auto run = clang_run_options{
        .object = options.object,
        .debug_info = options.debug_info,
        .optimization = options.optimization,
        .begin = [&](ASTContext& context) { translator.begin(context); },
        .analyze = [&](ASTContext& context, Sema& sema) {
            translator.translate(context, sema);
            // A parse without errors decides nothing, since every last use it moves compiles.
            if (options.decided && context.getDiagnostics().hasErrorOccurred()) {
                auto decided = decide(context, sema, lowered, translator.error_places(), *options.decided, sites);
                if (decided != *options.decided) {
                    next = std::move(decided);
                    return;
                }
            }
            report_unknown_holders(context, lowered);
            report_declared_noexcept(sema, lowered);
            translator.translate(context, sema);
            report_delete_through_base(context, lowered);
            if (options.analyze) options.analyze(*bind_facts(lowered, context));
        }};
    const auto compiled = run_clang(session, lowered.main.text, path, files, run, translator);
    auto result = translator.results();
    // A precompiled runtime that no longer matches its input files, or is
    // missing, fails every translation until the build makes it again.
    const auto& pch = session.pch_path().string();
    for (auto& value : result.elsewhere) {
        if (!pch.empty() && value.message.find(pch) != std::string::npos) {
            value.message += "; rebuild the precompiled runtime with 'cmake --build " +
                session.pch_path().parent_path().parent_path().parent_path().string() + "'";
        }
    }
    // A warning phrased as an error (`phrased::error`) fails the compile too.
    const auto error = [](const diagnostic& value) { return value.severity == diagnostic_severity::error; };
    result.compiled = compiled && std::ranges::none_of(result.diagnostics, error) &&
        std::ranges::none_of(result.headers, [&](const auto& list) { return std::ranges::any_of(list, error); });
    result.next = std::move(next);
    result.sites = std::move(sites);
    return result;
}

}
