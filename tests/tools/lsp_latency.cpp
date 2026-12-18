#include <cppfrontier/json.hpp>
#include <cppfrontier/lsp.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// Measures the language server in process on a large program: how long
// opening it takes to publish the translator's and then Clang's diagnostics,
// and how long a one-line edit inside a function body takes until Clang's
// diagnostics and facts are current. Fails when an edit takes 300 ms or more,
// unless the machine was saturated (a load average of at least the number of
// hardware threads), where a wall-clock limit says nothing: it skips then.
namespace {

using clock_type = std::chrono::steady_clock;

auto milliseconds(clock_type::duration value) -> double {
    return std::chrono::duration<double, std::milli>(value).count();
}

auto resident_bytes() -> std::size_t {
    auto input = std::ifstream{"/proc/self/statm"};
    auto size = std::size_t{0};
    auto resident = std::size_t{0};
    input >> size >> resident;
    return resident * 4096;
}

auto message(const std::string& method, cppfrontier::json::value params, int id = 0) -> std::string {
    auto value = cppfrontier::json::object{{"jsonrpc", "2.0"}, {"method", method}, {"params", std::move(params)}};
    if (id != 0) value.emplace_back("id", id);
    return cppfrontier::json::serialize(value);
}

auto load_average() -> double {
    auto input = std::ifstream{"/proc/loadavg"};
    auto load = 0.0;
    input >> load;
    return load;
}

auto errors(const std::vector<std::string>& replies) -> std::size_t {
    auto count = std::size_t{0};
    for (const auto& reply : replies) count += reply.find("\"severity\":1") != std::string::npos;
    return count;
}

}

auto main(int argc, char** argv) -> int {
    if (argc != 2) {
        std::cerr << "usage: cppfrontier-lsp-latency file.cpp2\n";
        return 2;
    }
    using cppfrontier::json::object;
    const auto path = std::filesystem::absolute(argv[1]);
    auto input = std::ifstream{path, std::ios::binary};
    auto text = std::ostringstream{};
    text << input.rdbuf();
    auto lines = std::vector<std::string>{};
    auto stream = std::istringstream{text.str()};
    for (auto line = std::string{}; std::getline(stream, line);) lines.push_back(line);
    const auto uri = "file://" + path.string();
    auto session = cppfrontier::lsp::session{};
    session.handle(message("initialize", object{{"capabilities", object{}}}, 1));
    session.handle(message("initialized", object{}));

    auto load = load_average();
    const auto before = resident_bytes();
    auto start = clock_type::now();
    auto replies = session.handle(message("textDocument/didOpen",
        object{{"textDocument", object{{"uri", uri}, {"languageId", "cpp2"}, {"version", 1}, {"text", text.str()}}}}));
    const auto translated = clock_type::now() - start;
    auto checked = session.check();
    const auto opened = clock_type::now() - start;
    std::cout << "open: translator diagnostics " << milliseconds(translated) << " ms, Clang's "
              << milliseconds(opened) << " ms (" << errors(replies) + errors(checked) << " with errors)\n";
    std::cout << "memory: " << session.server().memory(uri) << " bytes held for the document, "
              << (resident_bytes() - before) / 1024 << " KiB resident growth\n";

    // A statement appended to local declarations in function bodies through
    // the program, each edit after the last.
    auto edits = std::vector<std::size_t>{};
    for (auto index = std::size_t{0}; index < lines.size() && edits.size() < 5; ++index) {
        const auto& line = lines[index];
        const auto name = line.find_first_not_of(' ');
        if (name >= 8 && name != std::string::npos && line.find(" := ") != std::string::npos &&
            line.ends_with(";") && index >= lines.size() * edits.size() / 5) {
            edits.push_back(index);
        }
    }
    // Each line is edited three times, as typing would, with a whole
    // recheck after each edit, as a pause in typing gives; an edit's time is
    // the least of the three, which the load of the machine adds least to.
    auto version = 1;
    auto worst = 0.0;
    for (const auto index : edits) {
        const auto original = lines[index];
        auto least = std::array<double, 3>{1e9, 1e9, 1e9};
        auto failures = std::size_t{0};
        for (auto repeat = 0; repeat < 3; ++repeat) {
            lines[index] = original + " _ = " + std::to_string(repeat) + ";";
            auto source = std::string{};
            for (const auto& line : lines) source += line + "\n";
            start = clock_type::now();
            replies = session.handle(message("textDocument/didChange",
                object{{"textDocument", object{{"uri", uri}, {"version", ++version}}},
                       {"contentChanges", cppfrontier::json::array{object{{"text", source}}}}}));
            const auto first = clock_type::now() - start;
            checked = session.check();
            const auto edit = clock_type::now() - start;
            start = clock_type::now();
            auto rechecked = std::vector<std::string>{};
            while (session.has_idle_work()) {
                for (auto& reply : session.idle()) rechecked.push_back(std::move(reply));
            }
            const auto whole = clock_type::now() - start;
            least = {std::min(least[0], milliseconds(first)), std::min(least[1], milliseconds(edit)),
                     std::min(least[2], milliseconds(whole))};
            failures += errors(replies) + errors(checked) + errors(rechecked);
        }
        worst = std::max(worst, least[1]);
        std::cout << "edit of line " << index + 1 << ": translator diagnostics " << least[0] << " ms, Clang's "
                  << least[1] << " ms, whole recheck " << least[2] << " ms (" << failures << " with errors)\n";
    }
    // What another open document adds, past what the documents share.
    const auto shared = resident_bytes();
    const auto other = "file://" + (path.parent_path() / "lsp_latency_copy.cpp2").string();
    session.handle(message("textDocument/didOpen",
        object{{"textDocument", object{{"uri", other}, {"languageId", "cpp2"}, {"version", 1}, {"text", text.str()}}}}));
    session.check();
    std::cout << "another document: " << session.server().memory(other) << " bytes held, "
              << (resident_bytes() - shared) / 1024 << " KiB resident growth\n";
    load = std::max(load, load_average());
    if (!edits.empty() && worst >= 300 && load >= std::thread::hardware_concurrency()) {
        std::cout << "SKIP: an edit took " << worst << " ms at load " << load << "\n";
        return 77;
    }
    if (edits.empty() || worst >= 300) {
        std::cout << "FAIL: an edit took " << worst << " ms\n";
        return 1;
    }
    return 0;
}
