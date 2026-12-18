#pragma once

#include <cppfrontier/diagnostic.hpp>
#include <cppfrontier/experiments.hpp>
#include <cppfrontier/ir.hpp>
#include <cppfrontier/options.hpp>
#include <cppfrontier/token.hpp>

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

// The check registry's entry: a check reads the program, and in the typed
// phase the compiler's facts, and reports diagnostics.

namespace cppfrontier {

class facts;
class scope_model;

enum class check_phase : std::uint8_t {
    pre_clang,  // before the lowered program is compiled; reads the Cpp2 program only
    typed       // after the compile, for each instantiation; reads `facts` too
};

// A file of a translation unit: its program, and the facts as its own
// checks read them (`file_facts`).
struct unit_file final {
    const ir_program& program;
    const facts& types;
};

// The files of a translation unit, the main file (0) and each `.h2` header
// (n), and the facts of all of them, whose nodes are in their own files.
struct unit_files final {
    const facts& all;
    std::vector<unit_file> files;
};

struct check_input final {
    const ir_program& program;
    const scope_model& scopes;
    const token_list& tokens;
    const translation_options& options;
    // Null in the `pre_clang` phase.
    const facts* types = nullptr;
    // The unit the program is a file of, in the `typed` phase; or null, when
    // the program is read alone.
    const unit_files* unit = nullptr;
};

struct check final {
    std::string_view name;
    check_phase phase{};
    // The experiment the check belongs to, which must be enabled for it to run.
    std::optional<experiment_id> experiment;
    // Adds its diagnostics to the list, and may remove those it replaces.
    auto (*run)(const check_input& input, std::vector<diagnostic>& diagnostics) -> void = nullptr;
    // False for a check that an earlier error may mislead: it does not run
    // once the list holds an error.
    bool after_errors = true;
};

}
