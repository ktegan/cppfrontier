// diagnostics-check [-raw] file.cpp2...: compiles each file in process and
// checks that Clang's diagnostics on its translation come back as the Cpp2
// errors its `// expect-error: L:C [code]` lines list, and, when it has
// `// expect-warning: L:C [code]` lines, the warnings they list, exactly,
// each placed on the Cpp2 token L:C, and none outside the file. A file that
// expects no error must compile. `// cxx-std: c++26` selects
// the standard, and a first line `// experiment: name` enables one. With -raw, Clang's own diagnostics are printed too.
#include <cppfrontier/translator.hpp>

#include "../../src/clang/backend.hpp"
#include "../../src/clang/compile.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <string>

using namespace cppfrontier;

namespace {

auto expectations(const std::string& source, const std::string& kind) -> std::multiset<std::string> {
    const auto line = std::regex{"//\\s*expect-" + kind + R"(:\s*(\d+:\d+ \[[a-z0-9-]+\]))"};
    auto result = std::multiset<std::string>{};
    for (auto at = std::sregex_iterator{source.begin(), source.end(), line}; at != std::sregex_iterator{}; ++at) {
        result.insert((*at)[1]);
    }
    return result;
}

auto where(const source_span& span) -> std::string {
    return std::to_string(span.begin.line) + ":" + std::to_string(span.begin.column);
}

}

auto main(int argc, char** argv) -> int {
    auto raw = false;
    auto files = std::vector<std::filesystem::path>{};
    for (int index = 1; index < argc; ++index) {
        const auto argument = std::string{argv[index]};
        if (argument == "-raw") raw = true;
        else files.emplace_back(argument);
    }
    if (files.empty()) {
        std::cerr << "usage: diagnostics-check [-raw] file.cpp2...\n";
        return 2;
    }
    auto sessions = std::map<std::string, std::unique_ptr<clang_session>>{};
    auto passed = std::size_t{0};
    auto totals = diagnostic_counts{};
    auto notes = std::size_t{0};
    for (const auto& path : files) {
        auto stream = std::ifstream{path};
        auto buffer = std::stringstream{};
        buffer << stream.rdbuf();
        const auto source = buffer.str();
        const auto name = path.filename().string();
        std::cout << "== " << name << "\n";
        auto options = translation_options{};
        options.source_path = path.string();
        if (constexpr auto prefix = std::string_view{"// experiment: "}; source.starts_with(prefix)) {
            const auto experiment = source.substr(prefix.size(), source.find('\n') - prefix.size());
            if (!options.experiments.enable(experiment)) std::cout << "  no experiment '" << experiment << "'\n";
        }
        const auto translation = translator{}.translate_source(source, options);
        if (source.empty() || translation.has_errors()) {
            for (const auto& issue : translation.diagnostics) {
                std::cout << "  front end: " << where(issue.span) << " [" << issue.code << "] " << issue.message << "\n";
            }
            std::cout << "  FAIL: not translated\n";
            continue;
        }
        const auto standard = source.find("// cxx-std: c++26") != std::string::npos ? "c++2c" : "c++23";
        auto& session = sessions[standard];
        if (!session) session = std::make_unique<clang_session>(clang_session_options{.standard = standard});
        const auto cpp = path.stem().string() + ".cpp";
        if (raw) {
            const auto object = compile_object(*session, translation.lowered.main.text, cpp, {}, "/dev/null");
            for (const auto& value : object.diagnostics) {
                constexpr const char* severities[] = {"note", "remark", "warning", "error", "fatal"};
                std::cout << "  clang " << severities[static_cast<int>(value.severity)] << " " << value.file << ":"
                          << value.line << ":" << value.column << ": " << value.message.substr(0, 400) << "\n";
            }
        }
        const auto compiled = compile_lowered(*session, translation.lowered, cpp);
        auto got = std::multiset<std::string>{};
        auto warned = std::multiset<std::string>{};
        for (const auto& issue : compiled.diagnostics) {
            std::cout << "  " << name << ":" << where(issue.span) << ": " << severity_name(issue.severity) << ": "
                      << issue.message << " [" << issue.code << "]\n";
            for (const auto& note : issue.notes) {
                std::cout << "      note: " << where(note.span) << ": " << note.message << "\n";
            }
            notes += issue.notes.size();
            (issue.severity == diagnostic_severity::error ? got : warned)
                .insert(where(issue.span) + " [" + issue.code + "]");
        }
        for (const auto& value : compiled.elsewhere) {
            std::cout << "  elsewhere: " << value.file << ":" << value.line << ":" << value.column << ": "
                      << value.message << "\n";
        }
        const auto& counts = compiled.counts;
        totals.clang_reports += counts.clang_reports;
        totals.clang_notes += counts.clang_notes;
        totals.cascades += counts.cascades;
        totals.context_notes += counts.context_notes;
        totals.clang_text += counts.clang_text;
        const auto want = expectations(source, "error");
        const auto warnings = expectations(source, "warning");
        const auto ok = (!want.empty() || !warnings.empty()) && got == want &&
            (warnings.empty() || warned == warnings) && compiled.elsewhere.empty() && compiled.compiled == want.empty();
        passed += ok ? 1 : 0;
        if (!ok) {
            std::cout << "  FAIL: expected";
            for (const auto& value : want) std::cout << " " << value;
            for (const auto& value : warnings) std::cout << " warning " << value;
            std::cout << "\n";
        }
    }
    std::cout << "\npassed " << passed << " of " << files.size() << "; Clang reported " << totals.clang_reports
              << " warnings and errors and " << totals.clang_notes << " notes; kept " << notes
              << " notes; dropped " << totals.cascades << " cascades and " << totals.context_notes
              << " context notes; " << totals.clang_text << " with Clang's text\n";
    return passed == files.size() ? 0 : 1;
}
