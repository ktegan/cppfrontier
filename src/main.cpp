#include <cppfrontier/command_line.hpp>
#include <cppfrontier/json.hpp>
#include <cppfrontier/token.hpp>
#include <cppfrontier/translator.hpp>

#include "check/runner.hpp"
#include "clang/backend.hpp"
#include "clang/compile.hpp"
#include "scope_model.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <random>
#include <ranges>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

using namespace cppfrontier;

namespace {

auto print_experiments() -> void {
    for (const auto& value : all_experiments) {
        std::cout << value.name << "\n    " << value.description << " (" << value.decision;
        for (const auto base : value.builds_on) {
            if (!base.empty()) std::cout << "; builds on " << base;
        }
        std::cout << ")\n";
    }
}

auto print_version() -> void {
    std::cout << "\ncppfrontier compiler v" CPPFRONTIER_VERSION
                 "\nA Cpp2 to Cpp1 translator with cppfront's command line\n";
}

auto error(std::string_view message) -> int {
    std::cerr << "cppfrontier: error: " << message << '\n';
    return 1;
}

// Reads the file at `path`, which is not a directory.
auto read_file(const std::filesystem::path& path, std::string& data) -> bool {
    auto input = std::ifstream(path, std::ios::binary);
    if (!input) return false;
    auto buffer = std::ostringstream{};
    buffer << input.rdbuf();
    if (!input.good() && !input.eof()) return false;
    data = buffer.str();
    return true;
}

auto write_in_place(const std::filesystem::path& path, const std::string& data) -> bool {
    auto output = std::ofstream(path, std::ios::binary | std::ios::trunc);
    output << data;
    output.close();
    return static_cast<bool>(output);
}

// Replaces a regular file through a rename of a uniquely named temporary in
// its directory, following symbolic links to it, and keeps an existing file's
// permissions. Writes the file in place when it is not a regular file, such as
// /dev/null, has other hard links, or the temporary cannot be created.
auto write_atomic(const std::filesystem::path& path, const std::string& data) -> bool {
    auto target = path;
    auto error = std::error_code{};
    // The links followed, each by its directory's canonical path: one that
    // leads back to one of them is written as it is.
    auto followed = std::vector<std::filesystem::path>{};
    while (std::filesystem::is_symlink(target, error)) {
        auto directory = std::filesystem::weakly_canonical(std::filesystem::absolute(target, error).parent_path(), error);
        if (error || std::ranges::find(followed, directory / target.filename()) != followed.end()) break;
        followed.push_back(directory / target.filename());
        const auto link = std::filesystem::read_symlink(target, error);
        if (error) break;
        target = link.is_absolute() ? link : target.parent_path() / link;
    }
    const auto status = std::filesystem::status(target, error);
    const auto existing = !error && std::filesystem::exists(status);
    if (existing && (!std::filesystem::is_regular_file(status) ||
                     std::filesystem::hard_link_count(target, error) > 1)) {
        return write_in_place(target, data);
    }
    auto random = std::random_device{};
    auto temporary = target;
    do {
        temporary = target;
        temporary += "." + std::to_string(random()) + std::to_string(random()) + ".tmp";
    } while (std::filesystem::exists(temporary, error));
    auto output = std::ofstream(temporary, std::ios::binary | std::ios::trunc);
    if (!output.is_open()) return write_in_place(target, data);
    output << data;
    output.close();
    if (output) {
        if (existing) std::filesystem::permissions(temporary, status.permissions(), error);
        std::filesystem::rename(temporary, target, error);
        if (!error) return true;
    }
    std::filesystem::remove(temporary, error);
    return false;
}

auto same_file(const std::filesystem::path& left, const std::filesystem::path& right) -> bool {
    auto error = std::error_code{};
    const auto equivalent = std::filesystem::equivalent(left, right, error);
    if (!error) return equivalent;
    if (std::filesystem::exists(left, error) && !error &&
        std::filesystem::exists(right, error) && !error) {
        return false;
    }
    error.clear();
    const auto left_absolute = std::filesystem::absolute(left, error);
    if (error) return false;
    const auto right_absolute = std::filesystem::absolute(right, error);
    if (error) return false;
    return left_absolute.lexically_normal() == right_absolute.lexically_normal();
}

// Whether two output paths name the same output, where `stdout` is the
// stream and no file.
auto same_output(const std::string& left, const std::string& right) -> bool {
    if (left == "stdout" || right == "stdout") return left == right;
    return same_file(left, right);
}

// Writes `data` to the output `path`, where `stdout` is the stream.
auto write_output(const std::string& path, const std::string& data) -> bool {
    if (path == "stdout") return static_cast<bool>(std::cout << data);
    return write_atomic(path, data);
}

auto with_thousands(std::uint64_t value) -> std::string {
    auto result = std::to_string(value);
    for (auto position = result.size(); position > 3; position -= 3) {
        result.insert(position - 3, 1, ',');
    }
    return result;
}

// The header guard of a `.h2` input at `path` with `text`: its file name with
// each lowercase letter and digit in upper case, and each other byte, and a
// leading digit, as `_` and two hexadecimal digits, then `_`, the file's
// `file_hash` in upper case and `_CPP2`, so distinct names, and one name in
// two directories, have distinct guards (`a-b.h2` is `A_2DB_2EH2_<hash>_CPP2`,
// `a_b.h2` `A_5FB_2EH2_<hash>_CPP2`).
auto header_guard(std::string_view path, std::string_view text) -> std::string {
    constexpr auto digits = std::string_view{"0123456789ABCDEF"};
    auto result = std::string{};
    for (const auto value : std::filesystem::path{path}.filename().string()) {
        const auto byte = static_cast<unsigned char>(value);
        const auto digit = byte >= '0' && byte <= '9';
        if ((byte >= 'a' && byte <= 'z') || (digit && !result.empty())) {
            result += static_cast<char>(std::toupper(byte));
        }
        else {
            result += '_';
            result += digits[byte >> 4];
            result += digits[byte & 15];
        }
    }
    result += '_';
    for (const auto value : file_hash(path, text)) {
        result += static_cast<char>(std::toupper(static_cast<unsigned char>(value)));
    }
    return result + "_CPP2";
}

// `{"version":1,"source":...,"output":...,"lines":[...]}`, where element `i`
// of `lines` is the source line of output line `i + 1`, or null.
auto source_map_json(const translation_result& result, std::string_view output) -> std::string {
    const auto lines = static_cast<std::size_t>(
        std::count(result.cpp1.begin(), result.cpp1.end(), '\n') +
        (!result.cpp1.empty() && !result.cpp1.ends_with('\n') ? 1 : 0));
    auto mapped = json::array(lines);
    for (const auto& [generated, original] : result.source_map) {
        if (generated.line >= 1 && generated.line <= lines) {
            mapped[generated.line - 1] = original.line;
        }
    }
    return json::serialize(json::object{{"version", 1},
        {"source", result.options.source_path}, {"output", output},
        {"lines", std::move(mapped)}}) + "\n";
}

struct input_file final {
    std::string name;
    std::string source;
    std::string output;
    std::string failure;
};

// A path in a Make rule, with its spaces, `#` and `$` escaped.
auto make_path(std::string_view path) -> std::string {
    auto result = std::string{};
    for (const auto value : path) {
        if (value == ' ' || value == '#') result += '\\';
        if (value == '$') result += '$';
        result += value;
    }
    return result;
}

// The Make rule that the output file of `input` depends on it and on the
// headers its translation read, and an empty rule for each header, so that a
// build does not fail when one is removed.
auto dependency_rules(const translation_result& result, const input_file& input) -> std::string {
    auto text = make_path(input.output) + ":";
    if (input.name != "stdin") text += " " + make_path(input.name);
    for (const auto& header : result.headers) text += " \\\n  " + make_path(header);
    text += "\n";
    for (const auto& header : result.headers) text += "\n" + make_path(header) + ":\n";
    return text;
}

// A diagnostic of the file `name`, as `name(line,column): severity: message`, or
// `name:line:column: ...` with -format-colon-errors, and a line for each note.
auto diagnostic_text(const std::string& name, const diagnostic& issue, bool colon_errors) -> std::string {
    const auto at = [&](const source_span& span) -> std::string {
        if (span.begin.line == 0) return name;
        const auto line = std::to_string(span.begin.line);
        const auto column = std::to_string(span.begin.column);
        return name + (colon_errors ? ":" + line + ":" + column : "(" + line + "," + column + ")");
    };
    auto text = at(issue.span) + ": " + std::string{severity_name(issue.severity)} + ": " + issue.message;
    for (const auto& note : issue.notes) text += "\n" + at(note.span) + ": note: " + note.message;
    return text;
}

// A Clang diagnostic as Clang writes it, at its location in the Cpp2 source
// that `#line` names, or in the file `name` when it has none.
auto clang_diagnostic_text(const clang_diagnostic& value, const std::string& name) -> std::string {
    constexpr auto severities = std::array{"note", "remark", "warning", "error", "fatal error"};
    auto text = value.file.empty() ? name
        : value.file + ":" + std::to_string(value.line) + ":" + std::to_string(value.column);
    return text + ": " + severities[static_cast<std::size_t>(value.severity)] + ": " + value.message;
}

// Clang's settings for the translations: the standard, the standard library
// mode, the translator's -fno-exceptions, -fno-rtti and include directories,
// and with -c or -exe, -library-hardening's macros.
auto compile_session(const command_line& values) -> clang_session {
    const auto& translation = values.translation;
    auto options = clang_session_options{.standard = translation.standard,
                                         .standard_library = translation.standard_library};
    // The precompiled runtime has exceptions and RTTI.
    options.precompiled_runtime = translation.exceptions && translation.rtti;
    if (!translation.exceptions) options.extra_arguments.emplace_back("-fno-exceptions");
    if (!translation.rtti) options.extra_arguments.emplace_back("-fno-rtti");
    for (const auto& directory : translation.include_directories) {
        options.extra_arguments.push_back("-I" + std::filesystem::absolute(directory).string());
    }
    // libstdc++'s and libc++'s precondition checks change the standard
    // headers, which the precompiled runtime has without them.
    if (values.library_hardening && (values.compile_objects || !values.executable.empty())) {
        options.precompiled_runtime = false;
        options.extra_arguments.insert(options.extra_arguments.end(),
                                       {"-D_GLIBCXX_ASSERTIONS=1",
                                        "-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST"});
    }
    return clang_session{std::move(options)};
}

// What the output paths of `input`'s translation are, when the translation
// read them: the input or a header, which no output replaces.
auto read_path(const input_file& input, const translation_result& translation, const std::string& path)
    -> std::string {
    if (input.name != "stdin" && same_file(path, input.name)) return "the input file";
    if (std::ranges::any_of(translation.headers,
                            [&](const std::string& header) { return same_file(path, header); })) {
        return "a header that the input includes";
    }
    return {};
}

// What checking or compiling one translation reported, as the CLI prints it.
struct compile_outcome final {
    std::vector<std::string> issues;
    std::vector<std::string> warnings;
    // Whether Clang or a typed check reported an error.
    bool failed = false;
    // Clang's parses in the decision round, the last uses it kept unmoved, and
    // the function expressions it made `mutable`.
    std::size_t rounds = 0;
    std::size_t unmoved = 0;
    std::size_t made_mutable = 0;
};

// Checks `translation` of `input` with Clang, or compiles it to the object
// file `object` if one is given, with each `.h2` header that it read
// translated in place of its `.h` file, and binds it and runs the typed
// checks. When the decision round keeps last uses unmoved, `translation` and
// its headers are lowered again with those decisions, and `translation` is
// the final round's. Clang's diagnostics come back as Cpp2 diagnostics on
// the input; when one is an error, all go to `issues`, otherwise to `warnings`.
auto compile_translation(const command_line& values, const clang_session& session, const input_file& input,
                         translation_result& translation, const std::filesystem::path& object,
                         compile_outcome& outcome) -> void {
    auto& issues = outcome.issues;
    auto& warnings = outcome.warnings;
    // Each header's source, options and first translation, whose diagnostics are reported.
    struct header_input final {
        std::string source;
        translation_options options;
        translation_result first;
    };
    auto headers = std::vector<header_input>{};
    for (const auto& header : translation.headers) {
        auto text = std::string{};
        if (!read_file(header, text)) {
            issues.push_back(header + ": error: file not found");
            continue;
        }
        auto options = translation.options;
        options.source_path = values.line_paths ? std::filesystem::absolute(header).string() : header;
        options.header_guard = header_guard(header, text);
        auto result = translator{}.translate_source(text, options);
        for (const auto& issue : result.diagnostics) {
            (result.has_errors() ? issues : warnings).push_back(diagnostic_text(header, issue, values.colon_errors));
        }
        headers.push_back({std::move(text), std::move(options), std::move(result)});
    }
    if (!issues.empty()) {
        outcome.failed = true;
        return;
    }
    // The translation with its headers' lowered text, whose nodes are in file n
    // for header n - 1, lowered with the decisions of a round; a header
    // lowered again for its own decisions is in `redone`.
    auto redone = std::vector<std::optional<translation_result>>(headers.size());
    const auto header_result = [&](std::size_t index) -> const translation_result& {
        return redone[index] ? *redone[index] : headers[index].first;
    };
    const auto lower = [&](const decisions& decided) {
        if (!decided.empty()) {
            auto options = translation.options;
            options.decided = decided.of_file(0);
            translation = translator{}.translate_source(input.source, std::move(options));
        }
        auto unit = lowered_input{.lowered = {.main = translation.lowered.main,
                                              .runtime_headers = translation.lowered.runtime_headers,
                                              .rules = translation.lowered.rules}};
        for (std::size_t index = 0; index < headers.size(); ++index) {
            const auto file_index = static_cast<std::uint32_t>(index + 1);
            redone[index].reset();
            if (auto own = decided.of_file(file_index); !own.empty()) {
                auto options = headers[index].options;
                options.decided = std::move(own);
                redone[index] = translator{}.translate_source(headers[index].source, std::move(options));
            }
            const auto& result = header_result(index);
            const auto& header = translation.headers[index];
            auto& file = unit.lowered.headers.emplace_back(result.lowered.main);
            file.path = std::filesystem::absolute(header.substr(0, header.size() - 1)).string();
            for (auto& range : file.map) range.node.file = file_index;
            for (auto& lambda : file.assumed_const) lambda.file = file_index;
            unit.files.push_back({file.path, result.cpp1});
        }
        return unit;
    };
    // The typed checks read the program, and each header's, with the facts of its parse.
    auto typed = std::vector<diagnostic>{};
    auto header_typed = std::vector<std::vector<diagnostic>>(headers.size());
    const auto analyze = [&](const facts& types) {
        auto results = std::vector<const translation_result*>{&translation};
        for (std::size_t index = 0; index < headers.size(); ++index) results.push_back(&header_result(index));
        auto known = std::vector<file_facts>{};
        known.reserve(results.size());
        auto unit = unit_files{.all = types, .files = {}};
        for (std::uint32_t file = 0; file < results.size(); ++file) {
            unit.files.push_back({results[file]->program, known.emplace_back(types, file)});
        }
        for (std::uint32_t file = 0; file < results.size(); ++file) {
            const auto& result = *results[file];
            if (!has_checks(check_phase::typed, result.options)) continue;
            const auto scopes = scope_model{result.program};
            run_checks(check_phase::typed,
                       {result.program, scopes, result.tokens, result.options, &known[file], &unit},
                       file == 0 ? typed : header_typed[file - 1]);
        }
    };
    // The translation of `dir/x.cpp2` is `dir/x.cpp`, which includes the headers beside it.
    const auto path = input.name == "stdin" ? std::string{"stdin.cpp"} : input.name.substr(0, input.name.size() - 1);
    auto decided = compile_decided(session, std::filesystem::absolute(path).string(), lower,
                                   {.object = object,
                                    .debug_info = values.debug_info,
                                    .optimization = values.optimization,
                                    .analyze = analyze,
                                    .move_only_to_known_callees = translation.options.experiments.enabled(
                                        "move-only-to-known-callees")});
    outcome.rounds = decided.rounds;
    outcome.unmoved = decided.decided.unmoved().size();
    outcome.made_mutable = decided.decided.mutable_lambdas().size();
    auto& compiled = decided.compiled;
    const auto add_typed = [](std::vector<diagnostic>& list, std::vector<diagnostic>& found) {
        drop_restated(list, found);
        list.insert(list.end(), found.begin(), found.end());
        std::stable_sort(list.begin(), list.end(), compare_by_source);
    };
    add_typed(compiled.diagnostics, typed);
    compiled.headers.resize(headers.size());
    for (std::size_t index = 0; index < headers.size(); ++index) add_typed(compiled.headers[index], header_typed[index]);
    const auto error = [](const diagnostic& value) { return value.severity == diagnostic_severity::error; };
    outcome.failed = !compiled.compiled || std::ranges::any_of(typed, error) ||
        std::ranges::any_of(header_typed, [&](const auto& list) { return std::ranges::any_of(list, error); });
    for (const auto& issue : compiled.diagnostics) {
        (outcome.failed ? issues : warnings).push_back(diagnostic_text(input.name, issue, values.colon_errors));
    }
    for (std::size_t index = 0; index < compiled.headers.size(); ++index) {
        for (const auto& issue : compiled.headers[index]) {
            (outcome.failed ? issues : warnings)
                .push_back(diagnostic_text(translation.headers[index], issue, values.colon_errors));
        }
    }
    for (const auto& value : compiled.elsewhere) {
        (outcome.failed ? issues : warnings).push_back(clang_diagnostic_text(value, input.name));
    }
    if (outcome.failed && issues.empty()) {
        issues.push_back(input.name + ": error: Clang did not compile the translation");
    }
}

auto print_statistics(std::ostream& out, const source_text& source, std::chrono::milliseconds elapsed,
                      const compile_outcome& outcome) -> void {
    // As upstream, a file with Cpp2 counts only its preprocessor lines as Cpp1.
    auto cpp1_lines = std::uint64_t{0};
    auto cpp2_lines = std::uint64_t{0};
    for (const auto& line : source.lines()) {
        if (line.category != source_category::cpp2 &&
            (!source.has_cpp2() || line.category == source_category::preprocessor)) {
            ++cpp1_lines;
        }
        else {
            ++cpp2_lines;
        }
    }
    const auto total = cpp1_lines + cpp2_lines;
    const auto width = static_cast<int>(with_thousands(total).size());
    out << "   Cpp1  " << std::right << std::setw(width) << with_thousands(cpp1_lines) << " line"
        << (cpp1_lines != 1 ? "s" : "");
    out << "\n   Cpp2  " << std::right << std::setw(width) << with_thousands(cpp2_lines) << " line"
        << (cpp2_lines != 1 ? "s" : "");
    if (total > 0) {
        out << " (";
        if (cpp1_lines == 0) out << 100;
        else if (cpp2_lines / cpp1_lines > 25) {
            out << std::setprecision(3)
                << 100.0 * static_cast<double>(cpp2_lines) / static_cast<double>(total);
        }
        else {
            out << 100 * cpp2_lines / total;
        }
        out << "%)";
    }
    out << "\n   Time  " << with_thousands(static_cast<std::uint64_t>(elapsed.count()))
        << " ms";
    if (outcome.rounds > 0) {
        out << "\n   Clang " << outcome.rounds << " parse" << (outcome.rounds != 1 ? "s" : "") << ", "
            << outcome.unmoved << " last use" << (outcome.unmoved != 1 ? "s" : "") << " kept unmoved";
        if (outcome.made_mutable > 0) {
            out << ", " << outcome.made_mutable << " function expression"
                << (outcome.made_mutable != 1 ? "s" : "") << " made mutable";
        }
    }
}

}

int main(int argc, char** argv) {
    const auto values = parse_command_line(std::vector<std::string>(argv + 1, argv + argc));
    for (const auto request : values.requests) {
        switch (request) {
        case command_line_request::help: print_help(std::cout); break;
        case command_line_request::version: print_version(); break;
        case command_line_request::experiments: print_experiments(); break;
        }
    }
    if (values.unknown_flag) {
        std::cerr << values.error << '\n';
        return 1;
    }
    if (!values.error.empty()) return error(values.error);
    if (!values.requests.empty()) return 0;
    const auto& arguments = values.files;
    if (arguments.empty()) return error("no input files (try -help)");
    const auto compiling = values.compile_objects || !values.executable.empty();
    if (values.compile_objects && !values.executable.empty()) return error("-c and -exe cannot be combined");
    if (compiling && values.translate_only) return error("-translate-only cannot be combined with -c or -exe");
    if (!values.executable.empty() && !values.output.empty()) {
        return error("-output cannot be combined with -exe, which names the output");
    }
    if (values.compile_objects && values.output == "stdout") return error("-c cannot write to stdout");
    if (compiling && !values.source_map.empty()) {
        return error("-source-map maps the Cpp1 file, which -c and -exe do not write");
    }
    if (!values.output.empty() && values.output != "stdout" && arguments.size() != 1) {
        return error("-output requires exactly one input file, or 'stdout'");
    }
    if (!values.source_map.empty() && arguments.size() != 1) {
        return error("-source-map requires exactly one input file");
    }
    if (!values.dependency_file.empty() && arguments.size() != 1) {
        return error("-MF requires exactly one input file");
    }
    // The rule's target is a file that Make can build.
    if (!values.dependency_file.empty() && values.executable.empty() &&
        (values.output.empty() ? arguments.front() == "stdin" : values.output == "stdout")) {
        return error("-MF requires an output file, not stdout");
    }
    if (!values.cwd.empty()) {
        auto failure = std::error_code{};
        std::filesystem::current_path(values.cwd, failure);
        if (failure) return error("cannot change directory to " + values.cwd.string());
    }

    // As upstream, `dir/x.cpp2` is written to `x.cpp` and `dir/x.h2` to `x.h`
    // in the current directory, and `stdin` to stdout; with -c, `dir/x.cpp2` is
    // compiled to `x.o`. Two inputs cannot share an output file, but for -exe's.
    auto inputs = std::vector<input_file>{};
    for (const auto& argument : arguments) {
        auto& input = inputs.emplace_back();
        input.name = argument;
        if (argument == "stdin") {
            auto buffer = std::ostringstream{};
            buffer << std::cin.rdbuf();
            input.source = buffer.str();
            input.output = !values.executable.empty() ? values.executable
                : values.output.empty() ? "stdout" : values.output;
            if (input.output == "stdout" && values.compile_objects) input.failure = "-c of stdin requires -output";
            continue;
        }
        if (!argument.ends_with(".cpp2") && !argument.ends_with(".h2")) {
            input.failure = "source filename must end with .cpp2 or .h2: " + argument;
            continue;
        }
        const auto translated = values.compile_objects ? argument.substr(0, argument.size() - 5) + ".o"
            : argument.substr(0, argument.size() - 1);
        input.output = !values.executable.empty() ? values.executable
            : !values.output.empty() ? values.output
            : std::filesystem::path{translated}.filename().string();
        const auto earlier = std::find_if(inputs.begin(), inputs.end() - 1,
            [&](const input_file& other) { return other.output == input.output; });
        if (compiling && argument.ends_with(".h2")) {
            input.failure = "-c and -exe compile .cpp2 files, not headers: " + argument;
        }
        else if (input.output != "stdout" && values.executable.empty() && earlier != inputs.end() - 1) {
            input.failure = "output path " + input.output + " is also the output of " +
                earlier->name;
        }
        else if (values.translation.pure_cpp2 && argument.ends_with(".h2")) {
            input.failure = "-pure-cpp2 is not supported for headers";
        }
        else if (auto error = std::error_code{}; std::filesystem::is_directory(argument, error)) {
            input.failure = "input is a directory: " + argument;
        }
        else if (!read_file(argument, input.source)) {
            input.failure = "file not found: " + argument;
        }
    }

    // The source map and the dependency file, of the one input, replace
    // neither it nor its output.
    for (const auto& [path, what] : {std::pair{values.source_map, "source map path "},
                                     std::pair{values.dependency_file, "dependency file path "}}) {
        auto& input = inputs.front();
        if (path.empty() || !input.failure.empty()) continue;
        if (path != "stdout" && input.name != "stdin" && same_file(path, input.name)) {
            input.failure = what + path + " is the input file";
        }
        else if (same_output(path, input.output)) {
            input.failure = what + path + " is also the output path";
        }
    }
    if (!values.dependency_file.empty() && !values.source_map.empty() &&
        same_output(values.dependency_file, values.source_map)) {
        inputs.front().failure = "dependency file path " + values.dependency_file +
            " is also the source map path";
    }

    auto requests = std::vector<file_request>{};
    for (std::size_t index = 0; index < inputs.size(); ++index) {
        const auto& input = inputs[index];
        if (!input.failure.empty()) continue;
        auto options = values.translation;
        options.source_path = values.line_paths && input.name != "stdin"
            ? std::filesystem::absolute(input.name).string() : input.name;
        // Clang's decision round, rather than the translator's knowledge of callees, keeps last uses unmoved.
        if (!values.translate_only) options.decided.emplace();
        if (input.name.ends_with(".h2")) {
            options.header_guard = header_guard(input.name, input.source);
        }
        requests.push_back({index, input.source, std::move(options)});
    }
    // -exe's object files, in a temporary directory.
    auto objects_directory = std::filesystem::path{};
    if (!values.executable.empty()) {
        auto random = std::random_device{};
        auto failure = std::error_code{};
        objects_directory = std::filesystem::temp_directory_path(failure) /
            ("cppfrontier-" + std::to_string(random()) + std::to_string(random()));
        if (failure || !std::filesystem::create_directories(objects_directory, failure)) {
            return error("cannot create a temporary directory for -exe's object files");
        }
    }
    const auto object_of = [&](std::size_t index) {
        return values.compile_objects ? std::filesystem::path{inputs[index].output}
                                      : objects_directory / (std::to_string(index) + ".o");
    };
    // Each translation without errors whose outputs replace no file it read is
    // checked or compiled by Clang, in the worker that translated it.
    const auto session = values.translate_only ? std::nullopt : std::optional{compile_session(values)};
    auto outcomes = std::vector<compile_outcome>(inputs.size());
    const auto finish = [&](file_result& result) {
        const auto& input = inputs[result.index];
        const auto& translation = result.translation;
        if (translation.has_errors()) return;
        auto& outcome = outcomes[result.index];
        for (const auto& [path, what] : {std::pair{input.output, "output path "},
                 std::pair{values.source_map, "source map path "},
                 std::pair{values.dependency_file, "dependency file path "}}) {
            if (path.empty() || path == "stdout") continue;
            if (const auto read = read_path(input, translation, path); !read.empty()) {
                outcome.issues.push_back(input.name + ": error: " + what + path + " is " + read);
            }
        }
        if (outcome.issues.empty() && session) {
            compile_translation(values, *session, input, result.translation,
                                compiling ? object_of(result.index) : std::filesystem::path{}, outcome);
        }
    };
    // Verbose output reports each file's own translation time.
    auto results = std::vector<file_result>{};
    auto elapsed = std::vector<std::chrono::milliseconds>(inputs.size());
    if (values.verbose) {
        for (const auto& request : requests) {
            const auto start = std::chrono::steady_clock::now();
            results.push_back(std::move(parallel_translator{1}.translate_files({request}, finish).front()));
            elapsed[request.index] = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start);
        }
    }
    else {
        results = parallel_translator{values.jobs}.translate_files(requests, finish);
    }

    // Status lines and `@print` output go to stdout, unless an output does.
    const auto to_stdout = values.source_map == "stdout" ||
        values.dependency_file == "stdout" || std::any_of(inputs.begin(), inputs.end(),
            [](const input_file& input) { return input.output == "stdout"; });
    auto& out = to_stdout ? std::cerr : std::cout;
    auto status = 0;
    auto objects = std::vector<std::filesystem::path>{};
    auto next_result = results.begin();
    for (std::size_t index = 0; index < inputs.size(); ++index) {
        auto& input = inputs[index];
        if (!values.quiet && input.name != "stdin" && input.output != "stdout") {
            out << input.name << "...";
        }
        const auto* result = next_result != results.end() && next_result->index == index
            ? &*next_result++ : nullptr;
        auto issues = std::vector<std::string>{};
        // Printed with the errors, or after the status line when there are none.
        auto warnings = std::vector<std::string>{};
        if (!input.failure.empty()) issues.push_back(input.name + ": error: " + input.failure);
        auto& outcome = outcomes[index];
        if (result != nullptr) {
            const auto& translation = result->translation;
            out << translation.printed;
            for (const auto& issue : translation.diagnostics) {
                auto text = diagnostic_text(input.name, issue, values.colon_errors);
                if (translation.has_errors()) issues.push_back(std::move(text));
                else warnings.push_back(std::move(text));
            }
            if (!translation.has_errors()) {
                issues.insert(issues.end(), outcome.issues.begin(), outcome.issues.end());
                warnings.insert(warnings.end(), outcome.warnings.begin(), outcome.warnings.end());
                if (issues.empty() && compiling) {
                    if (!values.compile_objects) objects.push_back(object_of(index));
                }
                else if (issues.empty() && !write_output(input.output, translation.cpp1)) {
                    issues.push_back(input.name + ": error: could not open output file " +
                                     input.output);
                }
                if (issues.empty() && !values.source_map.empty() &&
                    !write_output(values.source_map, source_map_json(translation, input.output))) {
                    issues.push_back(input.name + ": error: could not open source map file " +
                                     values.source_map);
                }
                if (issues.empty() && !values.dependency_file.empty() &&
                    !write_output(values.dependency_file,
                                  dependency_rules(translation, input))) {
                    issues.push_back(input.name + ": error: could not open dependency file " +
                                     values.dependency_file);
                }
            }
        }
        // A failed translation or compilation removes its earlier output, source
        // map and dependency file, so a build cannot use those instead.
        if (result != nullptr && (result->translation.has_errors() || outcome.failed)) {
            for (const auto& path : {input.output, values.source_map, values.dependency_file}) {
                auto error = std::error_code{};
                if (!path.empty() && path != "stdout" && read_path(input, result->translation, path).empty() &&
                    std::filesystem::is_regular_file(std::filesystem::symlink_status(path, error))) {
                    std::filesystem::remove(path, error);
                }
            }
        }
        if (!issues.empty()) {
            std::cerr << '\n';
            for (const auto& issue : warnings) std::cerr << issue << '\n';
            for (const auto& issue : issues) std::cerr << issue << '\n';
            std::cerr << '\n';
            status = 1;
            continue;
        }
        if (values.quiet || input.output == "stdout") {
            for (const auto& issue : warnings) std::cerr << issue << '\n';
            continue;
        }

        const auto source = source_text::from_bytes(input.source);
        const auto has_cpp1 = std::any_of(source.lines().begin(), source.lines().end(),
            [](const source_line& line) {
                return line.category == source_category::cpp1 ||
                    line.category == source_category::preprocessor;
            });
        out << (!has_cpp1 ? " ok (all Cpp2, passes safety checks)\n"
                : source.has_cpp2() ? " ok (mixed Cpp1/Cpp2, Cpp2 code passes safety checks)\n"
                : " ok (all Cpp1)\n");
        // The statistics end their last line before the warnings follow.
        if (values.verbose) print_statistics(out, source, elapsed[index], outcomes[index]);
        if (values.verbose && !warnings.empty()) out << '\n';
        out.flush();
        for (const auto& issue : warnings) std::cerr << issue << '\n';
        if (!values.verbose || warnings.empty()) out << '\n';
    }
    if (!values.executable.empty() && status == 0) {
        if (const auto failure = link_executable(objects, values.executable); !failure.empty()) {
            status = error("linking " + values.executable + " failed: " + failure);
        }
    }
    if (!objects_directory.empty()) {
        auto failure = std::error_code{};
        std::filesystem::remove_all(objects_directory, failure);
    }
    return status;
}
