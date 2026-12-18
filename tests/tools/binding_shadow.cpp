// Translates each file named on the command line with the binding shadow check
// (`translation_options::binding_shadow`) and prints where the declaration
// bindings and lowering's text scans of names disagree, then the number of
// disagreements of each kind. A `// flags: -experiment=name` line enables
// experiments, as for a port. A directory names each `.cpp2` file under it.
// With `--dump`, prints each declaration's bindings instead.
#include <cppfrontier/translator.hpp>

#include "../../src/declaration_bindings.hpp"
#include "../../src/ir_walk.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>

namespace {

using namespace cppfrontier;

auto dump(const std::string& text, const translation_result& result) -> void {
    const auto source = source_text{text};
    const auto scopes = scope_model{result.program};
    const auto bindings = declaration_bindings{result.program, scopes, result.tokens, source};
    static constexpr const char* uses[] = {"name", "qualifier", "member", "ufcs", "maybe-ufcs",
                                           "capture"};
    static constexpr const char* origins[] = {"", " interpolation", " capture-expression", " macro"};
    static constexpr const char* pieces[] = {"template-head", "signature", "type", "value", "body"};
    static constexpr const char* needs[] = {"declared", "complete", "defined"};
    static constexpr const char* kinds[] = {"declaration", "local", "dependent", "cpp1",
                                            "maybe-cpp1", "unresolved"};
    ir_detail::visit_declarations(result.program.declarations, [&](const ir_declaration& value) {
        const auto found = bindings.of(value.symbol);
        if (found.empty()) return;
        std::cout << value.span.begin.line << ": " << value.name << "\n";
        for (const auto& binding : found) {
            std::cout << "  " << binding.name->span.begin.line << ":" << binding.name->span.begin.column
                      << " " << binding.name->name << " " << uses[int(binding.name->use)]
                      << origins[int(binding.name->origin)] << " " << pieces[int(binding.piece)]
                      << " " << kinds[int(binding.kind)];
            if (binding.target != nullptr) {
                std::cout << " -> " << binding.target->name << "@" << binding.target->span.begin.line
                          << " " << needs[int(binding.need)];
            }
            if (binding.cpp1_line != 0) std::cout << " cpp1@" << binding.cpp1_line;
            static constexpr const char* calls[] = {"", " call:member", " call:ufcs", " call:free"};
            std::cout << calls[int(binding.name->call.kind)];
            if (binding.name->call.hidden != nullptr) {
                std::cout << " hides " << hidden_function_name(*binding.name->call.hidden, scopes);
            }
            std::cout << "\n";
        }
    });
}

}

int main(int argc, char** argv) {
    auto counts = std::map<std::string, std::size_t>{};
    auto files = 0;
    auto dumping = false;
    auto paths = std::vector<std::string>{};
    for (auto index = 1; index < argc; ++index) {
        const auto argument = std::string{argv[index]};
        if (argument == "--dump") {
            dumping = true;
        }
        else if (std::filesystem::is_directory(argument)) {
            auto found = std::vector<std::string>{};
            for (const auto& entry : std::filesystem::recursive_directory_iterator{argument}) {
                if (entry.path().extension() == ".cpp2") found.push_back(entry.path().string());
            }
            std::ranges::sort(found);
            paths.insert(paths.end(), found.begin(), found.end());
        }
        else {
            paths.push_back(argument);
        }
    }
    for (const auto& path : paths) {
        auto input = std::ifstream{path, std::ios::binary};
        if (!input) {
            std::cerr << path << ": cannot read\n";
            return 1;
        }
        auto text = std::stringstream{};
        text << input.rdbuf();
        const auto source = text.str();
        auto options = cppfrontier::translation_options{};
        options.source_path = path;
        auto lines = std::istringstream{source};
        for (auto line = std::string{}; std::getline(lines, line);) {
            const auto flags = line.find("// flags:");
            if (flags == std::string::npos) continue;
            auto words = std::istringstream{line.substr(flags + 9)};
            for (auto word = std::string{}; words >> word;) {
                if (word.starts_with("-experiment=")) options.experiments.enable(word.substr(12));
            }
        }
        auto report = std::vector<std::string>{};
        options.binding_shadow = &report;
        const auto result = cppfrontier::translator{}.translate_source(source, options);
        if (result.has_errors() && !dumping) continue;
        ++files;
        if (dumping) {
            dump(source, result);
            continue;
        }
        for (const auto& value : report) {
            if (!value.ends_with(": agree")) std::cout << path << ":" << value << "\n";
            // `line: scan: declaration: direction 'name': classes`
            const auto scan = value.find(": ") + 2;
            const auto declaration = value.find(": ", scan);
            const auto direction = value.find(": ", declaration + 2) + 2;
            const auto name = value.find(" '", direction);
            const auto classes = value.find("':", name);
            ++counts[value.substr(scan, declaration - scan) + " " +
                     value.substr(direction, name - direction) + value.substr(classes + 2)];
        }
    }
    std::cout << "# " << files << " files translated\n";
    for (const auto& [kind, count] : counts) std::cout << "# " << count << " " << kind << "\n";
    return 0;
}
