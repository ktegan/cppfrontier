#include <cppfrontier/command_line.hpp>

#include <algorithm>
#include <charconv>
#include <optional>
#include <string_view>
#include <thread>

namespace cppfrontier {

namespace {

// Upstream cppfront's command line: each flag can be abbreviated to any
// prefix that is unique among the flags, and the part of a flag's name after
// a space names its value.
enum class flag_id : std::uint8_t {
    help, version, verbose, colon_errors, quiet, emit_info,
    clean_cpp1, line_paths, import_std, include_std, pure_cpp2, no_null_checks,
    no_div_zero_checks, no_subscript_checks, no_comparison_checks, output, cwd, no_exceptions,
    no_rtti, jobs, source_map, include_directory, dependency_file,
};

// The groups of the flags, in the order that `-help` prints them.
enum class flag_group : std::uint8_t { general, safety_checks, environment, cpp1_content, output };

auto heading(flag_group group) -> std::string_view {
    switch (group) {
    case flag_group::safety_checks: return "Additional dynamic safety check controls";
    case flag_group::environment: return "Support for constrained target environments";
    case flag_group::cpp1_content: return "Cpp1 file content options";
    case flag_group::output: return "Cppfront output options";
    case flag_group::general: break;
    }
    return {};
}

constexpr auto include_flag = std::string_view{"-I"};
constexpr auto optimization_flag = std::string_view{"-O"};
constexpr auto standard_flag = std::string_view{"-std="};

// Whether a flag sets what a translation is checked as or against, or only
// what the command-line driver does with it.
enum class flag_use : std::uint8_t { translation, driver };

struct flag final {
    flag_group group = flag_group::general;
    std::string_view name;
    std::string_view description;
    flag_id id = flag_id::help;
    flag_use use = flag_use::driver;
    std::string_view synonym = {};
    std::size_t unique_prefix = 0;

    [[nodiscard]] auto takes_value() const -> bool {
        return name.find(' ') != std::string_view::npos;
    }

    // The name with the optional part of its spelling in brackets.
    [[nodiscard]] auto display_name() const -> std::string {
        const auto length = std::min(name.find(' '), name.size());
        auto result = std::string{name.substr(0, unique_prefix)};
        if (unique_prefix < length) {
            result += "[" + std::string{name.substr(unique_prefix, length - unique_prefix)} + "]";
        }
        return result + std::string{name.substr(length)};
    }
};

auto make_flags() -> std::vector<flag> {
    using enum flag_group;
    using enum flag_use;
    auto flags = std::vector<flag>{
        {general, "help", "Print help", flag_id::help, driver, "?"},
        {general, "version", "Print version information", flag_id::version, driver},
        {output, "verbose", "Print verbose output and statistics", flag_id::verbose, driver},
        {output, "format-colon-errors", "Emit ':line:col:' format for messages - lights up some tools",
         flag_id::colon_errors, driver},
        {output, "quiet", "Print only error output", flag_id::quiet, driver},
        {cpp1_content, "emit-cppfront-info", "Emit cppfrontier version in Cpp1 file", flag_id::emit_info,
         driver},
        {cpp1_content, "clean-cpp1", "Emit clean Cpp1 without #line directives", flag_id::clean_cpp1, driver},
        {cpp1_content, "line-paths", "Emit absolute paths in #line directives", flag_id::line_paths, driver},
        {general, "import-std", "import all std:: via 'import std;' - ignored if -include-std is set",
         flag_id::import_std, translation},
        {general, "include-std", "#include all std:: headers", flag_id::include_std, translation},
        {general, "pure-cpp2", "Allow Cpp2 syntax only - also sets -import-std", flag_id::pure_cpp2,
         translation},
        {safety_checks, "no-null-checks", "Disable null safety checks", flag_id::no_null_checks, translation},
        {safety_checks, "no-div-zero-checks", "Disable integer division by zero checks",
         flag_id::no_div_zero_checks, translation},
        {safety_checks, "no-subscript-checks", "Disable subscript safety checks", flag_id::no_subscript_checks,
         translation},
        {safety_checks, "no-comparison-checks", "Disable mixed-sign comparison safety checks",
         flag_id::no_comparison_checks, translation},
        {output, "output filename", "Output to 'filename' (can be 'stdout') - default is *.cpp/*.h",
         flag_id::output, driver},
        {output, "cwd path", "Change current working directory to path", flag_id::cwd, driver},
        {environment, "fno-exceptions", "Disable C++ EH - failed 'as' for 'variant' will assert",
         flag_id::no_exceptions, translation},
        {environment, "fno-rtti", "Disable C++ RTTI - using 'as' for '*'/'std::any' will assert",
         flag_id::no_rtti, translation},
        {output, "jobs count", "Translate up to 'count' files in parallel - default is the CPU count",
         flag_id::jobs, driver},
        {output, "source-map filename",
         "Write a JSON map of output lines to source lines (can be 'stdout')",
         flag_id::source_map, driver},
        {general, "I directory", "Search 'directory' for included .h2 headers - also -Idirectory",
         flag_id::include_directory, translation},
        {output, "MF filename",
         "Write a Make dependency file listing the .h2 headers read (can be 'stdout')",
         flag_id::dependency_file, driver},
    };
    for (auto first = flags.begin(); first != flags.end(); ++first) {
        for (auto second = first + 1; second != flags.end(); ++second) {
            auto shared = std::size_t{0};
            while (shared < first->name.size() && shared < second->name.size() &&
                   first->name[shared] != ' ' && second->name[shared] != ' ' &&
                   first->name[shared] == second->name[shared]) {
                ++shared;
            }
            first->unique_prefix = std::max(first->unique_prefix, shared + 1);
            second->unique_prefix = std::max(second->unique_prefix, shared + 1);
        }
    }
    return flags;
}

// The flag that `argument` (`-name` or `/name`) spells, matched as upstream:
// all of it but one trailing character, and at least the unique prefix, must
// begin the flag's name.
auto match_flag(const std::vector<flag>& flags, std::string_view argument) -> const flag* {
    if (argument.size() < 2 || (argument[0] != '-' && argument[0] != '/')) return nullptr;
    const auto text = argument.substr(1);
    for (const auto& candidate : flags) {
        const auto length = std::max(candidate.unique_prefix, argument.size() - 1);
        if (text.starts_with(candidate.name.substr(0, length)) ||
            (!candidate.synonym.empty() && text == candidate.synonym)) {
            return &candidate;
        }
    }
    return nullptr;
}

// Upstream's message for `argument`, which is no flag.
auto unknown_flag(const std::vector<flag>& flags, std::string_view argument) -> std::string {
    if (argument.size() == 1) {
        return std::string{argument} + " - missing compiler flag name (try " +
               std::string{argument} + "help)";
    }
    auto candidates = std::string{};
    for (const auto& value : flags) {
        if (value.name.starts_with(argument.substr(1))) {
            candidates += "\n  " + std::string(1, argument.front()) + value.display_name();
        }
    }
    if (candidates.empty()) {
        return std::string{argument} + " - unknown compiler flag name (try " +
               std::string(1, argument.front()) + "help)";
    }
    return std::string{argument} + " - ambiguous compiler flag name, did you mean one of these?" +
           candidates;
}

// Applies flag `id`, spelled `text`, with `argument` if it takes one.
auto apply(command_line& result, flag_id id, std::string_view text, std::string_view argument)
    -> void {
    auto& options = result.translation;
    // `-include-std` wins over `-import-std` in either order.
    const auto import_std = [&] {
        if (options.standard_library != standard_library_mode::include_all) {
            options.standard_library = standard_library_mode::import_all;
        }
    };
    switch (id) {
    case flag_id::help: result.requests.push_back(command_line_request::help); break;
    case flag_id::version: result.requests.push_back(command_line_request::version); break;
    case flag_id::verbose: result.verbose = true; break;
    case flag_id::colon_errors: result.colon_errors = true; break;
    case flag_id::quiet: result.quiet = true; break;
    case flag_id::emit_info: options.emit_version_info = true; break;
    case flag_id::clean_cpp1: options.line_directives = false; break;
    case flag_id::line_paths: result.line_paths = true; break;
    case flag_id::import_std: import_std(); break;
    case flag_id::include_std: options.standard_library = standard_library_mode::include_all; break;
    case flag_id::pure_cpp2: options.pure_cpp2 = true; import_std(); break;
    case flag_id::no_null_checks: options.check_null_dereference = false; break;
    case flag_id::no_div_zero_checks: options.check_division_by_zero = false; break;
    case flag_id::no_subscript_checks: options.check_subscripts = false; break;
    case flag_id::no_comparison_checks: options.check_comparisons = false; break;
    case flag_id::no_exceptions: options.exceptions = false; break;
    case flag_id::no_rtti: options.rtti = false; break;
    case flag_id::output: result.output = argument; break;
    case flag_id::cwd: result.cwd = std::filesystem::path{std::string{argument}}; break;
    case flag_id::source_map: result.source_map = argument; break;
    case flag_id::include_directory: options.include_directories.emplace_back(argument); break;
    case flag_id::dependency_file: result.dependency_file = argument; break;
    case flag_id::jobs: {
        auto parsed_jobs = 0u;
        const auto parsed = std::from_chars(argument.data(), argument.data() + argument.size(),
                                            parsed_jobs);
        if (parsed.ec == std::errc::result_out_of_range &&
            parsed.ptr == argument.data() + argument.size()) {
            result.error = std::string{text} + " " + std::string{argument} + " is out of range";
        }
        else if (parsed.ec != std::errc{} || parsed.ptr != argument.data() + argument.size() ||
                 parsed_jobs == 0) {
            result.error = std::string{text} + " requires a positive integer";
        }
        else {
            result.jobs = parsed_jobs;
        }
        break;
    }
    }
}

}

auto parse_command_line(std::span<const std::string> arguments) -> command_line {
    static const auto flags = make_flags();
    auto result = command_line{};
    result.jobs = std::max(1u, std::thread::hardware_concurrency());
    // The arguments after `--` are input files, even those that look like flags.
    auto files_after = std::size_t{0};
    for (std::size_t index = 0; index < arguments.size() && result.error.empty(); ++index) {
        const std::string_view argument = arguments[index];
        if (argument == "--") {
            files_after = arguments.size() - index - 1;
            result.files.insert(result.files.end(), arguments.begin() + static_cast<std::ptrdiff_t>(index) + 1,
                                arguments.end());
            break;
        }
        // The flags that cppfront does not have are matched in full, so they
        // shorten no upstream flag's prefix; the compilation flags are spelled
        // as a Cpp1 compiler's.
        const auto driver = [&] { result.driver_flags.emplace_back(argument); };
        if (argument.starts_with("-experiment=")) {
            const auto name = argument.substr(argument.find('=') + 1);
            if (name == "list") {
                result.requests.push_back(command_line_request::experiments);
                driver();
            }
            else if (!result.translation.experiments.enable(name)) {
                result.error = "unknown experiment '" + std::string{name} + "' (try -experiment=list)";
            }
        }
        else if (argument.starts_with("-borrow-rules=")) {
            result.translation.borrow_rules.emplace_back(argument.substr(argument.find('=') + 1));
        }
        else if (argument == "-no-invalidated-view") {
            result.translation.check_invalidated_view = false;
        }
        else if (argument == "-no-escaping-store") {
            result.translation.check_escaping_store = false;
        }
        else if (argument == "-no-copied-last-use") {
            result.translation.check_copied_last_use = false;
        }
        else if (argument == "-Werror") {
            result.translation.warnings_are_errors = true;
        }
        else if (argument.starts_with("-Werror=")) {
            result.translation.error_codes.emplace(argument.substr(argument.find('=') + 1));
        }
        else if (argument == "-no-use-after-move") {
            result.translation.check_use_after_move = false;
        }
        else if (argument == "-upstream-warnings") {
            result.translation.upstream_warnings = true;
        }
        else if (argument == "-view-capture-warnings") {
            result.translation.view_capture_warnings = true;
        }
        else if (argument == "-no-default-borrow-rules") {
            result.translation.default_borrow_rules = false;
        }
        else if (argument == "-checked-arithmetic") {
            result.translation.checked_arithmetic = true;
        }
        else if (argument == "-c" || argument == "-g") {
            (argument == "-c" ? result.compile_objects : result.debug_info) = true;
            driver();
        }
        else if (argument == "-library-hardening") {
            result.library_hardening = true;
            driver();
        }
        else if (argument == "-translate-only") {
            result.translate_only = true;
            driver();
        }
        else if (argument.starts_with(optimization_flag)) {
            const auto level = argument.substr(optimization_flag.size());
            if (level.size() > 1 || std::string_view{"0123szg"}.find(level) == std::string_view::npos) {
                result.error = "unsupported optimization level '" + std::string{argument} +
                               "' (-O takes 0, 1, 2, 3, s, z or g)";
            }
            result.optimization = argument == "-O0" ? std::string{} : std::string{argument};
            driver();
        }
        else if (argument == "-exe") {
            if (index + 1 >= arguments.size()) {
                result.error = "missing argument to option -exe (try -help)";
            }
            else {
                result.executable = arguments[++index];
            }
            driver();
        }
        else if (argument.starts_with(standard_flag)) {
            result.translation.standard = argument.substr(standard_flag.size());
            if (result.translation.standard != "c++20" && result.translation.standard != "c++23" &&
                result.translation.standard != "c++26") {
                result.error = "unsupported standard '" + result.translation.standard +
                               "' (-std= takes c++20, c++23 or c++26)";
            }
        }
        // `-Idirectory`, as a Cpp1 compiler's.
        else if (argument.starts_with(include_flag) && argument.size() > include_flag.size()) {
            result.translation.include_directories.emplace_back(argument.substr(include_flag.size()));
        }
        else if (const auto* matched = match_flag(flags, argument)) {
            auto value = std::string_view{};
            if (matched->takes_value()) {
                if (index + 1 >= arguments.size()) {
                    result.error = matched->id == flag_id::jobs
                        ? std::string{argument} + " requires a positive integer"
                        : "missing argument to option " + std::string{argument} + " (try -help)";
                    break;
                }
                value = arguments[++index];
            }
            apply(result, matched->id, argument, value);
            if (matched->use == flag_use::driver) driver();
        }
        else {
            result.files.emplace_back(argument);
        }
    }
    if (!result.error.empty() || !result.requests.empty()) return result;
    for (const auto& argument : std::span{result.files}.first(result.files.size() - files_after)) {
        if (argument.starts_with('-') ||
            (argument.starts_with('/') && argument.find('.') == std::string::npos)) {
            result.error = unknown_flag(flags, argument);
            result.unknown_flag = true;
            break;
        }
    }
    return result;
}

auto print_help(std::ostream& out) -> void {
    auto flags = make_flags();
    std::sort(flags.begin(), flags.end(), [](const flag& left, const flag& right) {
        return left.group < right.group || (left.group == right.group && left.name < right.name);
    });
    auto width = std::size_t{0};
    for (const auto& value : flags) width = std::max(width, value.name.size());
    constexpr auto lead = std::string_view{"  -"};
    constexpr auto gap = std::size_t{3};
    // What begins the line of an option, up to its description.
    const auto option = [&](std::string_view name) {
        auto text = std::string{lead} + std::string{name};
        text.resize(std::max(text.size(), lead.size() + width + gap), ' ');
        return text;
    };
    out << "\nUsage: cppfrontier [options] file ...\n"
           "\n  file                    source file(s) (can be 'stdin')\n"
           "\nOptions: \n";
    auto group = std::optional<flag_group>{};
    for (const auto& value : flags) {
        if (value.group != group) {
            group = value.group;
            out << '\n';
            if (const auto text = heading(value.group); !text.empty()) out << text << '\n';
        }
        auto name = value.display_name();
        if (!value.synonym.empty()) name += ", -" + std::string{value.synonym};
        out << option(name)
            << value.description << '\n';
    }
    out << "\nArithmetic checks, off by default (not in cppfront)\n"
        << option("checked-arithmetic")
        << "Report integer overflow, an out-of-range shift count or T(x) conversion\n"
        << "\nWarnings (not in cppfront)\n"
        << option("Werror[=code]")
        << "Make every warning, or those marked '[code]', an error (repeatable)\n"
        << "\nOptional warnings, off by default (not in cppfront)\n"
        << option("upstream-warnings")
        << "Warn of code that cppfront accepts too and gives another meaning\n"
        << option("view-capture-warnings")
        << "Warn of an escaping function expression that copies a caller's view, not its text\n"
        << "\nLanguage experiments, off by default (not in cppfront)\n"
        << option("experiment=name")
        << "Enable experiment 'name' - 'list' lists them, 'all' enables all\n"
        << "\nBorrow and move checks (not in cppfront)\n"
        << option("no-invalidated-view")
        << "Do not report a use of a borrow after a change to what it refers into\n"
        << option("no-escaping-store")
        << "Do not report a borrow of a local stored where it outlives the function\n"
        << option("no-use-after-move")
        << "Do not warn of a use of a name after 'move' of it\n"
        << option("no-copied-last-use")
        << "Do not warn of a copy, at the last use of a name, that 'move' would avoid\n"
        << option("borrow-rules=path")
        << "Read borrow rules, markings of declarations, from 'path' too (repeatable)\n"
        << lead << "no-default-borrow-rules\n" << std::string(option({}).size(), ' ')
        << "Do not read the standard library's borrow rules (runtime/borrow-rules.txt)\n";
    out << "\nCompilation by Clang in process (not in cppfront): Clang checks each translation,\n"
           "the typed checks read the types and callees it finds, and the Cpp1 is written\n"
           "only without errors\n";
    for (const auto& [name, description] : {
             std::pair{"c", "Compile each file to an object file - default *.o, or -output's name"},
             std::pair{"exe path", "Compile the files and link them into the executable 'path'"},
             std::pair{"g", "With -c or -exe, emit debug information for the Cpp2 lines"},
             std::pair{"O[level]", "With -c or -exe, optimize at level 0, 1 (-O), 2, 3, s, z or g"},
             std::pair{"library-hardening", "With -c or -exe, check the standard library's preconditions, as front() of an empty vector"},
             std::pair{"std=standard", "Check or compile as c++20, c++23 (default) or c++26"},
             std::pair{"translate-only", "Write the Cpp1 without Clang, so without the typed checks, as cppfront does"}}) {
        out << option(name) << description
            << '\n';
    }
}

}
