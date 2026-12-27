#include "backend.hpp"

#include "diagnostic_collector.hpp"

#include <clang/AST/ASTConsumer.h>
#include <clang/CodeGen/CodeGenAction.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/FrontendAction.h>
#include <clang/Frontend/MultiplexConsumer.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/TargetSelect.h>

#include <exception>
#include <mutex>
#include <type_traits>

namespace cppfrontier {

namespace {

// Calls the analysis when the translation unit is complete, before the code
// generator, which follows it in a MultiplexConsumer, emits it.
class analysis_consumer final : public clang::ASTConsumer {
public:
    analysis_consumer(clang::CompilerInstance& instance, const clang_run_options& options,
                      std::exception_ptr& error)
        : instance_{instance}, options_{options}, error_{error} {}

    void HandleTranslationUnit(clang::ASTContext& context) override {
        if (!options_.analyze || !instance_.hasSema()) return;
        contain_exception(error_, [&] { options_.analyze(context, instance_.getSema()); });
    }

private:
    clang::CompilerInstance& instance_;
    const clang_run_options& options_;
    std::exception_ptr& error_;
};

// The analysis, then for an EmitObjAction the code generator.
template <typename Action>
class analyzed_action final : public Action {
public:
    analyzed_action(const clang_run_options& options, std::exception_ptr& error)
        : options_{options}, error_{error} {}

protected:
    auto CreateASTConsumer(clang::CompilerInstance& instance, llvm::StringRef file)
        -> std::unique_ptr<clang::ASTConsumer> override {
        if (options_.begin) contain_exception(error_, [&] { options_.begin(instance.getASTContext()); });
        if (error_) return nullptr;
        auto consumers = std::vector<std::unique_ptr<clang::ASTConsumer>>{};
        consumers.push_back(std::make_unique<analysis_consumer>(instance, options_, error_));
        if constexpr (std::is_same_v<Action, clang::EmitObjAction>) {
            auto code_generator = Action::CreateASTConsumer(instance, file);
            if (!code_generator) return nullptr;
            consumers.push_back(std::move(code_generator));
        }
        return std::make_unique<clang::MultiplexConsumer>(std::move(consumers));
    }

private:
    const clang_run_options& options_;
    std::exception_ptr& error_;
};

}

auto run_clang(const clang_session& session, std::string_view code, const std::string& path,
               const std::vector<clang_file>& files, const clang_run_options& options,
               clang::DiagnosticConsumer& consumer) -> bool {
    auto arguments = std::vector<std::string>{};
    if (options.object.empty()) {
        arguments.emplace_back("-fsyntax-only");
    }
    else {
        static auto targets = std::once_flag{};
        std::call_once(targets, [] {
            llvm::InitializeNativeTarget();
            llvm::InitializeNativeTargetAsmPrinter();
            llvm::InitializeNativeTargetAsmParser();
        });
        arguments.insert(arguments.end(), {"-c", "-o", options.object.string()});
        if (!options.optimization.empty()) arguments.push_back(options.optimization);
    }
    if (options.debug_info) arguments.emplace_back("-g");
    auto instance = session.instance(code, path, files, arguments, consumer);
    if (!instance) return false;
    // The optimization level is code generation's only: the translation is
    // parsed as the precompiled runtime was, at -O0, since Clang requires
    // their predefined macros to match.
    auto& language = instance->getLangOpts();
    language.Optimize = false;
    language.OptimizeSize = false;
    language.NoInlineDefine = true;
    auto error = std::exception_ptr{};
    auto result = false;
    if (options.object.empty()) {
        auto action = analyzed_action<clang::ASTFrontendAction>{options, error};
        result = instance->ExecuteAction(action) && !instance->getDiagnostics().hasErrorOccurred();
    }
    else {
        auto action = analyzed_action<clang::EmitObjAction>{options, error};
        result = instance->ExecuteAction(action);
    }
    instance.reset();
    if (error) std::rethrow_exception(error);
    return result;
}

auto compile_object(const clang_session& session, std::string_view code, const std::string& path,
                    const std::vector<clang_file>& files, const std::filesystem::path& object,
                    const clang_object_options& options) -> clang_object {
    auto collector = clang_diagnostic_collector{};
    auto result = clang_object{};
    result.written = run_clang(session, code, path, files,
                               {.object = object,
                                .debug_info = options.debug_info,
                                .optimization = options.optimization,
                                .analyze = options.analyze},
                               collector);
    result.diagnostics = std::move(collector.diagnostics);
    return result;
}

auto link_executable(const std::vector<std::filesystem::path>& objects,
                     const std::filesystem::path& executable) -> std::string {
    auto arguments = std::vector<std::string>{CPPFRONTIER_CLANG_EXECUTABLE, "-o", executable.string()};
    for (const auto& object : objects) arguments.push_back(object.string());
    auto references = std::vector<llvm::StringRef>(arguments.begin(), arguments.end());
    auto message = std::string{};
    const auto status = llvm::sys::ExecuteAndWait(CPPFRONTIER_CLANG_EXECUTABLE, references, std::nullopt, {}, 0, 0,
                                                  &message);
    if (status == 0) return {};
    return message.empty() ? "clang++ exited with status " + std::to_string(status) : message;
}

}
