#pragma once

#include <cppfrontier/options.hpp>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Parses translated Cpp1 in process with Clang, against the runtime's
// precompiled header. This header only declares Clang's types, so code outside
// src/clang/ can include it without Clang's headers.

namespace clang {
class ASTUnit;
class CompilerInstance;
class CompilerInvocation;
class DiagnosticConsumer;
class PCHContainerOperations;
}
namespace llvm {
template <typename T> class IntrusiveRefCntPtr;
namespace vfs {
class FileSystem;
}
}

namespace cppfrontier {

enum class clang_severity : std::uint8_t { note, remark, warning, error, fatal };

// A diagnostic at its presumed location, which follows `#line` directives back
// to the Cpp2 source; line 0 when it has no location.
struct clang_diagnostic final {
    clang_severity severity = clang_severity::error;
    std::string file;
    std::uint32_t line = 0;
    std::uint32_t column = 0;
    std::string message;
};

// A file that Clang reads in place of the one at `path`, if any, such as a
// translated `.h2` header.
struct clang_file final {
    std::string path;
    std::string text;
};

class clang_diagnostic_collector;

// For src/clang/: runs `step`, called back from inside Clang, and keeps an
// exception in `error`, which the caller rethrows once Clang has returned.
// Clang is built without exceptions, so an exception that unwound through it
// would skip its cleanups, such as the parser's removal of its pragma handlers.
template <typename Step>
void contain_exception(std::exception_ptr& error, Step&& step) {
    if (error) return;
    try {
        std::forward<Step>(step)();
    }
    catch (...) {
        error = std::current_exception();
    }
}

struct clang_session_options final {
    // The -std value: "c++20", "c++23" or "c++2c" (also "c++26"), the standards
    // with a precompiled runtime.
    std::string standard = "c++23";
    // `include_all` and `import_all` define CPP2_INCLUDE_STD and CPP2_IMPORT_STD.
    standard_library_mode standard_library = standard_library_mode::inferred;
    // The directory of cpp2util.h; empty for this build's runtime/.
    std::filesystem::path runtime_directory;
    // The directory of the precompiled runtimes,
    // `<standard>[-include-std|-import-std]/cpp2util.pch`; empty for this build's.
    std::filesystem::path pch_directory;
    // Without it, every parse also parses the runtime's text.
    bool precompiled_runtime = true;
    // More Clang driver arguments, after the session's own.
    std::vector<std::string> extra_arguments;
};

// One parse: Clang's AST, with its Sema, and every diagnostic it reported.
class clang_unit final {
public:
    clang_unit();
    clang_unit(clang_unit&&) noexcept;
    auto operator=(clang_unit&&) noexcept -> clang_unit&;
    ~clang_unit();

    // Null when Clang could not run, such as for an unknown argument; the
    // diagnostics say why.
    [[nodiscard]] auto ast() const noexcept -> clang::ASTUnit*;
    [[nodiscard]] auto diagnostics() const noexcept -> const std::vector<clang_diagnostic>&;
    // The diagnostics of severity error or fatal.
    [[nodiscard]] auto error_count() const noexcept -> std::size_t;

private:
    friend class clang_session;

    // Declared first, so it outlives the AST, whose diagnostics engine reports to it.
    std::unique_ptr<clang_diagnostic_collector> collector_;
    std::unique_ptr<clang::ASTUnit> ast_;
};

// The arguments for one standard and standard library mode, reused by each parse.
class clang_session final {
public:
    explicit clang_session(clang_session_options options = {});

    // The precompiled runtime this session's parses include, or empty for none.
    [[nodiscard]] auto pch_path() const -> const std::filesystem::path& { return pch_path_; }

    // Parses `code` (-fsyntax-only, no error limit) as the file `path`, which
    // need not exist; it is C++ whatever its extension. Each of `files` replaces
    // the file at its path.
    [[nodiscard]] auto parse(std::string_view code, const std::string& path,
                             const std::vector<clang_file>& files = {}) const -> clang_unit;

    // For src/clang/: the compiler instance that `parse` would use, with the
    // driver's `arguments` added, such as `-c -o x.o`, and diagnostics reported to
    // `consumer`. Null when the arguments are invalid, which `consumer` is told.
    [[nodiscard]] auto instance(std::string_view code, const std::string& path,
                                const std::vector<clang_file>& files,
                                const std::vector<std::string>& arguments,
                                clang::DiagnosticConsumer& consumer) const
        -> std::unique_ptr<clang::CompilerInstance>;

    // For src/clang/: the invocation of `instance`, and in `file_system` the
    // file system it reads, which holds `code` and `files`. Null when the
    // arguments are invalid, which `consumer` is told.
    [[nodiscard]] auto invocation(std::string_view code, const std::string& path,
                                  const std::vector<clang_file>& files,
                                  const std::vector<std::string>& arguments,
                                  clang::DiagnosticConsumer& consumer,
                                  llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>& file_system) const
        -> std::shared_ptr<clang::CompilerInvocation>;
    [[nodiscard]] auto pch_operations() const -> const std::shared_ptr<clang::PCHContainerOperations>& {
        return pch_operations_;
    }

private:
    std::filesystem::path pch_path_;
    std::vector<std::string> arguments_;
    std::shared_ptr<clang::PCHContainerOperations> pch_operations_;
};

}
