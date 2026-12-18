#include <catch2/catch_all.hpp>

#include <cppfrontier/lowered.hpp>
#include <cppfrontier/translator.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

// The lowered output's tags, checked against the Cpp2 source: the ranges
// nest, a range tagged `verbatim` copies its node's source text, a range of
// one output token made for one Cpp2 token has its text or alias (spike S1),
// and every output byte other than white space is in a range, except on
// directive lines. The coverage, the share of the output identifiers,
// literals and operators matching a Cpp2 token of their source line that lie
// in a range tagged with that token, is reported with
// CPPFRONTIER_PIECE_MAP_DUMP set, which also lists the tokens not covered and
// the bytes not tagged.

namespace {

using namespace cppfrontier;

// The programs of the binding spike (clang-design/spike-bind.md, S1).
constexpr auto ports = std::array{
    "programs/life", "programs/fixed_point", "programs/event_bus", "programs/access_control",
    "programs/text_diff", "programs/elevator", "programs/turn_based_combat",
    "programs/expression_templates", "programs/static_vector", "programs/astar",
    "programs/shape_erasure", "programs/forth", "programs/avl_set", "programs/markdown",
    "programs/graph_search_generic", "programs/stack_vm", "programs/mini_interpreter",
    "programs/closures", "programs/generic_templates", "programs/containers_generic",
    "language/inspect_interpolated_values", "language/capture_after_is",
    "language/function_expression_returns", "language/qualified_ufcs",
    "language/capture_nested", "language/dependent_base_members", "language/pack_captures",
    "language/format_print", "language/optional_expected", "language/is_type_subject",
    "language/bank", "programs/json_union"};

// `.h2` headers, lowered with a header guard.
constexpr auto headers = std::array{
    "programs/geometry.h2", "programs/shape_scene.h2", "programs/doc_tree.h2",
    "language/header_link.h2", "language/header_cpp1_mix.h2",
    "language/header_namespace_split.h2", "language/contract_header_link.h2"};

// The Cpp2 spelling of an output token that lowering renames (spike S1).
auto key_of(std::string_view text) -> std::string_view {
    static const auto renamed = std::map<std::string_view, std::string_view>{
        {"as_", "as"}, {"is_value", "is"}, {"type_is", "is"}, {"cpp2_default", "default"},
        {"int8_t", "i8"}, {"int16_t", "i16"}, {"int32_t", "i32"}, {"int64_t", "i64"},
        {"uint8_t", "u8"}, {"uint16_t", "u16"}, {"uint32_t", "u32"}, {"uint64_t", "u64"},
        {"int", "i32"}};
    if (const auto found = renamed.find(text); found != renamed.end()) return found->second;
    if (text.starts_with("__cpp2_ufcs_")) return text.substr(12);
    return text;
}

enum class token_class { identifier, literal, operator_ };

struct output_token final {
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
    token_class kind{};
};

auto is_word(char value) -> bool {
    return std::isalnum(static_cast<unsigned char>(value)) || value == '_';
}

// The identifiers, literals and operators of Cpp1 `text`, without directives and comments.
auto lex(std::string_view text) -> std::vector<output_token> {
    static constexpr auto operators = std::array<std::string_view, 27>{
        "<=>", "<<=", ">>=", "->*", "...", "::", "->", "++", "--", "<<", ">>", "<=", ">=",
        "==", "!=", "&&", "||", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", ".*", "##"};
    auto result = std::vector<output_token>{};
    auto line_begins = true;
    for (std::size_t at = 0; at < text.size();) {
        const auto character = text[at];
        const auto rest = text.substr(at);
        if (character == '\n') {
            line_begins = true;
            ++at;
            continue;
        }
        if (character == ' ' || character == '\t' || character == '\r') {
            ++at;
            continue;
        }
        if (line_begins && character == '#') {
            while (at < text.size() && (text[at] != '\n' || text[at - 1] == '\\')) ++at;
            continue;
        }
        line_begins = false;
        if (rest.starts_with("//")) {
            at = std::min(text.find('\n', at), text.size());
            continue;
        }
        if (rest.starts_with("/*")) {
            at = std::min(text.find("*/", at + 2), text.size() - 2) + 2;
            continue;
        }
        const auto begin = at;
        auto kind = token_class::operator_;
        if (std::isdigit(static_cast<unsigned char>(character)) ||
            (character == '.' && at + 1 < text.size() &&
             std::isdigit(static_cast<unsigned char>(text[at + 1])))) {
            kind = token_class::literal;
            while (at < text.size() && (is_word(text[at]) || text[at] == '.' || text[at] == '\'' ||
                                        ((text[at] == '+' || text[at] == '-') &&
                                         std::string_view{"eEpP"}.find(text[at - 1]) !=
                                             std::string_view::npos))) {
                ++at;
            }
        }
        else if (is_word(character)) {
            kind = token_class::identifier;
            while (at < text.size() && is_word(text[at])) ++at;
            const auto word = text.substr(begin, at - begin);
            // A raw string, or a prefixed literal.
            if (at < text.size() && (text[at] == '"' || text[at] == '\'') &&
                (word == "R" || word == "u8R" || word == "uR" || word == "UR" || word == "LR" ||
                 word == "u8" || word == "u" || word == "U" || word == "L")) {
                kind = token_class::literal;
                if (word.ends_with('R')) {
                    const auto open = text.find('(', at);
                    const auto close = ")" + std::string{text.substr(at + 1, open - at - 1)} + "\"";
                    at = text.find(close, open) + close.size();
                }
                else {
                    const auto quote = text[at++];
                    while (at < text.size() && text[at] != quote) at += text[at] == '\\' ? 2 : 1;
                    ++at;
                }
            }
        }
        else if (character == '"' || character == '\'') {
            kind = token_class::literal;
            ++at;
            while (at < text.size() && text[at] != character) at += text[at] == '\\' ? 2 : 1;
            ++at;
        }
        else {
            const auto found = std::ranges::find_if(operators, [&](std::string_view value) {
                return rest.starts_with(value);
            });
            at += found != operators.end() ? found->size() : 1;
        }
        result.push_back({static_cast<std::uint32_t>(begin), static_cast<std::uint32_t>(at), kind});
    }
    return result;
}

// Cpp1 keywords that lowering writes for the structure of the code.
auto is_structure_keyword(std::string_view text) -> bool {
    static const auto keywords = std::set<std::string_view>{
        "if", "else", "for", "while", "do", "return", "break", "continue", "struct", "class",
        "const", "constexpr", "consteval", "requires", "template", "typename", "namespace",
        "using", "static", "inline", "public", "private", "protected", "try", "catch", "throw",
        "this", "operator", "virtual", "override", "final", "noexcept", "default", "delete",
        "decltype", "mutable", "friend", "explicit", "switch", "case", "static_assert",
        "concept", "auto", "void"};
    return keywords.contains(text);
}

// Separators, brackets and the punctuation of declarations and types, which
// lowering writes for the structure of the code too.
auto is_separator(std::string_view text) -> bool {
    static const auto separators = std::set<std::string_view>{
        "(", ")", "[", "]", "{", "}", ",", ";", ":", ".", "->", "<", ">", "=", "*", "&", "...",
        "::"};
    return separators.contains(text);
}

struct counts final {
    std::size_t candidates = 0;
    std::size_t covered = 0;
};

}

TEST_CASE("lowered ranges nest and copy their Cpp2 tokens", "[piece-map]") {
    const auto dump = std::getenv("CPPFRONTIER_PIECE_MAP_DUMP") != nullptr;
    auto totals = std::map<token_class, counts>{};
    auto ranges = std::size_t{0};
    auto verbatim = std::size_t{0};
    auto untagged = std::size_t{0};
    auto inputs = std::vector<std::string>{};
    for (const auto* port : ports) inputs.push_back(std::string{port} + ".cpp2");
    inputs.insert(inputs.end(), headers.begin(), headers.end());
    for (const auto& port : inputs) {
        CAPTURE(port);
        const auto header = port.ends_with(".h2");
        const auto path = std::filesystem::path{CPPFRONTIER_PORTS_DIR} / port;
        auto stream = std::ifstream{path};
        auto buffer = std::stringstream{};
        buffer << stream.rdbuf();
        const auto source = buffer.str();
        REQUIRE_FALSE(source.empty());
        auto options = translation_options{};
        options.source_path = path.string();
        if (header) options.header_guard = "PIECE_MAP_H2";
        const auto result = translator{}.translate_source(source, options);
        REQUIRE_FALSE(result.has_errors());
        const auto& lowered = result.lowered.main;
        REQUIRE(lowered.text == result.cpp1);
        REQUIRE(lowered.path == path.stem().string() + (header ? ".h" : ".cpp"));
        REQUIRE(lowered.line_map() == result.source_map);

        auto line_starts = std::vector<std::size_t>{0};
        for (std::size_t at = 0; at < source.size(); ++at) {
            if (source[at] == '\n') line_starts.push_back(at + 1);
        }
        const auto offset_of = [&](source_position at) {
            return line_starts.at(at.line - 1) + at.column - 1;
        };
        const auto source_of = [&](const cpp2_ref& node) {
            const auto begin = offset_of(node.span.begin);
            return std::string_view{source}.substr(begin, offset_of(node.span.end) - begin);
        };
        const auto output_of = [&](const lowered_range& range) {
            return std::string_view{lowered.text}.substr(range.begin, range.end - range.begin);
        };

        auto open = std::vector<const lowered_range*>{};
        for (const auto& range : lowered.map) {
            CAPTURE(range.begin, range.end, output_of(range));
            REQUIRE(range.begin < range.end);
            REQUIRE(range.end <= lowered.text.size());
            while (!open.empty() && open.back()->end <= range.begin) open.pop_back();
            REQUIRE((open.empty() || range.end <= open.back()->end));
            open.push_back(&range);
            REQUIRE(range.node.file == 0);
            REQUIRE(range.node.span.begin <= range.node.span.end);
            ++ranges;
            const auto text = output_of(range);
            const auto written = source_of(range.node);
            if (range.role == piece_role::verbatim) {
                ++verbatim;
                CHECK(text == written);
            }
            else if ((range.node.kind == node_kind::name || range.node.kind == node_kind::operator_ ||
                      range.node.kind == node_kind::type) &&
                     lex(text).size() == 1 && lex(written).size() == 1 && written != "_") {
                CHECK(key_of(text) == key_of(written));
            }
        }

        // Every output byte other than white space is in a range, except on directive lines.
        {
            auto covered_to = std::uint32_t{0};
            auto in_range = std::vector<bool>(lowered.text.size());
            for (const auto& range : lowered.map) {
                for (auto at = std::max(range.begin, covered_to); at < range.end; ++at) in_range[at] = true;
                covered_to = std::max(covered_to, range.end);
            }
            for (std::size_t begin = 0; begin < lowered.text.size();) {
                const auto end = std::min(lowered.text.find('\n', begin), lowered.text.size());
                const auto line_text = std::string_view{lowered.text}.substr(begin, end - begin);
                const auto first = line_text.find_first_not_of(" \t");
                if (first != std::string_view::npos && line_text[first] != '#') {
                    auto missed = std::string{};
                    for (auto at = begin + first; at < end; ++at) {
                        const auto character = lowered.text[at];
                        if (character != ' ' && character != '\t' && !in_range[at]) missed += character;
                    }
                    untagged += missed.size();
                    if (!missed.empty() && dump) {
                        std::cerr << port << "\tuntagged\t" << missed << "\t" << line_text << '\n';
                    }
                }
                begin = end + 1;
            }
        }

        // The Cpp2 token keys of each source line, and the source line of each output line.
        auto keys = std::map<std::uint32_t, std::set<std::string_view>>{};
        for (const auto& value : result.tokens) {
            if (value.kind != token_kind::end_of_file) keys[value.span.begin.line].insert(key_of(value.text));
        }
        auto source_line = std::map<std::uint32_t, std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            source_line[generated.line] = original.line;
        }
        // The output tokens, swept with the ranges that hold them.
        auto next = std::size_t{0};
        open.clear();
        auto line = std::uint32_t{1};
        auto counted = std::size_t{0};
        for (const auto& token : lex(lowered.text)) {
            line += static_cast<std::uint32_t>(std::count(lowered.text.begin() + counted,
                                                          lowered.text.begin() + token.begin, '\n'));
            counted = token.begin;
            while (next < lowered.map.size() && lowered.map[next].begin <= token.begin) {
                while (!open.empty() && open.back()->end <= lowered.map[next].begin) open.pop_back();
                open.push_back(&lowered.map[next++]);
            }
            while (!open.empty() && open.back()->end <= token.begin) open.pop_back();
            const auto text = std::string_view{lowered.text}.substr(token.begin, token.end - token.begin);
            if (is_structure_keyword(text) || is_separator(text)) continue;
            const auto mapped = source_line.find(line);
            if (mapped == source_line.end()) continue;
            const auto line_keys = keys.find(mapped->second);
            if (line_keys == keys.end() || !line_keys->second.contains(key_of(text))) continue;
            auto& count = totals[token.kind];
            ++count.candidates;
            // A capture's name `_N` is covered by the capture `x$` it stands for.
            const auto covered = std::any_of(open.begin(), open.end(), [&](const lowered_range* range) {
                return range->end >= token.end &&
                    (key_of(source_of(range->node)) == key_of(text) ||
                     (range->node.kind == node_kind::capture && range->begin == token.begin &&
                      range->end == token.end));
            });
            if (covered) ++count.covered;
            else if (dump) {
                const auto line_begin = lowered.text.rfind('\n', token.begin) + 1;
                std::cerr << port << '\t' << mapped->second << '\t' << text << '\t'
                          << (open.empty() ? -1 : static_cast<int>(open.back()->node.kind)) << '\t'
                          << lowered.text.substr(line_begin,
                                                 lowered.text.find('\n', token.begin) - line_begin)
                          << '\n';
            }
        }
    }
    const auto names = std::map<token_class, std::string_view>{
        {token_class::identifier, "identifiers"}, {token_class::literal, "literals"},
        {token_class::operator_, "operators"}};
    auto summary = "ranges " + std::to_string(ranges) + " (verbatim " + std::to_string(verbatim) +
        "); untagged bytes " + std::to_string(untagged);
    for (const auto& [kind, count] : totals) {
        summary += "; " + std::string{names.at(kind)} + " covered " + std::to_string(count.covered) +
            "/" + std::to_string(count.candidates);
    }
    if (dump) std::cerr << summary << '\n';
    CAPTURE(summary);
    CHECK(untagged == 0);
    // Floors at the coverage measured.
    CHECK(totals[token_class::identifier].covered * 100 >= totals[token_class::identifier].candidates * 83);
    CHECK(totals[token_class::literal].covered * 100 >= totals[token_class::literal].candidates * 97);
    CHECK(totals[token_class::operator_].covered * 100 >= totals[token_class::operator_].candidates * 85);
}
