#pragma once

#include <cppfrontier/options.hpp>

#include <cstdint>
#include <filesystem>
#include <ostream>
#include <span>
#include <string>
#include <vector>

namespace cppfrontier {

// What `-help`, `-version` and `-experiment=list` ask to print.
enum class command_line_request : std::uint8_t { help, version, experiments };

// What a command line, cppfront's with cppfrontier's flags, sets.
struct command_line final {
    translation_options translation;
    // The arguments that are not flags, and every argument after `--`.
    std::vector<std::string> files;
    std::string output;
    std::string source_map;
    std::string dependency_file;
    std::filesystem::path cwd;
    // -c: an object file of each input; -exe: an executable of all of them.
    bool compile_objects = false;
    std::string executable;
    // -translate-only: no Clang.
    bool translate_only = false;
    bool debug_info = false;
    // -library-hardening: with -c or -exe, the standard library checks its preconditions.
    bool library_hardening = false;
    // -O<level>, Clang's flag as written; empty for none.
    std::string optimization;
    // Default: the CPU count.
    unsigned jobs = 0;
    bool quiet = false;
    bool verbose = false;
    bool colon_errors = false;
    bool line_paths = false;
    // In order, what to print instead of translating.
    std::vector<command_line_request> requests;
    // The flags given, as written, that set something other than what a
    // translation is checked as or against: printing, the outputs and their
    // content, and compilation. The language server rejects them.
    std::vector<std::string> driver_flags;
    // Why the command line is invalid; empty if it is valid.
    std::string error;
    // The error is an unknown or ambiguous flag, in cppfront's message.
    bool unknown_flag = false;
};

// Reads `arguments`, the command line without the program name. A flag-like
// file argument is an error only without a request to print.
auto parse_command_line(std::span<const std::string> arguments) -> command_line;

auto print_help(std::ostream& out) -> void;

}
