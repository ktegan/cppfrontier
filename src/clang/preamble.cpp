#include "preamble.hpp"

#include "binder.hpp"
#include "diag.hpp"
#include "diagnostic_collector.hpp"

#include <clang/AST/ASTConsumer.h>
#include <clang/AST/Decl.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/CompilerInvocation.h>
#include <clang/Frontend/FrontendAction.h>
#include <clang/Frontend/PrecompiledPreamble.h>
#include <clang/Lex/Lexer.h>
#include <clang/Lex/PreprocessorOptions.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/VirtualFileSystem.h>

#include <algorithm>
#include <exception>
#include <filesystem>
#include <map>

namespace cppfrontier {

using namespace clang;

namespace {

// Whether `declaration` defines a function, or holds one that does, at
// namespace scope.
auto defines_function(const Decl* declaration) -> bool {
    if (const auto* function = declaration->getAsFunction()) {
        return function->doesThisDeclarationHaveABody() || function->hasSkippedBody();
    }
    if (const auto* context = dyn_cast<DeclContext>(declaration);
        context != nullptr && (isa<NamespaceDecl>(declaration) || isa<LinkageSpecDecl>(declaration))) {
        return std::ranges::any_of(context->decls(), defines_function);
    }
    return false;
}

// Where a parse found the first function definition to precompile the text
// before, and whether `document_check_options::stop` ended it.
struct parse_outcome final {
    std::optional<std::uint32_t> definitions;
    bool stopped = false;
};

// Translates the diagnostics and binds the facts when the parse ends, and
// skips the function bodies of the main file outside the lines asked for
// and those of headers other than the lowered `.h2` ones, whose bodies the
// typed checks of the main file follow into.
class check_consumer final : public ASTConsumer {
public:
    check_consumer(CompilerInstance& instance, diag_translator& translator, const lowered_unit& lowered,
                   const document_check_options& options, std::exception_ptr& error, parse_outcome& outcome)
        : instance_{instance}, translator_{translator}, lowered_{lowered}, options_{options}, error_{error},
          outcome_{outcome} {}

    // Whether `options_.stop` ends the parse.
    auto stop() -> bool {
        outcome_.stopped = options_.stop && options_.stop();
        return outcome_.stopped;
    }

    // Finds where the first top-level declaration of the main file that
    // defines a function begins, after the last include of the main file
    // whose declarations it reads if one follows it, so that a header
    // included after a definition is in the declarations' preamble.
    bool HandleTopLevelDecl(DeclGroupRef group) override {
        if (stop()) return false;
        const auto& sources = instance_.getSourceManager();
        for (const auto* declaration : group) {
            const auto [file, offset] = sources.getDecomposedExpansionLoc(declaration->getBeginLoc());
            if (file.isInvalid()) continue;
            if (file == sources.getMainFileID()) {
                if (!after_ && offset > included_ && defines_function(declaration)) {
                    after_ = offset;
                    if (!first_) first_ = offset;
                }
            }
            else if (const auto at = included_at(sources, file); at && *at > included_) {
                included_ = *at;
                if (after_ && *after_ < *at) after_.reset();
            }
        }
        outcome_.definitions = after_ ? after_ : first_;
        return true;
    }

    void HandleTranslationUnit(ASTContext& context) override {
        if (stop()) return;
        contain_exception(error_, [&] {
            translator_.translate(context);
            if (options_.analyze) options_.analyze(*bind_facts(lowered_, context));
        });
    }

    bool shouldSkipFunctionBody(Decl* declaration) override {
        if (options_.bodies.empty()) return false;
        const auto& sources = instance_.getSourceManager();
        // An abbreviated function template's implicit template parameters
        // have no location; its name has.
        const auto begin = declaration->getBeginLoc();
        const auto location = sources.getExpansionLoc(begin.isValid() ? begin : declaration->getLocation());
        if (!sources.isWrittenInMainFile(location)) return !lowered_header(sources, sources.getFileID(location));
        const auto line = sources.getPresumedLineNumber(location);
        return std::ranges::none_of(options_.bodies, [&](const auto& lines) {
            return lines.first <= line && line <= lines.second;
        });
    }

private:
    CompilerInstance& instance_;
    diag_translator& translator_;
    const lowered_unit& lowered_;
    const document_check_options& options_;
    std::exception_ptr& error_;
    parse_outcome& outcome_;
    // The first definition, the first after the last include, and where
    // that include is.
    std::optional<std::uint32_t> first_;
    std::optional<std::uint32_t> after_;
    std::uint32_t included_ = 0;

    // Where the main file includes `file`, directly or not.
    [[nodiscard]] static auto included_at(const SourceManager& sources, FileID file) -> std::optional<std::uint32_t> {
        while (true) {
            const auto location = sources.getIncludeLoc(file);
            if (location.isInvalid()) return std::nullopt;
            const auto [including, offset] = sources.getDecomposedExpansionLoc(location);
            if (including == sources.getMainFileID()) return offset;
            file = including;
        }
    }
    std::map<FileID, bool> lowered_headers_;

    [[nodiscard]] auto lowered_header(const SourceManager& sources, FileID file) -> bool {
        const auto [found, added] = lowered_headers_.try_emplace(file, false);
        if (!added) return found->second;
        const auto entry = sources.getFileEntryRefForID(file);
        found->second = entry && std::ranges::any_of(lowered_.headers, [&](const lowered_file& header) {
            const auto path = sources.getFileManager().getOptionalFileRef(header.path);
            return path && &path->getFileEntry() == &entry->getFileEntry();
        });
        return found->second;
    }
};

class check_action final : public ASTFrontendAction {
public:
    check_action(diag_translator& translator, const lowered_unit& lowered, const document_check_options& options,
                 std::exception_ptr& error, parse_outcome& outcome)
        : translator_{translator}, lowered_{lowered}, options_{options}, error_{error}, outcome_{outcome} {}

protected:
    auto CreateASTConsumer(CompilerInstance& instance, llvm::StringRef) -> std::unique_ptr<ASTConsumer> override {
        contain_exception(error_, [&] { translator_.begin(instance.getASTContext()); });
        if (error_) return nullptr;
        return std::make_unique<check_consumer>(instance, translator_, lowered_, options_, error_, outcome_);
    }

private:
    diag_translator& translator_;
    const lowered_unit& lowered_;
    const document_check_options& options_;
    std::exception_ptr& error_;
    parse_outcome& outcome_;
};

// Where the main file's declarations end, before the top-level declaration
// at `offset`: at the start of its line, before the `#line` directives
// that place it.
auto declarations_end(std::string_view text, std::uint32_t offset) -> std::uint32_t {
    auto end = text.rfind('\n', offset == 0 ? 0 : offset - 1);
    end = end == std::string_view::npos ? 0 : end + 1;
    while (end > 0) {
        const auto previous = text.rfind('\n', end - 2);
        const auto begin = previous == std::string_view::npos ? 0 : previous + 1;
        if (!text.substr(begin, end - begin).starts_with("#line ")) break;
        end = begin;
    }
    return static_cast<std::uint32_t>(end);
}

// The files of a preamble, which the file system serves without a
// modification time, so that the preamble cannot tell that one changed.
auto same_files(const std::vector<clang_file>& a, const std::vector<clang_file>& b) -> bool {
    return std::ranges::equal(a, b, [](const clang_file& x, const clang_file& y) {
        return x.path == y.path && x.text == y.text;
    });
}

}

struct document_checker::state final {
    // A precompiled prefix of the main file, with the files that replaced
    // those at their paths when it was built.
    struct prefix final {
        std::optional<PrecompiledPreamble> preamble;
        std::vector<clang_file> files;

        [[nodiscard]] auto reusable(const CompilerInvocation& invocation, const llvm::MemoryBuffer& buffer,
                                    const PreambleBounds& bounds, llvm::vfs::FileSystem& file_system,
                                    const std::vector<clang_file>& current) const -> bool {
            return preamble && same_files(files, current) && preamble->CanReuse(invocation, buffer, bounds, file_system);
        }
    };
    // The leading directives.
    prefix directives;
    // The text before the first function definition, or before the first
    // one after the included files' declarations: the directives, the
    // declarations and any bodies before an include, which an edit of a
    // later function body leaves the same unless it moves the lines of a
    // declaration.
    prefix declarations;
    // That text as the last parse found it, and one with no preamble of its
    // own: within the directives, or with diagnostics.
    std::string declared;
    std::string refused;
    // The hash of the text the declarations' preamble was built from.
    std::size_t built = 0;
    std::size_t builds = 0;

    // Whether the declarations' preamble holds `declared`, reused or else,
    // if `may_build`, built, unless the text is `refused`.
    auto declare(const CompilerInvocation& invocation, const llvm::MemoryBuffer& buffer,
                 const llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>& file_system, const clang_session& session,
                 const std::vector<clang_file>& files, bool may_build) -> bool {
        const auto bounds = PreambleBounds{static_cast<unsigned>(declared.size()), true};
        if (declarations.reusable(invocation, buffer, bounds, *file_system, files)) return true;
        if (!may_build || declared == refused) return false;
        built = std::hash<std::string>{}(declared);
        if (build(invocation, buffer, bounds, file_system, session, files, declarations)) return true;
        refused = declared;
        return false;
    }

    // A preamble of the first `bounds` bytes of `buffer`, or none when
    // building it reported a warning or an error: they are reported only
    // while it is built, so each check parses those lines again instead.
    auto build(const CompilerInvocation& invocation, const llvm::MemoryBuffer& buffer, const PreambleBounds& bounds,
               const llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>& file_system, const clang_session& session,
               const std::vector<clang_file>& files, prefix& result) -> bool {
        result.preamble.reset();
        ++builds;
        result.files = files;
        auto collector = clang_diagnostic_collector{};
        auto diagnostic_options = DiagnosticOptions{};
        // The instance that builds the preamble holds a reference.
        const auto diagnostics = llvm::makeIntrusiveRefCnt<DiagnosticsEngine>(
            llvm::makeIntrusiveRefCnt<DiagnosticIDs>(), diagnostic_options, &collector, false);
        auto callbacks = PreambleCallbacks{};
        auto made = PrecompiledPreamble::Build(invocation, &buffer, bounds, *diagnostics, file_system,
                                               session.pch_operations(), true, "", callbacks);
        const auto reported = std::ranges::any_of(collector.diagnostics, [](const clang_diagnostic& value) {
            return value.severity >= clang_severity::warning;
        });
        if (made && !reported) result.preamble = std::move(*made);
        return result.preamble.has_value();
    }
};

document_checker::document_checker(const clang_session& session)
    : session_{&session}, state_{std::make_unique<state>()} {}
document_checker::document_checker(document_checker&&) noexcept = default;
auto document_checker::operator=(document_checker&&) noexcept -> document_checker& = default;
document_checker::~document_checker() = default;

auto document_checker::check(const lowered_unit& lowered, const std::string& path,
                             const std::vector<clang_file>& files, const document_check_options& options)
    -> std::optional<compiled_translation> {
    auto translator = diag_translator{lowered};
    auto file_system = llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>{};
    auto invocation = session_->invocation(lowered.main.text, path, files, {"-fsyntax-only"}, translator,
                                           file_system);
    if (!invocation) return translator.results();
    invocation->getLangOpts().PCHInstantiateTemplates = true;
    const auto main = std::filesystem::absolute(path).string();
    auto buffer = llvm::MemoryBuffer::getMemBufferCopy(lowered.main.text, main);
    auto bounds = ComputePreambleBounds(invocation->getLangOpts(), *buffer, 0);
    auto& state = *state_;
    // The declarations' preamble, when its text is the one the last parse
    // found. Only a check of every body, which is not one an edit waits
    // for, builds it: an edit that moves the lines of a declaration changes
    // it, and the next edit would wait for the build.
    const PrecompiledPreamble* used = nullptr;
    const auto& declared = state.declared;
    if (declared.size() > bounds.Size && lowered.main.text.starts_with(declared) &&
        state.declare(*invocation, *buffer, file_system, *session_, files, options.bodies.empty())) {
        bounds = {static_cast<unsigned>(declared.size()), true};
        used = &*state.declarations.preamble;
    }
    if (used == nullptr && bounds.Size > 0) {
        if (state.directives.reusable(*invocation, *buffer, bounds, *file_system, files) ||
            state.build(*invocation, *buffer, bounds, file_system, *session_, files, state.directives)) {
            used = &*state.directives.preamble;
        }
    }
    if (used != nullptr) {
        // The instance owns the buffer it reads the main file from.
        invocation->getPreprocessorOpts().RetainRemappedFileBuffers = false;
        used->AddImplicitPreamble(*invocation, file_system, buffer.release());
    }
    invocation->getFrontendOpts().SkipFunctionBodies = !options.bodies.empty();
    auto error = std::exception_ptr{};
    auto compiled = false;
    auto outcome = parse_outcome{};
    {
        auto instance = CompilerInstance{std::move(invocation), session_->pch_operations()};
        instance.createDiagnostics(*file_system, &translator, false);
        instance.createFileManager(file_system);
        auto action = check_action{translator, lowered, options, error, outcome};
        compiled = instance.ExecuteAction(action) && !instance.getDiagnostics().hasErrorOccurred();
    }
    if (error) std::rethrow_exception(error);
    if (outcome.stopped) return std::nullopt;
    state.declared = lowered.main.text.substr(
        0, outcome.definitions ? declarations_end(lowered.main.text, *outcome.definitions) : 0);
    auto result = translator.results();
    result.compiled = compiled;
    return result;
}

auto document_checker::prepare_pending() const -> bool {
    const auto& state = *state_;
    return !state.declared.empty() && state.declared != state.refused &&
           std::hash<std::string>{}(state.declared) != state.built;
}

auto document_checker::prepare(const lowered_unit& lowered, const std::string& path,
                               const std::vector<clang_file>& files) -> void {
    if (!prepare_pending()) return;
    auto& state = *state_;
    auto translator = diag_translator{lowered};
    auto file_system = llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>{};
    auto invocation = session_->invocation(lowered.main.text, path, files, {"-fsyntax-only"}, translator,
                                           file_system);
    if (invocation) {
        invocation->getLangOpts().PCHInstantiateTemplates = true;
        const auto buffer =
            llvm::MemoryBuffer::getMemBufferCopy(lowered.main.text, std::filesystem::absolute(path).string());
        const auto bounds = ComputePreambleBounds(invocation->getLangOpts(), *buffer, 0);
        if (state.declared.size() > bounds.Size && lowered.main.text.starts_with(state.declared) &&
            state.declare(*invocation, *buffer, file_system, *session_, files, true)) {
            return;
        }
    }
    state.refused = state.declared;
}

auto document_checker::preamble_size() const -> std::size_t {
    auto size = std::size_t{0};
    for (const auto* value : {&state_->directives, &state_->declarations}) {
        if (value->preamble) size += value->preamble->getSize();
    }
    return size + state_->declared.size() + state_->refused.size();
}

auto document_checker::preamble_builds() const -> std::size_t { return state_->builds; }

}
