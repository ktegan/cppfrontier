#include "session.hpp"

#include "diagnostic_collector.hpp"

#include <clang/AST/Stmt.h>
#include <clang/Basic/Diagnostic.h>
#include <clang/Basic/DiagnosticFrontend.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Driver/Compilation.h>
#include <clang/Driver/Driver.h>
#include <clang/Driver/Job.h>
#include <clang/Frontend/ASTUnit.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/CompilerInvocation.h>
#include <clang/Serialization/PCHContainerOperations.h>
#include <clang/Tooling/Tooling.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <llvm/TargetParser/Host.h>

#include <algorithm>
#include <utility>

namespace cppfrontier {

namespace {

auto severity(clang::DiagnosticsEngine::Level level) -> clang_severity {
    switch (level) {
    case clang::DiagnosticsEngine::Ignored:
    case clang::DiagnosticsEngine::Note: return clang_severity::note;
    case clang::DiagnosticsEngine::Remark: return clang_severity::remark;
    case clang::DiagnosticsEngine::Warning: return clang_severity::warning;
    case clang::DiagnosticsEngine::Error: return clang_severity::error;
    case clang::DiagnosticsEngine::Fatal: return clang_severity::fatal;
    }
    return clang_severity::error;
}

}

void clang_diagnostic_collector::HandleDiagnostic(clang::DiagnosticsEngine::Level level,
                                                  const clang::Diagnostic& info) {
    DiagnosticConsumer::HandleDiagnostic(level, info);
    auto result = clang_diagnostic{.severity = severity(level)};
    llvm::SmallString<256> message;
    info.FormatDiagnostic(message);
    result.message = message.str().str();
    if (info.hasSourceManager() && info.getLocation().isValid()) {
        const auto& sources = info.getSourceManager();
        const auto presumed = sources.getPresumedLoc(sources.getExpansionLoc(info.getLocation()));
        if (presumed.isValid()) {
            result.file = presumed.getFilename();
            result.line = presumed.getLine();
            result.column = presumed.getColumn();
        }
    }
    diagnostics.push_back(std::move(result));
}

clang_unit::clang_unit() : collector_{std::make_unique<clang_diagnostic_collector>()} {}
clang_unit::clang_unit(clang_unit&&) noexcept = default;
auto clang_unit::operator=(clang_unit&&) noexcept -> clang_unit& = default;
clang_unit::~clang_unit() = default;

auto clang_unit::ast() const noexcept -> clang::ASTUnit* { return ast_.get(); }

auto clang_unit::diagnostics() const noexcept -> const std::vector<clang_diagnostic>& {
    return collector_->diagnostics;
}

auto clang_unit::error_count() const noexcept -> std::size_t {
    return static_cast<std::size_t>(
        std::ranges::count_if(collector_->diagnostics, [](const clang_diagnostic& value) {
            return value.severity >= clang_severity::error;
        }));
}

namespace {

// The precompiled runtime's directory name, as CMakeLists.txt builds it.
auto pch_variant(const std::string& standard, standard_library_mode library) -> std::string {
    switch (library) {
    case standard_library_mode::inferred: return standard;
    case standard_library_mode::include_all: return standard + "-include-std";
    case standard_library_mode::import_all: return standard + "-import-std";
    }
    return standard;
}

// A `.h2` header's translation, `x.h`, is parsed as the main file, where its
// own `#pragma once` does nothing and is not the program's mistake.
auto with_header_arguments(std::vector<std::string> arguments, const std::string& path) -> std::vector<std::string> {
    if (path.ends_with(".h")) arguments.emplace_back("-Wno-pragma-once-outside-header");
    return arguments;
}

}

clang_session::clang_session(clang_session_options options)
    : pch_operations_{std::make_shared<clang::PCHContainerOperations>()} {
    // Clang fills its table of statement class names on the first
    // getStmtClassName() without a lock, so a session fills it before its
    // parses, which may run on several threads.
    static const auto names_filled = clang::NullStmt{clang::SourceLocation{}}.getStmtClassName() != nullptr;
    static_cast<void>(names_filled);
    const auto runtime = options.runtime_directory.empty()
        ? std::filesystem::path{CPPFRONTIER_CLANG_RUNTIME_DIR} : options.runtime_directory;
    // c++26 is precompiled as c++2c, its name in GCC's spelling.
    const auto standard = options.standard == "c++26" ? std::string{"c++2c"} : options.standard;
    // An input file of the precompiled runtime whose modification time changed
    // matches it while its content does not.
    arguments_ = {"-std=" + standard, "-resource-dir", CPPFRONTIER_CLANG_RESOURCE_DIR,
                  "-I", runtime.string(), "-ferror-limit=0", "-Xclang", "-fvalidate-ast-input-files-content"};
    // The same macros as the precompiled runtime, which Clang requires.
    if (options.standard_library == standard_library_mode::include_all) {
        arguments_.emplace_back("-DCPP2_INCLUDE_STD=Yes");
    } else if (options.standard_library == standard_library_mode::import_all) {
        arguments_.emplace_back("-DCPP2_IMPORT_STD=Yes");
    }
    if (options.precompiled_runtime) {
        const auto directory = options.pch_directory.empty()
            ? std::filesystem::path{CPPFRONTIER_CLANG_PCH_DIR} : options.pch_directory;
        pch_path_ = directory / pch_variant(standard, options.standard_library) / "cpp2util.pch";
        // Defines cpp2util.h's include guard, so the file's own #include of it reads nothing.
        arguments_.insert(arguments_.end(), {"-include-pch", pch_path_.string()});
    }
    arguments_.insert(arguments_.end(), options.extra_arguments.begin(), options.extra_arguments.end());
    arguments_.insert(arguments_.end(), {"-x", "c++"});
}

auto clang_session::parse(std::string_view code, const std::string& path,
                          const std::vector<clang_file>& files) const -> clang_unit {
    auto result = clang_unit{};
    auto mappings = clang::tooling::FileContentMappings{};
    for (const auto& file : files) mappings.emplace_back(file.path, file.text);
    // The driver finds the standard library from the executable's installation, as clang++ does.
    result.ast_ = clang::tooling::buildASTFromCodeWithArgs(
        llvm::StringRef{code.data(), code.size()}, with_header_arguments(arguments_, path), path, CPPFRONTIER_CLANG_EXECUTABLE,
        pch_operations_, clang::tooling::getClangStripDependencyFileAdjuster(), mappings,
        result.collector_.get());
    return result;
}

auto clang_session::invocation(std::string_view code, const std::string& path,
                               const std::vector<clang_file>& files,
                               const std::vector<std::string>& arguments,
                               clang::DiagnosticConsumer& consumer,
                               llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>& file_system) const
    -> std::shared_ptr<clang::CompilerInvocation> {
    // `code` and `files` over the real file system; a relative path is the working directory's.
    const auto main = std::filesystem::absolute(path).string();
    auto memory = llvm::makeIntrusiveRefCnt<llvm::vfs::InMemoryFileSystem>();
    memory->addFile(main, 0, llvm::MemoryBuffer::getMemBufferCopy(llvm::StringRef{code.data(), code.size()}, main));
    for (const auto& file : files) {
        memory->addFile(file.path, 0, llvm::MemoryBuffer::getMemBufferCopy(file.text, file.path));
    }
    auto overlay = llvm::makeIntrusiveRefCnt<llvm::vfs::OverlayFileSystem>(llvm::vfs::getRealFileSystem());
    overlay->pushOverlay(memory);
    file_system = overlay;

    // The cc1 command that the driver runs for these arguments.
    auto driver_arguments = std::vector<const char*>{CPPFRONTIER_CLANG_EXECUTABLE};
    const auto session_arguments = with_header_arguments(arguments_, path);
    for (const auto& argument : session_arguments) driver_arguments.push_back(argument.c_str());
    for (const auto& argument : arguments) driver_arguments.push_back(argument.c_str());
    driver_arguments.push_back(main.c_str());
    auto driver_options = clang::DiagnosticOptions{};
    auto driver_diagnostics = clang::DiagnosticsEngine{
        llvm::makeIntrusiveRefCnt<clang::DiagnosticIDs>(), driver_options, &consumer, false};
    auto driver = clang::driver::Driver{CPPFRONTIER_CLANG_EXECUTABLE, llvm::sys::getDefaultTargetTriple(),
                                        driver_diagnostics, "clang LLVM compiler", overlay};
    const auto compilation = std::unique_ptr<clang::driver::Compilation>{driver.BuildCompilation(driver_arguments)};
    if (!compilation || driver_diagnostics.hasErrorOccurred()) return nullptr;
    const auto& jobs = compilation->getJobs();
    if (jobs.size() != 1) {
        driver_diagnostics.Report(clang::diag::err_fe_expected_compiler_job) << llvm::join(driver_arguments, " ");
        return nullptr;
    }
    auto result = std::make_shared<clang::CompilerInvocation>();
    if (!clang::CompilerInvocation::CreateFromArgs(*result, jobs.begin()->getArguments(), driver_diagnostics,
                                                   CPPFRONTIER_CLANG_EXECUTABLE)) {
        return nullptr;
    }
    result->getFrontendOpts().DisableFree = false;
    // The consumer reports the diagnostics; no "N errors generated" line.
    result->getDiagnosticOpts().ShowCarets = false;
    return result;
}

auto clang_session::instance(std::string_view code, const std::string& path,
                             const std::vector<clang_file>& files,
                             const std::vector<std::string>& arguments,
                             clang::DiagnosticConsumer& consumer) const
    -> std::unique_ptr<clang::CompilerInstance> {
    auto file_system = llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>{};
    auto made = invocation(code, path, files, arguments, consumer, file_system);
    if (!made) return nullptr;
    auto result = std::make_unique<clang::CompilerInstance>(std::move(made), pch_operations_);
    result->createDiagnostics(*file_system, &consumer, false);
    result->createFileManager(file_system);
    return result;
}

}
