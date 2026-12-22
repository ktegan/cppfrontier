#include <cppfrontier/json.hpp>
#include <cppfrontier/lsp.hpp>

#include <algorithm>
#include <array>
#include <ctime>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// Measures the language server in process on a large program: how long
// opening it takes to publish the translator's and then Clang's diagnostics,
// and how long a one-line edit inside a function body takes until Clang's
// diagnostics and facts are current, also after a line inserted above the
// declarations moves their lines. Fails when an edit is not checked after
// the declarations' preamble, or takes more than half as long as a whole
// recheck of the same text, both of which hold at any load; and, unless the
// machine was saturated (a load average of at least the number of hardware
// threads), when an edit takes 300 ms or more. It also measures edits of
// declarations' first lines, which check the declarations that refer to them
// again, or the whole text, and are not limited; and completion after `x.`
// in a function body that does not parse, which the 300 ms limit applies to too.
namespace {

using clock_type = std::chrono::steady_clock;

auto milliseconds(clock_type::duration value) -> double {
    return std::chrono::duration<double, std::milli>(value).count();
}

// The CPU time of the calling thread, in ms.
auto thread_milliseconds() -> double {
    auto value = timespec{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value);
    return static_cast<double>(value.tv_sec) * 1e3 + static_cast<double>(value.tv_nsec) / 1e6;
}

// The clock of the core this thread runs on, in GHz: a chain of dependent
// additions takes a cycle each, at any load of the other cores, over the
// thread's CPU time, which waiting for a core does not add to.
auto core_clock() -> double {
#if defined(__x86_64__)
    constexpr auto steps = 200'000;
    auto value = std::uint64_t{0};
    const auto start = thread_milliseconds();
    for (auto step = 0; step < steps; ++step) {
        asm volatile(".rept 100\n add $1, %0\n .endr" : "+r"(value));
    }
    return steps * 100 / (thread_milliseconds() - start) / 1e6;
#else
    return 0;
#endif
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

auto preamble_name(cppfrontier::check_preamble value) -> const char* {
    switch (value) {
    case cppfrontier::check_preamble::none: return "none";
    case cppfrontier::check_preamble::directives: return "directives";
    case cppfrontier::check_preamble::declarations: return "declarations";
    case cppfrontier::check_preamble::moved_declarations: return "moved declarations";
    }
    return "";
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
    // A pause in typing: the whole rechecks, then the preambles' builds.
    const auto pause = [&session] {
        auto replies = std::vector<std::string>{};
        while (session.has_idle_work()) {
            for (auto& reply : session.idle()) replies.push_back(std::move(reply));
            session.finish_preparing();
        }
        return replies;
    };

    auto load = load_average();
    const auto before = resident_bytes();
    auto start = clock_type::now();
    auto replies = session.handle(message("textDocument/didOpen",
        object{{"textDocument", object{{"uri", uri}, {"languageId", "cpp2"}, {"version", 1}, {"text", text.str()}}}}));
    const auto translated = clock_type::now() - start;
    auto checked = session.check();
    const auto opened = clock_type::now() - start;
    start = clock_type::now();
    pause();
    const auto prepared = clock_type::now() - start;
    std::cout << "open: translator diagnostics " << milliseconds(translated) << " ms, Clang's "
              << milliseconds(opened) << " ms (" << errors(replies) + errors(checked)
              << " with errors), then the declarations' preamble " << milliseconds(prepared) << " ms\n";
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
    auto version = 1;
    const auto change = [&] {
        auto source = std::string{};
        for (const auto& line : lines) source += line + "\n";
        return session.handle(message("textDocument/didChange",
            object{{"textDocument", object{{"uri", uri}, {"version", ++version}}},
                   {"contentChanges", cppfrontier::json::array{object{{"text", source}}}}}));
    };
    // Each line is edited three times, as typing would, with a pause after
    // each edit; an edit's time is the least of the three, which the load
    // of the machine adds least to, and so is a whole recheck's.
    auto worst = 0.0;
    auto worst_ratio = 0.0;
    auto clocks = std::vector<double>{};
    auto unprepared = std::vector<std::string>{};
    // A body edit appends a statement; a declaration edit adds a parameter
    // with a default to a function, and a comment to another declaration.
    const auto declaration_edit = [](const std::string& line, int repeat) {
        auto close = line.find(") ->");
        if (close == std::string::npos) close = line.find(") = {");
        const auto added = "unused" + std::to_string(repeat) + ": int = 0";
        if (close == std::string::npos) return line + " // " + std::to_string(repeat);
        return line.substr(0, close) + (line[close - 1] == '(' ? "" : ", ") + added + line.substr(close);
    };
    const auto measure = [&](std::size_t index, const std::string& what, bool body) {
        const auto original = lines[index];
        auto least = std::array<double, 4>{1e9, 1e9, 1e9, 1e9};
        auto failures = std::size_t{0};
        auto preamble = cppfrontier::check_preamble::declarations;
        auto partial = true;
        for (auto repeat = 0; repeat < 3; ++repeat) {
            lines[index] =
                body ? original + " _ = " + std::to_string(repeat) + ";" : declaration_edit(original, repeat);
            clocks.push_back(core_clock());
            start = clock_type::now();
            const auto cpu = thread_milliseconds();
            replies = change();
            const auto first = clock_type::now() - start;
            checked = session.check();
            const auto edit = clock_type::now() - start;
            const auto edit_cpu = thread_milliseconds() - cpu;
            if (const auto used = session.server().last_preamble(uri);
                used != cppfrontier::check_preamble::declarations) {
                preamble = used;
            }
            partial = partial && session.server().recheck_pending(uri);
            start = clock_type::now();
            auto rechecked = std::vector<std::string>{};
            while (session.has_idle_work()) {
                for (auto& reply : session.idle()) rechecked.push_back(std::move(reply));
            }
            const auto whole = clock_type::now() - start;
            pause();
            least = {std::min(least[0], milliseconds(first)), std::min(least[1], milliseconds(edit)),
                     std::min(least[2], edit_cpu), std::min(least[3], milliseconds(whole))};
            failures += errors(replies) + errors(checked) + errors(rechecked);
        }
        lines[index] = original;
        const auto ratio = least[1] / least[3];
        if (body) {
            worst = std::max(worst, least[1]);
            worst_ratio = std::max(worst_ratio, ratio);
            if (preamble != cppfrontier::check_preamble::declarations &&
                preamble != cppfrontier::check_preamble::moved_declarations) {
                unprepared.push_back(what + " (" + preamble_name(preamble) + ")");
            }
        }
        std::cout << what << ": translator diagnostics " << least[0] << " ms, Clang's " << least[1] << " ms ("
                  << least[2] << " ms CPU), ";
        if (partial) std::cout << "whole recheck " << least[3] << " ms, ratio " << ratio;
        else std::cout << "checked whole";
        std::cout << ", after " << preamble_name(preamble) << " (" << failures << " with errors)\n";
    };
    for (const auto index : edits) measure(index, "edit of line " + std::to_string(index + 1), true);
    // The first line of a function with a block body at each third of the
    // program, and of the first type alias.
    auto declarations = std::vector<std::size_t>{};
    for (auto third = std::size_t{0}; third < 3; ++third) {
        for (auto index = lines.size() * third / 3; index < lines.size(); ++index) {
            if (lines[index].find(": (") != std::string::npos && lines[index].ends_with("= {")) {
                declarations.push_back(index);
                break;
            }
        }
    }
    if (const auto alias = std::ranges::find_if(lines, [](const std::string& line) {
            return line.find(": type == ") != std::string::npos;
        });
        alias != lines.end()) {
        declarations.push_back(static_cast<std::size_t>(alias - lines.begin()));
    }
    for (const auto index : declarations) {
        measure(index, "declaration edit of line " + std::to_string(index + 1), false);
    }
    // A line inserted above the declarations moves all of their lines.
    if (!edits.empty()) {
        lines.insert(lines.begin(), "");
        change();
        session.check();
        pause();
        measure(edits.front() + 1, "edit of line " + std::to_string(edits.front() + 2) + " after a line inserted at 1",
                true);
        lines.erase(lines.begin());
        change();
        session.check();
        pause();
    }
    // Completion after `name.` in `name.;`, which does not parse, of a local
    // declared on each edited line, until the items arrive.
    auto worst_completion = 0.0;
    for (const auto index : edits) {
        const auto original = lines[index];
        const auto name_begin = original.find_first_not_of(' ');
        const auto name = original.substr(name_begin, original.find(" := ") - name_begin);
        auto least = 1e9;
        auto items = std::size_t{0};
        for (auto repeat = 0; repeat < 3; ++repeat) {
            lines[index] = original + " " + name + ".;";
            start = clock_type::now();
            change();
            const auto completed = session.handle(message("textDocument/completion",
                object{{"textDocument", object{{"uri", uri}}},
                       {"position", object{{"line", static_cast<double>(index)},
                                           {"character", static_cast<double>(lines[index].size() - 1)}}}},
                1000 + repeat));
            least = std::min(least, milliseconds(clock_type::now() - start));
            const auto parsed = completed.empty() ? std::nullopt : cppfrontier::json::parse(completed.back());
            const auto* result = parsed ? parsed->find("result") : nullptr;
            const auto* found = result != nullptr ? result->find("items") : nullptr;
            items = found != nullptr ? found->as_array().size() : 0;
            lines[index] = original;
            change();
            session.check();
            pause();
        }
        worst_completion = std::max(worst_completion, least);
        std::cout << "completion after '" << name << ".' on line " << index + 1 << ": " << least << " ms, " << items
                  << " items\n";
    }
    std::ranges::sort(clocks);
    if (!clocks.empty()) {
        std::cout << "core clock before an edit: " << clocks.front() << "-" << clocks.back() << " GHz, median "
                  << clocks[clocks.size() / 2] << "\n";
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
    auto failed = edits.empty();
    if (!unprepared.empty()) {
        failed = true;
        for (const auto& value : unprepared) std::cout << "FAIL: " << value << " was not checked after the declarations\n";
    }
    if (worst_ratio > 0.5) {
        failed = true;
        std::cout << "FAIL: an edit took " << worst_ratio << " of a whole recheck's time\n";
    }
    for (const auto& [what, time] : {std::pair{"an edit", worst}, std::pair{"a completion", worst_completion}}) {
        if (time < 300) continue;
        if (load >= std::thread::hardware_concurrency()) {
            std::cout << what << " took " << time << " ms at load " << load
                      << ", where the 300 ms limit is not applied\n";
        }
        else {
            failed = true;
            std::cout << "FAIL: " << what << " took " << time << " ms\n";
        }
    }
    return failed ? 1 : 0;
}
