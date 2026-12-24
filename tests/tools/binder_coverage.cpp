// binder-coverage PORTS_DIR [-detail FILE] port...: binds each port's
// translation with Clang and checks that every Cpp2 call, name use, member
// name, `is`/`as`, `inspect` and declared variable is bound to the Clang node
// its lowered text produced, in every instantiation, and that the bound
// entity's name is the name the Cpp2 source spells. Fails when under 99.4%
// are bound, a name differs, or a unit is not bound outside the known
// problems listed below. Also reports the time Clang and the binder take.
#include "../../src/clang/binder.hpp"
#include "../../src/cpp1_expression_renderer.hpp"
#include "../../src/interpolation.hpp"
#include "../../src/ir_walk.hpp"

#include <cppfrontier/translator.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

using namespace cppfrontier;

namespace {

// Units that no Clang node binds, by class (clang-design/spike-bind.md, S1).
struct known_problem final {
    const char* where;  // "port:line:column"
    const char* why;
};
constexpr known_problem known_problems[] = {
    // `T is C` of a concept `C` lowers to the concept-id `C<T>`: no call, and
    // `T` is a template argument with no type location of its own.
    {"language/is_type_subject:21:27", "type subject: `T is concept` is a concept-id"},
    {"language/is_type_subject:21:29", "type subject: `T is concept` is a concept-id"},
    // `is std::vector` passes a template name, which has no type location.
    {"language/is_type_subject:26:13", "type subject: template name as an alternative"},
};

enum class unit_kind { call, name, member, is_as, inspect, decl };

auto kind_name(unit_kind kind) -> const char* {
    switch (kind) {
    case unit_kind::call: return "call";
    case unit_kind::name: return "name";
    case unit_kind::member: return "member";
    case unit_kind::is_as: return "is_as";
    case unit_kind::inspect: return "inspect";
    case unit_kind::decl: return "decl";
    }
    return "?";
}

auto state_name(binding_state state) -> const char* {
    switch (state) {
    case binding_state::bound: return "bound";
    case binding_state::dependent_only: return "bound-dependent-only";
    case binding_state::callee_unresolved: return "callee-unresolved";
    case binding_state::ambiguous: return "ambiguous";
    case binding_state::unbound: return "unbound";
    }
    return "?";
}

struct unit final {
    unit_kind kind = unit_kind::name;
    std::uint32_t line = 0;
    std::uint32_t column = 0;
    std::string text;
    // The node a check would ask about.
    std::optional<cpp2_ref> node;
    bool interpolated = false;
    bool capture = false;
};

const std::set<std::string> not_names = {
    "true", "false", "nullptr", "this", "_", "new", "sizeof", "typeid", "alignof", "decltype",
    "co_await", "co_yield", "throw", "noexcept", "requires", "type", "const", "unsafe", "static_assert",
};

auto is_identifier(const expression_token& value) -> bool {
    return value.kind == expression_token_kind::identifier && !not_names.contains(value.text) &&
        !value.text.starts_with("__cpp2_function_expression_");
}

auto token_ref(std::uint32_t line, std::uint32_t column, std::size_t size, node_kind kind) -> cpp2_ref {
    return {0, {{line, column}, {line, static_cast<std::uint32_t>(column + size)}}, kind};
}

// The units of one expression text, as spike S1 collects them.
struct collector final {
    const expression_text& text;
    std::vector<unit>& units;
    std::set<std::size_t> consumed;

    [[nodiscard]] auto spelled(std::size_t index) const -> std::string_view {
        const auto& value = text.tokens[index];
        return value.spelling.empty() ? value.text : value.spelling;
    }

    // The node of tokens [first, last), as lowering tags it.
    [[nodiscard]] auto node_of(std::size_t first, std::size_t last, node_kind kind) const -> std::optional<cpp2_ref> {
        if (first >= last) return std::nullopt;
        auto begin = text.position_of(first);
        if (const auto* rewritten = text.rewritten_at(first)) begin = rewritten->span.begin;
        if (!begin || begin->column >= 100000) return std::nullopt;
        auto end = text.position_of(last - 1);
        if (const auto* rewritten = text.rewritten_at(last - 1)) end = rewritten->span.end;
        else if (end) {
            for (const auto character : spelled(last - 1)) {
                if (character == '\n') end = source_position{end->line + 1, 1};
                else ++end->column;
            }
        }
        if (!end) return std::nullopt;
        return cpp2_ref{0, {*begin, *end}, kind};
    }

    auto add(unit_kind kind, std::size_t token, const expression& node, node_kind tagged) -> void {
        const auto at = text.position_of(token);
        if (!at) return;
        auto value = unit{kind, at->line, at->column, text.tokens[token].text};
        value.node = node_of(node.first, node.last, tagged);
        units.push_back(value);
        consumed.insert(token);
    }

    // The last identifier of a possibly qualified name, outside its template arguments.
    auto name_head(const expression& node) -> std::optional<std::size_t> {
        auto found = std::optional<std::size_t>{};
        for (auto index = node.first; index < node.last && index < text.tokens.size(); ++index) {
            const auto inside = std::any_of(node.children.begin(), node.children.end(),
                [&](const expression& child) { return index >= child.first && index < child.last; });
            if (!inside && is_identifier(text.tokens[index])) found = index;
        }
        return found;
    }

    auto head(const expression& callee) -> std::optional<std::size_t> {
        switch (callee.kind) {
        case expression_kind::name: return name_head(callee);
        case expression_kind::member: return callee.children.size() > 1 ? head(callee.children[1]) : std::nullopt;
        case expression_kind::postfix:
            if (callee.op < text.tokens.size() && text.tokens[callee.op].text == "$" && !callee.children.empty()) {
                return head(callee.children[0]);
            }
            return std::nullopt;
        default: return std::nullopt;
        }
    }

    auto walk(const expression& node) -> void {
        switch (node.kind) {
        case expression_kind::call:
            if (!node.children.empty()) {
                if (const auto at = head(node.children[0]); at && !consumed.contains(*at)) {
                    add(unit_kind::call, *at, node, node_kind::call);
                }
            }
            break;
        case expression_kind::name:
            if (const auto at = name_head(node); at && !consumed.contains(*at)) {
                // A capture's name stands for the capture `x$`.
                const auto capture = node.last == node.first + 1 && text.rewritten_at(node.first) != nullptr &&
                    !text.tokens[node.first].text.starts_with("__cpp2_function_expression_");
                add(unit_kind::name, *at, node, capture ? node_kind::capture : node_kind::name);
            }
            return;  // template arguments are types
        case expression_kind::member:
            if (!node.children.empty()) walk(node.children[0]);
            if (node.children.size() > 1) {
                if (const auto at = head(node.children[1]); at && !consumed.contains(*at)) {
                    add(unit_kind::member, *at, node, node_kind::member);
                }
            }
            return;
        case expression_kind::is_as:
            if (node.op < text.tokens.size()) add(unit_kind::is_as, node.op, node, node_kind::is_as);
            if (!node.children.empty()) walk(node.children[0]);
            return;
        case expression_kind::inspect:
            if (node.op < text.tokens.size()) add(unit_kind::inspect, node.op, node, node_kind::inspect);
            break;
        default: break;
        }
        for (const auto& child : node.children) walk(child);
    }

    // The units of the interpolations `(...)$` in string literals.
    auto interpolations() -> void {
        for (std::size_t index = 0; index < text.tokens.size(); ++index) {
            if (text.tokens[index].kind != expression_token_kind::string) continue;
            for (const auto& nested : interpolated_texts(text, index)) {
                const auto first = units.size();
                auto values = collector{nested, units};
                values.walk(nested.root);
                values.interpolations();
                for (auto at = first; at < units.size(); ++at) units[at].interpolated = true;
            }
        }
    }
};

auto spelled_at(const std::string& source, source_position at, const std::string& name) -> bool {
    std::size_t offset = 0;
    for (std::uint32_t line = 1; line < at.line; ++line) {
        offset = source.find('\n', offset);
        if (offset == std::string::npos) return false;
        ++offset;
    }
    if (at.column == 0 || offset + at.column - 1 >= source.size()) return false;
    return source.compare(offset + at.column - 1, name.size(), name) == 0;
}

auto add_decl(std::vector<unit>& units, const std::string& source, source_position at, const std::string& name) -> void {
    if (name.empty() || name == "_" || name == "this" || at.line == 0) return;
    if (!spelled_at(source, at, name)) return;  // generated, such as `that`
    auto value = unit{unit_kind::decl, at.line, at.column, name};
    value.node = token_ref(at.line, at.column, name.size(), node_kind::name);
    units.push_back(value);
}

auto collect_units(const translation_result& result, const std::string& source) -> std::vector<unit> {
    auto units = std::vector<unit>{};
    ir_detail::visit_source_texts(result.program, [&](const expression_text& text) {
        auto values = collector{text, units};
        values.walk(text.root);
        values.interpolations();
    });
    ir_detail::visit_declarations(result.program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind != declaration_kind::function) return;
        for (const auto& parameter : declaration.parameters) {
            add_decl(units, source, parameter.name_span.begin, parameter.name);
        }
    }, [&](const statement& value) {
        std::visit([&](const auto& form) {
            using F = std::remove_cvref_t<decltype(form)>;
            if constexpr (std::is_same_v<F, statement::declaration_form>) {
                if (form.declaration && form.declaration->kind == declaration_kind::object &&
                    !form.declaration->is_alias) {
                    add_decl(units, source, value.span.begin, form.declaration->name);
                }
            }
            else if constexpr (std::is_same_v<F, statement::destructuring_form>) {
                for (const auto& binding : form.bindings) add_decl(units, source, binding.span.begin, binding.name);
            }
            else if constexpr (std::is_same_v<F, statement::block_form>) {
                for (const auto& parameter : form.parameters) {
                    add_decl(units, source, parameter.value.name_span.begin, parameter.value.name);
                }
                for (const auto& handler : form.handlers) {
                    add_decl(units, source, handler.caught.name_span.begin, handler.caught.name);
                }
            }
            else if constexpr (std::is_same_v<F, statement::loop_form>) {
                if (form.range_parameter) {
                    add_decl(units, source, form.range_parameter->name_span.begin, form.range_parameter->name);
                }
                for (const auto& binding : form.bindings) add_decl(units, source, binding.span.begin, binding.name);
            }
            else if constexpr (std::is_same_v<F, statement::if_form>) {
                for (const auto& binding : form.bindings) add_decl(units, source, binding.span.begin, binding.name);
            }
        }, value.form);
    });
    // A capture `x$` or `x&$` reads the lambda's copy, `_N`.
    auto starts = std::vector<std::size_t>{0};
    for (std::size_t at = 0; at < source.size(); ++at) {
        if (source[at] == '\n') starts.push_back(at + 1);
    }
    for (auto& value : units) {
        if (value.line == 0 || value.line > starts.size()) continue;
        auto at = starts[value.line - 1] + value.column - 1 + value.text.size();
        if (at < source.size() && source[at] == '&') ++at;
        if (at < source.size() && source[at] == '$') value.capture = true;
    }
    std::sort(units.begin(), units.end(), [](const unit& left, const unit& right) {
        return std::tie(left.line, left.column, left.kind) < std::tie(right.line, right.column, right.kind);
    });
    units.erase(std::unique(units.begin(), units.end(), [](const unit& left, const unit& right) {
        return left.line == right.line && left.column == right.column && left.kind == right.kind;
    }), units.end());
    return units;
}

// The Cpp2 spelling of a name that lowering renames (spike S1).
auto key_of(const std::string& text) -> std::string {
    static const std::map<std::string, std::string> renamed = {
        {"as_", "as"}, {"is_value", "is"}, {"cpp2_default", "default"}, {"type_is", "is"},
        {"int8_t", "i8"}, {"int16_t", "i16"}, {"int32_t", "i32"}, {"int64_t", "i64"},
        {"uint8_t", "u8"}, {"uint16_t", "u16"}, {"uint32_t", "u32"}, {"uint64_t", "u64"},
    };
    if (const auto found = renamed.find(text); found != renamed.end()) return found->second;
    if (text.starts_with("__cpp2_ufcs_")) return text.substr(12);
    return text;
}

auto line_of(const std::string& source, std::uint32_t line) -> std::string {
    std::size_t at = 0;
    for (std::uint32_t current = 1; current < line && at != std::string::npos; ++current) {
        at = source.find('\n', at);
        if (at != std::string::npos) ++at;
    }
    if (at == std::string::npos) return {};
    const auto end = source.find('\n', at);
    auto text = source.substr(at, end == std::string::npos ? std::string::npos : end - at);
    const auto first = text.find_first_not_of(" \t");
    return first == std::string::npos ? "" : text.substr(first);
}

}

auto main(int argc, char** argv) -> int {
    if (argc < 3) {
        std::cerr << "usage: binder-coverage PORTS_DIR [-detail FILE] port...\n";
        return 2;
    }
    const auto ports = std::filesystem::path{argv[1]};
    auto detail = std::ofstream{};
    auto inputs = std::vector<std::string>{};
    for (int index = 2; index < argc; ++index) {
        const auto argument = std::string{argv[index]};
        if (argument == "-detail" && index + 1 < argc) detail.open(argv[++index]);
        else inputs.push_back(argument);
    }
    auto sessions = std::map<std::string, std::unique_ptr<clang_session>>{};
    auto totals = std::map<std::string, std::map<std::string, std::size_t>>{};
    auto units_total = std::size_t{0};
    auto bound_total = std::size_t{0};
    auto mismatches = std::size_t{0};
    auto unexpected = std::size_t{0};
    auto parse_seconds = 0.0;
    auto bind_seconds = 0.0;
    auto known_seen = std::set<std::string>{};
    for (const auto& port : inputs) {
        const auto path = ports / (port + ".cpp2");
        auto stream = std::ifstream{path};
        auto buffer = std::stringstream{};
        buffer << stream.rdbuf();
        const auto source = buffer.str();
        const auto result = translator{}.translate({.source = source, .path = path.string()});
        if (source.empty() || result.has_errors()) {
            std::cout << port << ": not translated\n";
            ++unexpected;
            continue;
        }
        const auto standard = source.find("// cxx-std: c++26") != std::string::npos ? "c++2c" : "c++23";
        auto& session = sessions[standard];
        if (!session) session = std::make_unique<clang_session>(clang_session_options{.standard = standard});
        const auto bound = bind_translation(*session, result.lowered, path.stem().string() + ".cpp");
        if (!bound.facts || bound.unit.error_count() > 0) {
            std::cout << port << ": Clang failed\n";
            for (const auto& value : bound.unit.diagnostics()) std::cout << "  " << value.line << ": " << value.message << "\n";
            ++unexpected;
            continue;
        }
        parse_seconds += bound.parse_seconds;
        bind_seconds += bound.bind_seconds;
        const auto& facts = *bound.facts;
        const auto units = collect_units(result, source);
        auto per_file = std::map<std::string, std::size_t>{};
        if (detail) detail << "==== " << port << "\n";
        for (const auto& value : units) {
            const auto where = port + ":" + std::to_string(value.line) + ":" + std::to_string(value.column);
            auto report = value.node ? facts.report(*value.node) : binding_report{};
            const auto status = std::string{value.node ? state_name(report.state) : "no-node"};
            ++totals[kind_name(value.kind)][status];
            ++per_file[status];
            ++units_total;
            if (report.pack) ++totals["(rule)"]["pack"];
            if (report.state == binding_state::bound) ++bound_total;
            if (report.state == binding_state::bound && value.kind != unit_kind::inspect) {
                const auto want = key_of(value.text);
                auto named = report.names.empty();
                for (const auto& name : report.names) {
                    const auto got = key_of(name);
                    const auto capture_unit = want.size() > 1 && want[0] == '_' && std::isdigit(static_cast<unsigned char>(want[1]));
                    named = named || got == want || capture_unit ||
                        (value.capture && got.size() > 1 && got[0] == '_');
                }
                if (report.names.empty()) ++totals["(check)"]["no-name-to-check"];
                if (!named) {
                    ++mismatches;
                    std::cout << "NAME-DIFFERS " << where << " " << kind_name(value.kind) << " '" << value.text
                              << "' | " << line_of(source, value.line) << "\n";
                    for (std::size_t line = 0; line < report.detail.size() && line < 4; ++line) {
                        std::cout << "    " << report.detail[line] << "\n";
                    }
                }
            }
            if (detail) {
                detail << value.line << ":" << value.column << " " << kind_name(value.kind)
                       << (value.interpolated ? "(interp)" : "") << " '" << value.text << "' " << status << "\n";
                for (const auto& line : report.detail) detail << "    " << line << "\n";
            }
            if (report.state != binding_state::bound && report.state != binding_state::dependent_only) {
                const auto known = std::find_if(std::begin(known_problems), std::end(known_problems),
                    [&](const known_problem& problem) { return where == problem.where; });
                if (known != std::end(known_problems)) {
                    known_seen.insert(where);
                    std::cout << "known " << where << " " << status << ": " << known->why << "\n";
                    continue;
                }
                ++unexpected;
                std::cout << "PROBLEM " << where << " " << kind_name(value.kind) << " '" << value.text << "' "
                          << status << " | " << line_of(source, value.line) << "\n";
                for (std::size_t line = 0; line < report.detail.size() && line < 6; ++line) {
                    std::cout << "    " << report.detail[line] << "\n";
                }
            }
        }
        std::cout << port << ": " << units.size() << " units, clang " << static_cast<int>(bound.parse_seconds * 1000)
                  << " ms, bind " << static_cast<int>(bound.bind_seconds * 1000) << " ms";
        for (const auto& [status, count] : per_file) std::cout << ", " << status << " " << count;
        std::cout << "\n";
    }
    std::cout << "TOTAL units " << units_total << "\n";
    for (const auto& [kind, counts] : totals) {
        std::cout << "  " << kind << ":";
        for (const auto& [status, count] : counts) std::cout << " " << status << "=" << count;
        std::cout << "\n";
    }
    const auto share = units_total ? 100.0 * static_cast<double>(bound_total) / static_cast<double>(units_total) : 0.0;
    std::printf("bound %zu/%zu (%.2f%%), name mismatches %zu, unexpected problems %zu\n", bound_total, units_total,
                share, mismatches, unexpected);
    std::printf("Clang %.0f ms, binder %.0f ms over %zu ports (binder %.1f%% of Clang)\n", parse_seconds * 1000,
                bind_seconds * 1000, inputs.size(), parse_seconds > 0 ? 100 * bind_seconds / parse_seconds : 0.0);
    return share >= 99.4 && mismatches == 0 && unexpected == 0 ? 0 : 1;
}
