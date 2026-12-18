#include "included_headers.hpp"

#include <cppfrontier/cpp1_model.hpp>
#include <cppfrontier/include_policy.hpp>

#include "ir_walk.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <utility>

namespace cppfrontier {

namespace {

// As a Cpp1 compiler's limit on nested `#include`s.
constexpr auto max_include_depth = std::size_t{200};

// The key of the file at `path`, the same for each spelling of its path.
auto canonical_key(const std::string& path) -> std::string {
    auto error = std::error_code{};
    const auto absolute = std::filesystem::absolute(path, error);
    auto canonical = std::filesystem::weakly_canonical(absolute, error);
    if (error) canonical = absolute;
    return canonical.lexically_normal().string();
}

auto position_key(const std::string& path, source_position at) -> std::string {
    return path + "(" + std::to_string(at.line) + "," + std::to_string(at.column) + ")";
}

auto before(const source_position& left, const source_position& right) -> bool {
    return left.line != right.line ? left.line < right.line : left.column < right.column;
}

// Whether one of `spans`, which are sorted and do not overlap, holds `at`.
auto inside(const std::vector<source_span>& spans, const source_position& at) -> bool {
    const auto next = std::upper_bound(spans.begin(), spans.end(), at,
        [](const source_position& value, const source_span& span) {
            return before(value, span.begin);
        });
    return next != spans.begin() && !before(std::prev(next)->end, at);
}

}

// The first error of `translation`, of the header at `path`, or of the header
// it includes that has it.
auto included_headers::first_error(const translation_result& translation,
                                   const std::string& path) const -> std::string {
    const diagnostic* first = nullptr;
    for (const auto& value : translation.diagnostics) {
        if (value.severity != diagnostic_severity::error) continue;
        const auto& at = value.span.begin;
        if (!first || std::pair{at.line, at.column} <
                          std::pair{first->span.begin.line, first->span.begin.column}) {
            first = &value;
        }
    }
    const auto key = position_key(path, first->span.begin);
    if (const auto nested = nested_errors_.find(key); nested != nested_errors_.end()) {
        return nested->second;
    }
    return key + ": " + first->message;
}

namespace {

auto read_text(const translation_options& options, const std::string& path)
    -> std::optional<std::string> {
    if (options.read_file) {
        if (auto text = options.read_file(path)) return text;
    }
    auto error = std::error_code{};
    if (!std::filesystem::is_regular_file(path, error)) return std::nullopt;
    auto input = std::ifstream(path, std::ios::binary);
    if (!input) return std::nullopt;
    auto buffer = std::ostringstream{};
    buffer << input.rdbuf();
    if (!input.good() && !input.eof()) return std::nullopt;
    return buffer.str();
}

// Where `name`, written `#include "name"` (`quoted`) or `#include <name>` in
// the file at `from`, may be: itself when absolute, else in the directory of
// `from` when quoted, then in each include directory.
auto candidates(const std::string& name, bool quoted, const std::string& from,
                const std::vector<std::string>& directories) -> std::vector<std::string> {
    const auto written = std::filesystem::path{name};
    if (written.is_absolute()) return {name};
    auto result = std::vector<std::string>{};
    if (quoted) result.push_back((std::filesystem::path{from}.parent_path() / written).string());
    for (const auto& directory : directories) {
        result.push_back((std::filesystem::path{directory} / written).string());
    }
    return result;
}

// The word after the name of directive line `index`, `X` of `#ifndef X`.
auto directive_argument(const source_text& source, std::size_t index) -> std::string_view {
    auto text = directive_text(source, index);
    const auto name = directive_name(source, index);
    text.remove_prefix(text.find(name) + name.size());
    text.remove_prefix(std::min(text.find_first_not_of(" \t"), text.size()));
    auto length = std::size_t{0};
    while (length < text.size() && (std::isalnum(static_cast<unsigned char>(text[length])) != 0 ||
                                    text[length] == '_')) {
        ++length;
    }
    return text.substr(0, length);
}

// The lines of the `#ifndef X` and `#endif` of a whole-file include guard,
// as compilers detect one: `#ifndef X` first, `#define X` next, and the
// `#endif` that ends its group last, without `#else` or `#elif`.
auto whole_file_guard(const source_text& source) -> std::optional<std::pair<std::size_t, std::size_t>> {
    const auto& lines = source.lines();
    auto code = std::vector<std::size_t>{};
    for (auto index = std::size_t{0}; index < lines.size(); ++index) {
        const auto category = lines[index].category;
        if (category != source_category::empty && category != source_category::comment &&
            !continues_line(source, index)) {
            code.push_back(index);
        }
    }
    if (code.size() < 3 || directive_name(source, code[0]) != "ifndef" ||
        directive_name(source, code[1]) != "define" ||
        directive_argument(source, code[0]).empty() ||
        directive_argument(source, code[0]) != directive_argument(source, code[1])) {
        return std::nullopt;
    }
    auto depth = 0;
    for (auto at = std::size_t{0}; at < code.size(); ++at) {
        const auto name = directive_name(source, code[at]);
        if (name == "if" || name == "ifdef" || name == "ifndef") ++depth;
        if (depth == 1 && (name == "else" || name == "elif" || name == "elifdef" ||
                           name == "elifndef")) {
            return std::nullopt;
        }
        if (name == "endif" && --depth == 0) {
            if (at + 1 != code.size()) return std::nullopt;
            return std::pair{code[0], code[at]};
        }
    }
    return std::nullopt;
}

}

auto included_headers::enter_input(const std::string& path) -> void {
    open_.push_back(&(reading_[canonical_key(path)] = open_file{path}));
}

auto included_headers::report_cycle_uses(const open_file& file, const source_text& source,
                                         const ir_program& program, const token_list& tokens,
                                         std::vector<diagnostic>& diagnostics) const -> void {
    // Only an `#include` among the file's leading lines precedes all that the
    // file declares. After its first code line, its types are forward-declared
    // before the `#include` and its functions and objects may move ahead of
    // it, so whether a use compiles is left to the Cpp1 compiler.
    if (file.program == nullptr || file.line > file.code_begin) return;
    // Each namespace-scope type, function and object of the file by its name,
    // with the name of its namespace, empty at file scope.
    struct later final {
        std::string_view space;
        declaration_kind kind;
    };
    auto declared = std::multimap<std::string_view, later>{};
    for (const auto& value : file.program->symbols) {
        const auto* parent = find_symbol(*file.program, value.parent);
        if ((value.kind == declaration_kind::type || value.kind == declaration_kind::function ||
             value.kind == declaration_kind::object) &&
            !value.name.empty() &&
            (parent == nullptr || parent->kind == declaration_kind::namespace_node)) {
            declared.emplace(value.name, later{
                parent != nullptr ? parent->name : std::string_view{}, value.kind});
        }
    }
    if (declared.empty()) return;
    // A name the file declares itself, also on a Cpp1 line, is its own.
    auto own = std::set<std::string_view>{};
    for (const auto& value : program.symbols) own.insert(value.name);
    const auto cpp1 = read_cpp1_model(source);
    for (const auto& value : cpp1.declarations) own.insert(value.name);
    // The templates, where an unqualified call finds a later function by
    // argument-dependent lookup.
    auto templates = std::vector<source_span>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
        if (!value.template_parameters.empty() ||
            std::any_of(value.parameters.begin(), value.parameters.end(), [](const auto& at) {
                return at.name != "this" &&
                    (at.type.is_wildcard() || at.passing == passing_style::forward);
            })) {
            templates.push_back(value.span);
        }
    });
    std::sort(templates.begin(), templates.end(), [](const auto& left, const auto& right) {
        return before(left.begin, right.begin);
    });
    auto outermost = std::vector<source_span>{};
    for (const auto& span : templates) {
        if (outermost.empty() || before(outermost.back().end, span.begin)) {
            outermost.push_back(span);
        }
        else if (before(outermost.back().end, span.end)) {
            outermost.back().end = span.end;
        }
    }
    auto reported = std::set<std::string_view>{};
    for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
        const auto& token = tokens[index];
        if (token.kind != token_kind::identifier) continue;
        // A qualified name is one token: `a::n::T` names the `T` of namespace
        // `n`, and `::T` that at file scope.
        auto name = std::string_view{token.text};
        auto qualifier = std::optional<std::string_view>{};
        if (const auto at = name.rfind("::"); at != std::string_view::npos) {
            qualifier = name.substr(0, at);
            if (const auto outer = qualifier->rfind("::"); outer != std::string_view::npos) {
                qualifier->remove_prefix(outer + 2);
            }
            name.remove_prefix(at + 2);
        }
        else if (index > 0 && tokens[index - 1].text == "::") {
            qualifier = std::string_view{};
        }
        if (own.contains(name) || reported.contains(name) ||
            (index > 0 && tokens[index - 1].text == ".")) {
            continue;
        }
        const auto [first, last] = declared.equal_range(name);
        const auto found = std::find_if(first, last, [&](const auto& value) {
            return !qualifier || *qualifier == value.second.space;
        });
        if (found == last) continue;
        const auto kind = found->second.kind;
        if (kind == declaration_kind::function && !qualifier && index + 1 < tokens.size() &&
            tokens[index + 1].text == "(" && inside(outermost, token.span.begin)) {
            continue;
        }
        reported.insert(found->first);
        diagnostics.push_back({"include-cycle", diagnostic_severity::error, token.span,
            "'" + std::string{name} + "' is declared by " + file.path +
            ", which includes this header: " +
            (kind == declaration_kind::type ? "declare both types in one header"
                                            : "declare it before that #include") +
            " or break the cycle"});
    }
}

auto included_headers::include(const source_text& source, const ir_program& program,
                               const token_list& tokens, const translation_options& options,
                               std::vector<diagnostic>& diagnostics)
    -> std::vector<std::pair<std::uint32_t, std::size_t>> {
    auto result = std::vector<std::pair<std::uint32_t, std::size_t>>{};
    // The file of `source`, when it is being read.
    auto* const self = open_.empty() ? nullptr : open_.back();
    if (self != nullptr) {
        self->program = &program;
        self->code_begin = static_cast<std::uint32_t>(code_begin_index(source));
    }
    const auto& lines = source.lines();
    // The `#if` groups that enclose the line, and the lines of the headers
    // included in one.
    // A whole-file include guard is no `#if` group.
    auto groups = std::size_t{0};
    auto grouped = std::set<std::uint32_t>{};
    const auto guard = whole_file_guard(source);
    for (auto index = std::size_t{0}; index < lines.size(); ++index) {
        const auto& line = lines[index];
        const auto directive = guard && (index == guard->first || index == guard->second)
            ? std::string_view{} : directive_name(source, index);
        if (directive == "if" || directive == "ifdef" || directive == "ifndef") ++groups;
        if (directive == "endif" && groups > 0) --groups;
        if (line.category != source_category::preprocessor || continues_line(source, index)) {
            continue;
        }
        const auto [quoted, named_at] = include_directive(source, index);
        if (!is_h2_header(quoted)) continue;
        const auto name = quoted.substr(1, quoted.size() - 2);
        const auto number = static_cast<std::uint32_t>(index + 1);
        if (self != nullptr) self->line = number;
        if (groups > 0) grouped.insert(number);
        const auto at = source_position{static_cast<std::uint32_t>(named_at + 1),
            static_cast<std::uint32_t>(lines[named_at].text.find(quoted) + 1)};
        // An `#include` in an `#if` group, which a compiler may skip, as under
        // `#if __has_include("x.h2")`, reports nothing.
        const auto report = [&](std::string code, std::string message) {
            if (groups > 0) return;
            diagnostics.push_back({std::move(code), diagnostic_severity::error, {at, at},
                                   std::move(message)});
        };
        const auto report_errors_of = [&](const header& value) {
            if (groups > 0) return;
            nested_errors_[position_key(options.source_path, at)] = value.first_error;
            report("include-error", "the header " + quoted + " (" + value.path +
                   ") has errors, the first at " + value.first_error);
        };
        const auto paths = candidates(name, quoted.starts_with('"'), options.source_path,
                                      options.include_directories);
        auto found = std::optional<std::size_t>{};
        auto text = std::optional<std::string>{};
        auto path = std::string{};
        // A file found that cannot be read ends the search, as in a compiler.
        auto unreadable = std::string{};
        for (const auto& candidate : paths) {
            const auto key = canonical_key(candidate);
            if (const auto open = reading_.find(key); open != reading_.end()) {
                report_cycle_uses(open->second, source, program, tokens, diagnostics);
                path = candidate;
                break;
            }
            if (const auto known = by_path_.find(key); known != by_path_.end()) {
                found = known->second;
                break;
            }
            if ((text = read_text(options, candidate))) {
                path = candidate;
                break;
            }
            if (auto error = std::error_code{}; std::filesystem::is_regular_file(candidate, error)) {
                unreadable = candidate;
                break;
            }
        }
        if (found) {
            result.emplace_back(number, *found);
            if (headers_[*found].translation.has_errors()) report_errors_of(headers_[*found]);
            continue;
        }
        // A header being read includes nothing here, as its guard makes it.
        if (!text) {
            if (!path.empty()) continue;
            if (!unreadable.empty()) {
                report("include-error", "cannot read the header " + quoted + " (" + unreadable + ")");
                continue;
            }
            auto searched = std::string{};
            for (const auto& candidate : paths) {
                searched += (searched.empty() ? "" : ", ") + candidate;
            }
            report("include-not-found", "cannot find the header " + quoted +
                   (searched.empty() ? " (searched no include directory)"
                                     : " (searched " + searched + ")"));
            continue;
        }
        if (stack_.size() >= max_include_depth) {
            report("include-error", "the header " + quoted + " is nested in more than " +
                   std::to_string(max_include_depth) + " headers");
            continue;
        }
        const auto key = canonical_key(path);
        const auto header_index = headers_.size();
        auto& header = headers_.emplace_back();
        header.path = path;
        by_path_.emplace(key, header_index);
        open_.push_back(&(reading_[key] = open_file{path}));
        stack_.push_back(header_index);
        auto header_options = options;
        header_options.source_path = path;
        header_options.header_guard.clear();
        header_options.binding_shadow = nullptr;
        header.translation = translate_(*text, std::move(header_options), *this);
        header.names = read_named_return_names(header.translation.program.declarations);
        for (const auto& [space, name] : header.names.names) {
            named_returns_by_name_[name].emplace_back(header_index, space);
        }
        stack_.pop_back();
        open_.pop_back();
        reading_.erase(key);
        result.emplace_back(number, header_index);
        if (header.translation.has_errors()) {
            header.first_error = first_error(header.translation, path);
            report_errors_of(header);
        }
    }
    // A header included outside `#if` groups is declared there, where the
    // compiler is sure to read it, though included in one before.
    std::ranges::stable_partition(result, [&](const auto& value) {
        return !grouped.contains(value.first);
    });
    if (!stack_.empty()) headers_[stack_.back()].includes = result;
    return result;
}

auto included_headers::paths() const -> std::vector<std::string> {
    auto result = std::vector<std::string>{};
    for (const auto& header : headers_) result.push_back(header.path);
    return result;
}

auto included_headers::named_return_names_of(
    const std::vector<std::pair<std::uint32_t, std::size_t>>& direct) const
    -> included_named_return_names {
    auto result = included_named_return_names{};
    // Each header reached, and each of those without errors.
    auto added = std::vector<char>(headers_.size());
    auto counted = std::vector<bool>(headers_.size());
    const auto add = [&](const auto& self, std::size_t index) -> void {
        if (std::exchange(added[index], 1) != 0) return;
        for (const auto& inner : headers_[index].includes) self(self, inner.second);
        if (!headers_[index].translation.has_errors()) {
            result.headers.push_back(&headers_[index].names);
            counted[index] = true;
        }
    };
    for (const auto& value : direct) add(add, value.second);
    result.spaces_of = [this, counted = std::move(counted)](std::string_view name) {
        auto spaces = std::vector<std::string_view>{};
        if (const auto found = named_returns_by_name_.find(name);
            found != named_returns_by_name_.end()) {
            for (const auto& [index, space] : found->second) {
                if (index < counted.size() && counted[index]) spaces.push_back(space);
            }
        }
        return spaces;
    };
    return result;
}

auto add_included_declarations(ir_program& program, const included_headers& headers,
                               const std::vector<std::pair<std::uint32_t, std::size_t>>& direct)
    -> void {
    auto added = std::set<std::size_t>{};
    const auto add = [&](const auto& self, std::size_t index, std::uint32_t line) -> void {
        if (!added.insert(index).second) return;
        const auto& header = headers.at(index);
        for (const auto& inner : header.includes) self(self, inner.second, line);
        if (header.translation.has_errors()) return;
        const auto& from = header.translation.program;
        const auto offset = static_cast<symbol_id>(program.symbols.size());
        const auto at = source_position{line, 1};
        const auto path = static_cast<std::uint32_t>(program.header_paths.size());
        program.header_paths.push_back(header.path);
        const auto renumbered = [&](symbol_id id) {
            return id == invalid_symbol ? id : id + offset;
        };
        for (auto value : from.symbols) {
            value.id = renumbered(value.id);
            value.parent = renumbered(value.parent);
            value.header_span = std::exchange(value.span, {at, at});
            value.header = path;
            value.included = true;
            program.symbols.push_back(std::move(value));
        }
        const auto copy = [&](const auto& recurse, ir_declaration& value) -> void {
            value.symbol = renumbered(value.symbol);
            for (auto& id : value.sum_cases) id = renumbered(id);
            for (auto& member : value.generated_members) {
                for (auto& id : member.symbols) id = renumbered(id);
            }
            value.span = {at, at};
            value.function_statements.reset();
            for (auto& member : value.members) recurse(recurse, member);
        };
        for (const auto& declaration : from.declarations) {
            if (is_function_expression_name(declaration.name)) continue;
            copy(copy, program.included.emplace_back(declaration));
        }
    };
    for (const auto& [line, index] : direct) add(add, index, line);
}

auto add_included_cpp1_declarations(cpp1_model& cpp1, const included_headers& headers,
                                    const std::vector<std::pair<std::uint32_t, std::size_t>>& direct)
    -> void {
    auto added = std::set<std::size_t>{};
    const auto add = [&](const auto& self, std::size_t index, std::uint32_t line) -> void {
        if (!added.insert(index).second) return;
        const auto& header = headers.at(index);
        for (const auto& inner : header.includes) self(self, inner.second, line);
        if (header.translation.has_errors()) return;
        // The declarations at namespace scope.
        for (const auto& from : header.translation.program.cpp1.declarations) {
            if (!from.at_namespace_scope) continue;
            auto& value = cpp1.declarations.emplace_back(from);
            value.line = line;
            value.included = true;
        }
    };
    for (const auto& [line, index] : direct) add(add, index, line);
}

}
