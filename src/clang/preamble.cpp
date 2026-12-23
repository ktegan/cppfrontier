#include "preamble.hpp"

#include "binder.hpp"
#include "decide.hpp"
#include "declared_noexcept.hpp"
#include "delete_through_base.hpp"
#include "unknown_holder.hpp"
#include "diag.hpp"
#include "diagnostic_collector.hpp"

#include <clang/AST/ASTConsumer.h>
#include <clang/AST/Decl.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Basic/SourceManagerInternals.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/CompilerInvocation.h>
#include <clang/Frontend/FrontendAction.h>
#include <clang/Frontend/PrecompiledPreamble.h>
#include <clang/Lex/Lexer.h>
#include <clang/Lex/PreprocessorOptions.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/VirtualFileSystem.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <exception>
#include <filesystem>
#include <future>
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
    // Whether the lines of a moved preamble could not be placed, so that
    // nothing was parsed.
    bool unplaced = false;
    // The decisions of another round (`document_check_options::decided`).
    std::optional<decisions> next;
    std::vector<decided_site> sites;
};

// A line of lowered text, with its line break, from `at`.
auto line_from(std::string_view text, std::size_t at) -> std::string_view {
    const auto end = text.find('\n', at);
    return text.substr(at, end == std::string_view::npos ? std::string_view::npos : end + 1 - at);
}

// Whether a lowered line only places the lines after it: a blank line or a
// `#line` directive.
auto placing(std::string_view line) -> bool { return line == "\n" || line.starts_with("#line "); }

// The number of a `#line` directive, and the rest of the line: the file it
// names, if any, with the line break.
auto line_directive(std::string_view line) -> std::pair<std::uint32_t, std::string_view> {
    line.remove_prefix(6);
    auto number = std::uint32_t{0};
    while (!line.empty() && line.front() >= '0' && line.front() <= '9') {
        number = number * 10 + static_cast<std::uint32_t>(line.front() - '0');
        line.remove_prefix(1);
    }
    return {number, line};
}

// Whether a text whose lines are placed otherwise, as `moved_prefix` finds,
// means the same as `text`: it has `#line` directives, and no raw string
// literal, line splice or source location whose meaning a moved line
// changes.
auto movable(std::string_view text) -> bool {
    constexpr std::string_view unsafe[] = {"R\"", "\\\n", "__LINE__", "source_location", "__builtin_LINE"};
    return text.find("\n#line ") != std::string_view::npos &&
           std::ranges::none_of(unsafe, [&](std::string_view value) { return text.find(value) != text.npos; });
}

// How a text lines up with `built`, a declarations' preamble's text, when
// the two differ only in blank lines and `#line` directives, as an edit
// that moves lines makes them: where the text's own prefix ends, before the
// `#line` directives of its next line, and where each other line of `built`
// is in the text, and on which source line.
struct moved_prefix final {
    struct line final {
        std::uint32_t old_begin = 0;
        std::uint32_t new_begin = 0;
        std::uint32_t length = 0;
        // Its line in `built`, and where the text presumes it, after a
        // `#line` that names the file or not.
        std::uint32_t physical = 0;
        std::uint32_t presumed = 0;
        bool named = false;
    };
    std::uint32_t end = 0;
    std::vector<line> lines;
    // The file the `#line` directives name.
    std::string file;
};

auto move_prefix(std::string_view built, std::string_view text) -> std::optional<moved_prefix> {
    auto result = moved_prefix{};
    auto name = std::optional<std::string_view>{};
    // The rest of a `#line`, which each that names a file names alike.
    const auto same_name = [&](std::string_view rest) {
        if (rest == "\n") return true;
        if (!name) name = rest;
        return rest == *name;
    };
    auto old_at = std::size_t{0};
    auto new_at = std::size_t{0};
    auto physical = std::uint32_t{1};
    auto presumed = std::uint32_t{1};
    auto named = false;
    while (true) {
        for (auto line = line_from(built, old_at); old_at < built.size() && placing(line);
             line = line_from(built, old_at)) {
            if (line.starts_with('#') && !same_name(line_directive(line).second)) return std::nullopt;
            old_at += line.size();
            ++physical;
        }
        auto line = line_from(text, new_at);
        auto run = std::optional<std::size_t>{};
        for (; new_at < text.size() && placing(line); line = line_from(text, new_at)) {
            if (line.starts_with('#')) {
                const auto [number, rest] = line_directive(line);
                if (!same_name(rest)) return std::nullopt;
                presumed = number;
                named = named || rest != "\n";
                run = run.value_or(new_at);
            }
            else {
                ++presumed;
                run.reset();
            }
            new_at += line.size();
        }
        if (new_at == text.size()) return std::nullopt;
        if (old_at == built.size()) {
            // The text's next line has a `#line` that names the file, so
            // that what follows does not depend on the lines before.
            result.end = static_cast<std::uint32_t>(run.value_or(new_at));
            if (!run || line_directive(line_from(text, *run)).second == "\n") return std::nullopt;
            break;
        }
        if (line != line_from(built, old_at)) return std::nullopt;
        result.lines.push_back({static_cast<std::uint32_t>(old_at), static_cast<std::uint32_t>(new_at),
                                static_cast<std::uint32_t>(line.size()), physical, presumed, named});
        old_at += line.size();
        new_at += line.size();
        ++physical;
        ++presumed;
    }
    // A file name with an escape is not unescaped here.
    if (name) {
        auto value = name->substr(0, name->size() - 1);
        if (!value.starts_with(" \"") || !value.ends_with('"') || value.find('\\') != value.npos) return std::nullopt;
        result.file = std::string{value.substr(2, value.size() - 3)};
    }
    return result;
}

// Whether two prefixes are the same but for blank lines and `#line`
// directives, which name one file.
auto same_lines(std::string_view a, std::string_view b) -> bool {
    auto name = std::optional<std::string_view>{};
    auto at = std::array<std::size_t, 2>{};
    const auto texts = std::array{a, b};
    while (true) {
        for (auto side = 0; side < 2; ++side) {
            for (auto line = line_from(texts[side], at[side]); at[side] < texts[side].size() && placing(line);
                 line = line_from(texts[side], at[side])) {
                if (const auto rest = line.starts_with('#') ? line_directive(line).second : "\n"; rest != "\n") {
                    if (name && rest != *name) return false;
                    name = rest;
                }
                at[side] += line.size();
            }
        }
        if (at[0] == a.size() || at[1] == b.size()) return at[0] == a.size() && at[1] == b.size();
        const auto line = line_from(a, at[0]);
        if (line != line_from(b, at[1])) return false;
        at[0] += line.size();
        at[1] += line.size();
    }
}

// Where an offset of the text is in the text that `moved` lines up with
// `built`, followed by the rest of the text: the same character of the same
// line, or else the start of the next line that is not a placing one.
auto moved_offset(const moved_prefix& moved, std::size_t built, std::uint32_t offset) -> std::uint32_t {
    if (offset >= moved.end) return offset - moved.end + static_cast<std::uint32_t>(built);
    const auto next = std::ranges::upper_bound(moved.lines, offset, {}, &moved_prefix::line::new_begin);
    if (next != moved.lines.begin()) {
        const auto& line = *std::prev(next);
        if (offset < line.new_begin + line.length) return line.old_begin + offset - line.new_begin;
    }
    return next != moved.lines.end() ? next->old_begin : static_cast<std::uint32_t>(built);
}

// `lowered` with `built` in place of the start of its main file's text that
// `moved` lines up with it.
auto moved_unit(const lowered_unit& lowered, const std::string& built, const moved_prefix& moved) -> lowered_unit {
    auto result = lowered;
    auto& main = result.main;
    main.text = built + lowered.main.text.substr(moved.end);
    for (auto& range : main.map) {
        range.begin = moved_offset(moved, built.size(), range.begin);
        range.end = moved_offset(moved, built.size(), range.end);
    }
    for (auto& mark : main.lines) mark.offset = moved_offset(moved, built.size(), mark.offset);
    return result;
}

// Places the lines of the preamble's part of the main file where `moved`
// says the text presumes them, in place of its `#line` directives': each
// line entry begins at the line break before the line it places.
auto place_lines(SourceManager& sources, const moved_prefix& moved) -> bool {
    const auto preamble = sources.getPreambleFileID();
    if (preamble.isInvalid() || !sources.getSLocEntry(preamble).getFile().hasLineDirectives()) return false;
    const auto file = moved.file.empty() ? -1 : static_cast<int>(sources.getLineTableFilenameID(moved.file));
    auto entries = std::vector<LineEntry>{};
    // Without an entry, a line is where it is, in the file itself; after
    // one, the entry's line follows the line break it begins at.
    auto marker = std::uint32_t{0};
    for (const auto& line : moved.lines) {
        const auto placed = entries.empty() ? std::pair{line.physical, false}
            : std::pair{entries.back().LineNo + line.physical - marker - 1, entries.back().FilenameID != -1};
        if (placed == std::pair{line.presumed, line.named}) continue;
        if (line.old_begin == 0) return false;
        entries.push_back(LineEntry::get(line.old_begin - 1, line.presumed, line.named ? file : -1, SrcMgr::C_User, 0));
        marker = line.physical - 1;
    }
    auto& table = sources.getLineTable();
    const auto found = std::ranges::find_if(table, [&](const auto& value) { return value.first == preamble; });
    if (found == table.end()) return false;
    found->second = std::move(entries);
    return true;
}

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
            if (options_.decided && context.getDiagnostics().hasErrorOccurred()) {
                translator_.translate(context, instance_.getSema());
                auto decided = decide(context, instance_.getSema(), lowered_, translator_.error_places(),
                                      *options_.decided, outcome_.sites);
                if (decided != *options_.decided) {
                    outcome_.next = std::move(decided);
                    return;
                }
            }
            report_unknown_holders(context, lowered_);
            report_declared_noexcept(instance_.getSema(), lowered_);
            report_delete_through_base(context, lowered_);
            translator_.translate(context, instance_.getSema());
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
                 std::exception_ptr& error, parse_outcome& outcome, const moved_prefix* moved)
        : translator_{translator}, lowered_{lowered}, options_{options}, error_{error}, outcome_{outcome},
          moved_{moved} {}

protected:
    // The preamble is loaded by now, and its lines are placed before the parse.
    void ExecuteAction() override {
        if (moved_ != nullptr && !place_lines(getCompilerInstance().getSourceManager(), *moved_)) {
            outcome_.unplaced = true;
            return;
        }
        ASTFrontendAction::ExecuteAction();
    }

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
    const moved_prefix* moved_;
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

// The leading comments and directives of `buffer`. Clang takes the text after
// them not to start a line when its first directive follows a comment on its line.
auto directive_bounds(const LangOptions& options, const llvm::MemoryBuffer& buffer) -> PreambleBounds {
    auto bounds = ComputePreambleBounds(options, buffer, 0);
    if (bounds.Size > 0 && buffer.getBuffer()[bounds.Size - 1] == '\n') bounds.PreambleEndsAtStartOfLine = true;
    return bounds;
}

// The files of a preamble, which the file system serves without a
// modification time, so that the preamble cannot tell that one changed.
auto same_files(const std::vector<clang_file>& a, const std::vector<clang_file>& b) -> bool {
    return std::ranges::equal(a, b, [](const clang_file& x, const clang_file& y) {
        return x.path == y.path && x.text == y.text;
    });
}

// A preamble of the first `bounds` bytes of `buffer`, or none when building
// it reported a warning or an error: they are reported only while it is
// built, so each check parses those lines again instead.
auto build_preamble(const CompilerInvocation& invocation, const llvm::MemoryBuffer& buffer,
                    const PreambleBounds& bounds, const llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>& file_system,
                    const std::shared_ptr<PCHContainerOperations>& operations) -> std::optional<PrecompiledPreamble> {
    auto collector = clang_diagnostic_collector{};
    auto diagnostic_options = DiagnosticOptions{};
    // The instance that builds the preamble holds a reference.
    const auto diagnostics = llvm::makeIntrusiveRefCnt<DiagnosticsEngine>(
        llvm::makeIntrusiveRefCnt<DiagnosticIDs>(), diagnostic_options, &collector, false);
    auto callbacks = PreambleCallbacks{};
    auto made = PrecompiledPreamble::Build(invocation, &buffer, bounds, *diagnostics, file_system, operations, true,
                                           "", callbacks);
    const auto reported = std::ranges::any_of(collector.diagnostics, [](const clang_diagnostic& value) {
        return value.severity >= clang_severity::warning;
    });
    if (!made || reported) return std::nullopt;
    return std::move(*made);
}

}

struct document_checker::state final {
    // A precompiled prefix of the main file, with its text and the files
    // that replaced those at their paths when it was built.
    struct prefix final {
        std::optional<PrecompiledPreamble> preamble;
        std::string text;
        std::vector<clang_file> files;
        // Whether a text that places its lines otherwise can reuse it.
        bool movable = false;

        [[nodiscard]] auto reusable(const CompilerInvocation& invocation, const llvm::MemoryBuffer& buffer,
                                    const PreambleBounds& bounds, llvm::vfs::FileSystem& file_system,
                                    const std::vector<clang_file>& current) const -> bool {
            return preamble && same_files(files, current) && preamble->CanReuse(invocation, buffer, bounds, file_system);
        }
        // Whether it holds what `text` does, with the lines placed otherwise.
        [[nodiscard]] auto holds(const std::string& other, const std::vector<clang_file>& current) const -> bool {
            if (!preamble || !same_files(files, current)) return false;
            return other == text || (movable && same_lines(text, other));
        }
    };
    // A declarations' preamble that a thread builds, of `text` with `files`.
    struct build final {
        std::string text;
        std::vector<clang_file> files;
        std::future<std::optional<PrecompiledPreamble>> result;
    };
    // The leading directives.
    prefix directives;
    // The text before the first function definition, or before the first
    // one after the included files' declarations: the directives, the
    // declarations and any bodies before an include, which an edit of a
    // later function body leaves the same but for the lines it moves.
    prefix declarations;
    std::optional<build> building;
    // That text as the last parse found it, with the files it read, and one
    // with no preamble of its own: within the directives, or with
    // diagnostics.
    std::string declared;
    std::vector<clang_file> declared_files;
    std::string refused;
    check_preamble last = check_preamble::none;

    // Keeps the preamble built, once it is, or when `wait`, once the build ends.
    auto adopt(bool wait) -> void {
        if (!building) return;
        if (!wait && building->result.wait_for(std::chrono::seconds{0}) != std::future_status::ready) return;
        if (auto made = building->result.get()) {
            declarations = {std::move(made), std::move(building->text), std::move(building->files), false};
            declarations.movable = movable(declarations.text);
        }
        else {
            refused = std::move(building->text);
        }
        building.reset();
    }

    auto build_directives(const CompilerInvocation& invocation, const llvm::MemoryBuffer& buffer,
                          const PreambleBounds& bounds,
                          const llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>& file_system,
                          const clang_session& session, const std::vector<clang_file>& files) -> bool {
        directives = {build_preamble(invocation, buffer, bounds, file_system, session.pch_operations()),
                      buffer.getBuffer().substr(0, bounds.Size).str(), files, false};
        return directives.preamble.has_value();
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
    auto& state = *state_;
    state.adopt(false);
    auto translator = diag_translator{lowered};
    auto file_system = llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>{};
    auto invocation = session_->invocation(lowered.main.text, path, files, {"-fsyntax-only"}, translator,
                                           file_system);
    if (!invocation) return translator.results();
    invocation->getLangOpts().PCHInstantiateTemplates = true;
    const auto main = std::filesystem::absolute(path).string();
    auto buffer = llvm::MemoryBuffer::getMemBufferCopy(lowered.main.text, main);
    auto bounds = directive_bounds(invocation->getLangOpts(), *buffer);
    // The declarations' preamble, when the text starts with its text, or
    // with it but for the lines it moves; it is built only by `prepare`.
    const PrecompiledPreamble* used = nullptr;
    auto moved = std::optional<moved_prefix>{};
    auto moved_lowered = std::optional<lowered_unit>{};
    auto moved_translator = std::optional<diag_translator>{};
    const auto& declarations = state.declarations;
    state.last = check_preamble::none;
    if (declarations.preamble && declarations.text.size() > bounds.Size) {
        const auto prefix = PreambleBounds{static_cast<unsigned>(declarations.text.size()), true};
        if (lowered.main.text.starts_with(declarations.text)) {
            if (declarations.reusable(*invocation, *buffer, prefix, *file_system, files)) {
                bounds = prefix;
                used = &*declarations.preamble;
                state.last = check_preamble::declarations;
            }
        }
        else if (declarations.movable && (moved = move_prefix(declarations.text, lowered.main.text))) {
            auto& unit = moved_lowered.emplace(moved_unit(lowered, declarations.text, *moved));
            auto moved_buffer = llvm::MemoryBuffer::getMemBufferCopy(unit.main.text, main);
            if (declarations.reusable(*invocation, *moved_buffer, prefix, *file_system, files)) {
                buffer = std::move(moved_buffer);
                bounds = prefix;
                used = &*declarations.preamble;
                moved_translator.emplace(unit);
                state.last = check_preamble::moved_declarations;
            }
            else {
                moved.reset();
                moved_lowered.reset();
            }
        }
    }
    if (used == nullptr && bounds.Size > 0) {
        if (state.directives.reusable(*invocation, *buffer, bounds, *file_system, files) ||
            state.build_directives(*invocation, *buffer, bounds, file_system, *session_, files)) {
            used = &*state.directives.preamble;
            state.last = check_preamble::directives;
        }
    }
    const auto& parsed = moved_lowered ? *moved_lowered : lowered;
    auto& reporter = moved_translator ? *moved_translator : translator;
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
        instance.createDiagnostics(*file_system, &reporter, false);
        instance.createFileManager(file_system);
        auto action = check_action{reporter, parsed, options, error, outcome, moved ? &*moved : nullptr};
        compiled = instance.ExecuteAction(action) && !instance.getDiagnostics().hasErrorOccurred();
    }
    if (error) std::rethrow_exception(error);
    if (outcome.unplaced) {
        // A preamble whose lines cannot be placed serves no text that moves them.
        state.declarations.movable = false;
        return check(lowered, path, files, options);
    }
    if (outcome.stopped) return std::nullopt;
    // Where the definitions begin in the text itself.
    auto definitions = outcome.definitions;
    if (definitions && moved) {
        definitions = *definitions < declarations.text.size()
            ? moved->end : *definitions - static_cast<std::uint32_t>(declarations.text.size()) + moved->end;
    }
    state.declared =
        lowered.main.text.substr(0, definitions ? declarations_end(lowered.main.text, *definitions) : 0);
    state.declared_files = files;
    auto result = reporter.results();
    result.compiled = compiled;
    result.next = std::move(outcome.next);
    result.sites = std::move(outcome.sites);
    return result;
}

auto document_checker::prepare_pending() const -> bool {
    const auto& state = *state_;
    return !state.building && !state.declared.empty() && state.declared != state.refused &&
           !state.declarations.holds(state.declared, state.declared_files);
}

auto document_checker::prepare(const lowered_unit& lowered, const std::string& path,
                               const std::vector<clang_file>& files, std::function<void()> before) -> void {
    if (!prepare_pending()) return;
    auto& state = *state_;
    auto translator = diag_translator{lowered};
    auto file_system = llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>{};
    auto invocation = session_->invocation(lowered.main.text, path, files, {"-fsyntax-only"}, translator,
                                           file_system);
    if (!invocation) {
        state.refused = state.declared;
        return;
    }
    invocation->getLangOpts().PCHInstantiateTemplates = true;
    auto buffer = llvm::MemoryBuffer::getMemBufferCopy(state.declared, std::filesystem::absolute(path).string());
    if (state.declared.size() <= directive_bounds(invocation->getLangOpts(), *buffer).Size ||
        !lowered.main.text.starts_with(state.declared)) {
        state.refused = state.declared;
        return;
    }
    // The thread has the invocation, the buffer and the file system to
    // itself, and Clang's instances that it makes.
    const auto bounds = PreambleBounds{static_cast<unsigned>(state.declared.size()), true};
    auto job = [invocation = std::move(invocation), buffer = std::move(buffer), file_system = std::move(file_system),
                operations = session_->pch_operations(), bounds, before = std::move(before)] {
        if (before) before();
        return build_preamble(*invocation, *buffer, bounds, file_system, operations);
    };
    state.building = state::build{state.declared, files, std::async(std::launch::async, std::move(job))};
}

auto document_checker::preparing() const -> bool { return state_->building.has_value(); }

auto document_checker::finish_preparing() -> void { state_->adopt(true); }

auto document_checker::preamble_size() const -> std::size_t {
    auto size = std::size_t{0};
    for (const auto* value : {&state_->directives, &state_->declarations}) {
        if (value->preamble) size += value->preamble->getSize() + value->text.size();
    }
    return size + state_->declared.size() + state_->refused.size();
}

auto document_checker::last_preamble() const -> check_preamble { return state_->last; }

}
