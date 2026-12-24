#include <cppfrontier/include_policy.hpp>
#include <cppfrontier/pipeline.hpp>
#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <charconv>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include "ir_walk.hpp"
#include "layout.hpp"
#include "piece_graph.hpp"
#include "lowering.hpp"
#include "lowering_detail.hpp"
#include "autodiff_metafunction.hpp"
#include "cpp1_text.hpp"
#include "declaration_bindings.hpp"
#include "declaration_checks.hpp"
#include "declaration_order.hpp"
#include "generated_members.hpp"
#include "mentions.hpp"
#include "operator_calls.hpp"
#include "parser_context.hpp"
#include "source_nodes.hpp"

namespace cppfrontier {

namespace {

// Each piece of a declaration emitted where the copied source lines do not
// put it in the regions that enclose the declaration is emitted in them,
// entered and left by copies of their directives.
class region_writer final {
public:
    region_writer(lowering_detail::output_builder& output, const source_text& source,
                  const directive_regions& regions, std::size_t top_index)
        : output_{output}, source_{source}, regions_{regions}, chains_{regions, top_index},
          base_{&chains_.ambient()} {}
    region_writer(const region_writer&) = delete;
    auto operator=(const region_writer&) -> region_writer& = delete;

    [[nodiscard]] auto chain_at(std::uint32_t line) const -> const std::vector<std::size_t>& {
        return chains_.chain_at(line);
    }
    [[nodiscard]] auto tail_index() const -> std::size_t {
        return chains_.tail_index(source_.lines().size());
    }
    // Leaves the regions entered beyond the first `keep`.
    auto leave(std::size_t keep = 0) -> void {
        for (; entered_.size() > keep; entered_.pop_back()) {
            const auto closing = regions_.regions[entered_.back()].closing;
            if (closing != 0) copy_directive(closing);
            else output_.add_raw("#endif\n");
        }
    }
    // Enters the regions that enclose source line `line` beyond the base, after
    // leaving the others entered. A later branch of an entered group, or a
    // later point in an entered push region, is entered by the directives
    // between.
    auto enter(std::uint32_t line) -> void {
        const auto& chain = chain_at(line);
        auto depth = std::size_t{0};
        while (depth < base_->size() && depth < chain.size() && chain[depth] == (*base_)[depth]) {
            ++depth;
        }
        auto keep = std::size_t{0};
        while (keep < entered_.size() && depth + keep < chain.size() &&
               chain[depth + keep] == entered_[keep]) {
            ++keep;
        }
        if (keep < entered_.size() && depth + keep < chain.size()) {
            leave(keep + 1);
            // The directive lines that enter the region needed after those
            // that enter the one entered, when it continues that one.
            auto lines = std::vector<std::uint32_t>{};
            auto at = chain[depth + keep];
            for (; at != directive_region::none && at != entered_[keep];
                 at = regions_.regions[at].previous) {
                lines.push_back(regions_.regions[at].line);
            }
            if (at != directive_region::none && !lines.empty()) {
                for (auto line = lines.rbegin(); line != lines.rend(); ++line) {
                    copy_directive(*line);
                }
                entered_[keep] = chain[depth + keep];
                ++keep;
            }
        }
        leave(keep);
        for (auto index = depth + keep; index < chain.size(); ++index) {
            for (const auto opening : regions_.opening(chain[index])) copy_directive(opening);
            entered_.push_back(chain[index]);
        }
    }
    // Leaves the regions of the base that do not enclose source line `line`,
    // by copies of their closing directives, until `resume`.
    auto suspend(std::uint32_t line) -> void {
        const auto& chain = chain_at(line);
        const auto shared = static_cast<std::size_t>(
            std::ranges::mismatch(*base_, chain).in1 - base_->begin());
        if (shared == base_->size()) return;
        leave();
        for (auto index = base_->size(); index > shared; --index) {
            const auto closing = regions_.regions[(*base_)[index - 1]].closing;
            if (closing != 0) copy_directive(closing);
            else output_.add_raw("#endif\n");
        }
        if (suspended_ == nullptr) {
            suspended_ = base_;
            kept_.assign(base_->begin(), base_->begin() + static_cast<std::ptrdiff_t>(shared));
            base_ = &kept_;
        }
        else {
            kept_.resize(shared);
        }
    }
    auto resume() -> void {
        if (suspended_ == nullptr) return;
        leave();
        for (auto index = kept_.size(); index < suspended_->size(); ++index) {
            for (const auto opening : regions_.opening((*suspended_)[index])) {
                copy_directive(opening);
            }
        }
        base_ = std::exchange(suspended_, nullptr);
    }
    // Makes the regions that enclose source line `line` the base, as the
    // source lines copied from there put the output in them.
    auto rebase(std::uint32_t line) -> void { base_ = &chain_at(line); }

private:
    // A copy of a directive begins at its `#`, without the comment before it.
    auto copy_directive(std::uint32_t line) -> void {
        auto index = std::size_t{line} - 1;
        output_.add_line(line, std::string{directive_text(source_, index)});
        while (continues_line(source_, ++index)) {
            output_.add_verbatim_line(static_cast<std::uint32_t>(index + 1),
                                      source_.lines()[index].text);
        }
    }

    lowering_detail::output_builder& output_;
    const source_text& source_;
    const directive_regions& regions_;
    region_chains chains_;
    // The regions the output is in: the base by the source lines copied, and
    // `entered_` by copies of directives.
    const std::vector<std::size_t>* base_;
    std::vector<std::size_t> entered_;
    // The regions of the base while a declaration moved out of some of them is
    // emitted, and the ones the base keeps then.
    const std::vector<std::size_t>* suspended_ = nullptr;
    std::vector<std::size_t> kept_;
};

// Replaces each identifier in `text` that names a function expression with
// its lambda, whose own function expressions are substituted in turn; `render`
// is called after the text around the name has been rendered. Literals and
// comments are copied unchanged, and each lambda is scanned once. The text
// follows the name with the line breaks the function expression spans, or
// pads them with blank lines after the line it ends, which the lambda's own
// lines, including its `#line` directives, replace. A line after a lambda, and
// the text after it on its line, that does not have the line it had in `text`
// begins with a `#line`, as does text after a `line_back_prefix` mark, and
// text other than closing brackets and semicolons after a `line_ahead_prefix`
// mark on its line. A copy after a `line_copy_prefix` mark begins a `#line` to
// the line it names, and the text after the `line_resume_mark` that ends it
// has the line the text had before the copy, whose own lines it does not
// count. After a `macro_lambda_mark`, which begins a macro argument that holds a lambda, nothing begins a `#line` up to the next
// `line_back_prefix` mark, which follows the macro call and begins one where
// the lines differ, and the lambdas have no `#line`.
// `text` begins on source line `line`, or 0 if unknown.
auto substitute_function_expressions(const line_text& text,
    const std::function<std::optional<rendered_lambda>(const std::string&)>& render,
    std::uint32_t line = 0) -> line_text {
    auto result = line_text{};
    auto padding = std::size_t{0};
    // The line that the compiler counts at the end of `result`, and the one it
    // counts there in `text`, once a line is known.
    auto known = line != 0;
    auto actual = line;
    auto expected = line;
    // Whether the text is in a macro argument that holds a lambda.
    auto in_macro = false;
    // The line the text has without the copy, after a `line_copy_prefix`
    // mark, to which the text after the `line_resume_mark` returns.
    auto resumed = std::uint32_t{0};
    const auto newlines = [](std::string_view value) {
        return static_cast<std::uint32_t>(std::count(value.begin(), value.end(), '\n'));
    };
    // Where the runs of `text` that are copied go, for its marks.
    auto runs = std::vector<line_text::copied_run>{};
    for (std::size_t index = 0; index < text.pieces().size(); ++index) {
        const auto& piece = text.pieces()[index];
        auto position = std::size_t{0};
        if (piece.line != 0) {
            result.begin_line(piece.line, piece.end);
            known = true;
            actual = expected = piece.line;
            in_macro = false;
            // The newline that ends the `#line` directive ends the padded line.
            for (; padding > 0 && position < piece.text.size() && piece.text[position] == '\n';
                 --padding) {
                ++position;
            }
            padding = 0;
        }
        const auto& source = piece.text;
        const auto resynchronize = [&] {
            if (known && !in_macro && actual != expected && position < source.size()) {
                result.begin_line(expected);
                actual = expected;
            }
        };
        while (position < source.size()) {
            if (source[position] == '\n' && padding > 0) {
                result += "\n";
                ++actual;
                ++expected;
                ++position;
                for (; padding > 0 && position < source.size() && source[position] == '\n';
                     --padding) {
                    ++position;
                    ++expected;
                }
                padding = 0;
                resynchronize();
                continue;
            }
            auto end = std::max(detail::lexeme_at(source, position).end, position);
            if (end == position && (std::isalpha(static_cast<unsigned char>(source[position])) ||
                                    source[position] == '_')) {
                end = position + 1;
                while (end < source.size() && detail::is_identifier_continue(source[end])) ++end;
                const auto name = std::string_view{source}.substr(position, end - position);
                if (name == macro_lambda_mark) {
                    position = end;
                    if (position < source.size() && source[position] == ' ') ++position;
                    in_macro = true;
                    continue;
                }
                const auto copy = name.starts_with(line_copy_prefix);
                if (copy || name == line_resume_mark) {
                    // The spaces that separate the mark.
                    position = end;
                    if (result.tail().ends_with(' ')) result.tail().pop_back();
                    if (position < source.size() && source[position] == ' ') ++position;
                    if (!known) continue;
                    if (copy) {
                        auto copied = std::uint32_t{0};
                        std::from_chars(name.data() + line_copy_prefix.size(),
                                        name.data() + name.size(), copied);
                        resumed = expected;
                        expected = copied;
                    }
                    else {
                        expected = resumed;
                    }
                    // The copy begins a line, as does text after it on its line
                    // other than closing brackets, semicolons and another copy.
                    const auto line_end = std::min(source.find('\n', position), source.size());
                    const auto next =
                        std::min(source.find_first_not_of(" \t)]};", position), line_end);
                    const auto text_follows = next < line_end &&
                        !std::string_view{source}.substr(next).starts_with(line_copy_prefix);
                    if (actual != expected && position < line_end && (copy || text_follows)) {
                        const auto blank = result.tail().find_last_not_of(" \t");
                        result.tail().erase(blank == std::string::npos ? 0 : blank + 1);
                        position = std::min(source.find_first_not_of(" \t", position), source.size());
                        result += "\n";
                        result.begin_line(expected);
                        actual = expected;
                    }
                    continue;
                }
                const auto back = name.starts_with(line_back_prefix);
                if (back || name.starts_with(line_ahead_prefix)) {
                    // The mark and the space that separates it.
                    auto lines = std::uint32_t{0};
                    std::from_chars(name.data() + (back ? line_back_prefix : line_ahead_prefix).size(),
                                    name.data() + name.size(), lines);
                    position = end;
                    if (result.tail().ends_with(' ')) result.tail().pop_back();
                    else if (position < source.size() && source[position] == ' ') ++position;
                    if (back) {
                        // One that goes back no lines begins a line only where
                        // the lines differ.
                        if (known && lines < expected && (lines > 0 || actual != expected)) {
                            expected -= lines;
                            result += "\n";
                            result.begin_line(expected);
                            actual = expected;
                        }
                        else if (lines == 0 && position < source.size() && source[position] == ' ') {
                            ++position;
                        }
                        in_macro = false;
                    }
                    else if (known) {
                        expected += lines;
                        // Text after the mark on its line, other than closing
                        // brackets and semicolons, begins a line.
                        const auto line_end = std::min(source.find('\n', position), source.size());
                        if (!in_macro && actual != expected &&
                            source.find_first_not_of(" \t)]};", position) < line_end) {
                            position = source.find_first_not_of(" \t", position);
                            result += "\n";
                            result.begin_line(expected);
                            actual = expected;
                        }
                    }
                    continue;
                }
                if (const auto found = render(source.substr(position, end - position))) {
                    // `x[[]...]` would begin an attribute.
                    const auto& tail = result.tail();
                    const auto previous = tail.find_last_not_of(" \t\n");
                    const auto subscript = previous != std::string::npos && tail[previous] == '[';
                    auto lambda = substitute_function_expressions(found->text, render,
                                                                  known ? actual : 0);
                    if (in_macro) lambda = lambda.joined();
                    for (const auto& lambda_piece : lambda.pieces()) {
                        if (lambda_piece.line != 0) actual = lambda_piece.line;
                        actual += newlines(lambda_piece.text);
                    }
                    if (subscript) result += "(";
                    result.append(std::move(lambda));
                    if (subscript) result += ")";
                    position = end;
                    auto covered = found->lines;
                    for (; covered > 0 && position < source.size() && source[position] == '\n';
                         --covered) {
                        ++position;
                        ++expected;
                    }
                    padding += covered;
                    // The text after the lambda on its line keeps its line.
                    const auto line_end = source.find('\n', position);
                    if (known && !in_macro && actual != expected &&
                        source.find_first_not_of(" \t", position) < line_end) {
                        result += "\n";
                        result.begin_line(expected);
                        actual = expected;
                    }
                    continue;
                }
            }
            if (end == position) ++end;
            const auto copied = std::string_view{source}.substr(position, end - position);
            const auto to = result.end_position();
            if (!runs.empty() && runs.back().from.piece == index &&
                runs.back().from.offset + runs.back().size == position &&
                runs.back().to.piece == to.piece &&
                runs.back().to.offset + runs.back().size == to.offset) {
                runs.back().size += copied.size();
            }
            else runs.push_back({{index, position}, copied.size(), to});
            result += copied;
            actual += newlines(copied);
            expected += newlines(copied);
            position = end;
            if (copied == "\n") resynchronize();
        }
    }
    result.add_marks(text, runs);
    return result;
}

// The leading lines of a module unit: an optional global module fragment
// (`module;` and preprocessor lines), the module declaration, and the imports
// that follow it. Generated includes go in the global module fragment, and
// generated declarations after the prologue.
struct module_prologue final {
    // The first line after `module;`, or the module declaration without one.
    std::size_t fragment_begin = 0;
    std::size_t end = 0;
};

// The header that an include line names when the line begins with its `#`,
// so that moving or dropping the line moves or drops no comment, else empty.
auto whole_include_header(std::string_view text) -> std::string {
    const auto begin = std::min(text.find_first_not_of(" \t"), text.size());
    return text.substr(begin).starts_with('#') ? include_header(text) : std::string{};
}

auto find_module_prologue(const source_text& source) -> std::optional<module_prologue> {
    const auto& lines = source.lines();
    const auto text_at = [&](std::size_t index) {
        auto view = std::string_view{lines[index].text};
        while (!view.empty() && (view.front() == ' ' || view.front() == '\t')) view.remove_prefix(1);
        return view;
    };
    const auto skippable = [&](std::size_t index) {
        return lines[index].category == source_category::empty ||
            lines[index].category == source_category::comment;
    };
    const auto is_declaration = [&](std::size_t index) {
        const auto view = text_at(index);
        return lines[index].category == source_category::cpp1 && view != "module;" &&
            (view.starts_with("module ") || view.starts_with("export module "));
    };
    auto index = std::size_t{0};
    while (index < lines.size() && skippable(index)) ++index;
    if (index == lines.size()) return std::nullopt;
    auto result = module_prologue{};
    if (lines[index].category == source_category::cpp1 && text_at(index) == "module;") {
        result.fragment_begin = ++index;
        while (index < lines.size() &&
               (skippable(index) || lines[index].category == source_category::preprocessor)) {
            ++index;
        }
        if (index == lines.size() || !is_declaration(index)) return std::nullopt;
    }
    else if (is_declaration(index)) {
        result.fragment_begin = index;
    }
    else {
        return std::nullopt;
    }
    result.end = ++index;
    while (index < lines.size() &&
           (skippable(index) || lines[index].category == source_category::import ||
            (lines[index].category == source_category::cpp1 &&
             text_at(index).starts_with("export import ")))) {
        if (!skippable(index)) result.end = index + 1;
        ++index;
    }
    return result;
}

auto emit_program(const ir_program& input, const cpp1_model& cpp1, const scope_model& scopes,
                  const name_table& names, const source_text& source, const token_list& tokens,
                  const translation_options& options, const initialization_plan& plan)
    -> emit_result;

}

auto emit_cpp1(const ir_program& input, const source_text& source,
               const token_list& tokens, const translation_options& options,
               const initialization_plan& plan) -> emit_result {
    const auto scopes = scope_model{input};
    return emit_program(input, read_cpp1_model(source), scopes,
                        name_table{input, scopes, tokens, &source}, source, tokens, options, plan);
}

namespace {

// The `std::hash` specialization of each `@hashable` type that Cpp1 can name
// at namespace scope, one not nested in a template, which calls its `hash()`
// through `cpp2::member_hash`; a template's is a partial specialization.
auto hash_specializations(const ir_detail::emitted_declarations& declarations)
    -> std::unordered_map<const ir_declaration*, std::string> {
    auto result = std::unordered_map<const ir_declaration*, std::string>{};
    const auto collect = [&](const auto& self, const ir_declaration& declaration,
                             const std::string& qualifier) -> void {
        if (is_namespace(declaration)) {
            const auto inner = declaration.name == "_" ? qualifier
                                                       : qualifier + render_name(declaration.name) + "::";
            for (const auto& member : declaration.members) self(self, member, inner);
            return;
        }
        if (!is_type(declaration)) return;
        auto head = std::string{};
        auto name = qualifier + render_name(declaration.name);
        if (!declaration.template_parameters.empty()) {
            auto arguments = std::string{};
            for (std::size_t index = 0; index < declaration.template_parameters.size(); ++index) {
                const auto& parameter = declaration.template_parameters[index];
                const auto separator = index == 0 ? "" : ", ";
                const auto pack = parameter.is_variadic ? "..." : "";
                const auto parameter_name = parameter.name.empty() || parameter.name == "_"
                    ? "P" + std::to_string(index + 1) : render_name(parameter.name);
                head += separator + std::string{parameter.is_type_parameter() ? "typename" : "auto"} +
                    pack + " " + parameter_name;
                arguments += separator + parameter_name + pack;
            }
            name += "<" + arguments + ">";
        }
        if (has_metafunction(declaration, "hashable")) {
            result.emplace(&declaration, "template<" + head + "> struct std::hash<" + name +
                                             "> : cpp2::member_hash<" + name + "> {};");
        }
        if (!declaration.template_parameters.empty()) return;
        for (const auto& member : declaration.members) self(self, member, name + "::");
    };
    for (const auto& declaration : declarations) collect(collect, declaration, "::");
    return result;
}

// Writes the output after the generated includes, in order: the source's
// preamble, the type declarations and what is emitted with them, the pieces
// of the graph, the trailing Cpp1 text, and the lines after the definitions.
class program_writer final {
public:
    // `top_index` is the index of the first line after the leading lines.
    program_writer(lowering_detail::output_builder& output, const source_text& source,
                   const ir_program& program, const directive_regions& regions,
                   const program_layout& layout, std::size_t top_index)
        : output_{output}, source_{source}, declarations_{program}, regions_{regions}, layout_{layout},
          output_regions_{output, source, regions, top_index}, top_index_{top_index},
          tail_index_{output_regions_.tail_index()}, hashes_{hash_specializations(declarations_)} {}
    program_writer(const program_writer&) = delete;
    auto operator=(const program_writer&) -> program_writer& = delete;

    // Copies the preprocessor and import lines of the source from
    // `leading_end` to `code_begin`, and those of the module prologue.
    auto write_preamble(std::size_t leading_end, std::size_t code_begin,
                        const std::optional<module_prologue>& prologue) -> void {
        for (auto index = leading_end; index < code_begin; ++index) {
            const auto& line = source_.lines()[index];
            if (line.category != source_category::preprocessor &&
                line.category != source_category::import) {
                continue;
            }
            if (continues_line(source_, index)) {
                output_.add_verbatim_line(line_number_at(index),
                                          lowering_detail::cpp1_include_line(source_, index, line.text));
                continue;
            }
            // From its `#`, as the comment lines before it are not copied.
            const auto text = std::string_view{line.text}.substr(line.code_offset);
            const auto header = whole_include_header(text);
            if (!header.empty() && output_.has_include(header)) continue;
            write_line(line_number_at(index), lowering_detail::cpp1_include_line(source_, index, text));
        }
        if (!prologue) return;
        for (auto index = prologue->fragment_begin; index < prologue->end; ++index) {
            const auto& line = source_.lines()[index];
            if (line.category == source_category::empty ||
                line.category == source_category::comment) {
                continue;
            }
            if (continues_line(source_, index)) {
                output_.add_verbatim_line(line_number_at(index), line.text);
                continue;
            }
            const auto header = whole_include_header(line.text);
            if (!header.empty() && output_.has_include(header)) continue;
            write_line(line_number_at(index), lowering_detail::tagged_text(
                line.text, cpp1_line_node(line_number_at(index), line.text.size()),
                piece_role::cpp1));
        }
    }

    // Writes the early using-directives, the type declarations in their
    // stages, and the early definitions and concepts between them, and then
    // the `std::hash` specializations of the types declared.
    auto write_type_declarations(const early_definitions& early, const declaration_forms& forms)
        -> void {
        if (!layout_.early_directives.empty()) write_early_directives();
        for (const auto& declaration : declarations_) {
            write_in_regions(declaration, forms.type_declarations(declaration, type_stage::early));
        }
        for (const auto* value : early.definitions()) {
            write_early(*value, forms.early_definition(*value->declaration),
                        value->declaration->span.end.line);
        }
        for (const auto& declaration : declarations_) {
            write_in_regions(declaration, forms.type_declarations(declaration, type_stage::defaults));
        }
        for (const auto* value : early.concepts()) {
            write_early(*value, forms.early_definition(*value->declaration),
                        value->declaration->span.begin.line);
        }
        for (const auto& declaration : declarations_) {
            write_in_regions(declaration, forms.type_declarations(declaration, type_stage::late));
        }
        for (const auto& declaration : declarations_) {
            const auto add = [&](const auto& self, const ir_declaration& value) -> void {
                if (is_namespace(value)) {
                    for (const auto& member : value.members) self(self, member);
                    return;
                }
                const auto found = hashes_.find(&value);
                if (found == hashes_.end() || early.is_declared_at_definition(value)) return;
                output_regions_.enter(declaration.span.begin.line);
                write_line(value.span.begin.line,
                           lowering_detail::tagged_text(std::move(found->second), generated_node(value)));
                hashes_.erase(found);
            };
            add(add, declaration);
        }
        output_regions_.leave();
    }

    // Writes the pieces of `graph` in its order.
    // Adds to `errors` those of the macros that change definitions.
    auto write_pieces(piece_graph& graph, changed_macros& macros, std::vector<diagnostic>& errors)
        -> void {
        // The first source line not yet copied, and the copies of Cpp1
        // using-directives before it emitted since.
        auto cursor_line = line_number_at(top_index_);
        auto based = false;
        auto copied_directives = std::set<std::uint32_t>{};
        for (const auto node : graph.order().nodes) {
            const auto& value = graph.piece(node);
            if (value.is_operator_set()) continue;
            const auto& place = graph.placed_at(node);
            if (place.rank != 0 && !in_definitions_) begin_definitions();
            if (value.is_run()) {
                close_namespaces(0);
                output_regions_.resume();
                for (auto index = value.first_index; index < value.end_index; ++index) {
                    copy_source_line(index);
                }
                cursor_line = line_number_at(value.end_index);
                output_regions_.rebase(cursor_line);
                based = true;
                copied_directives.clear();
                continue;
            }
            copied_through_ = 0;
            auto text = graph.take_text(node);
            if (in_definitions_) {
                if (value.declaration != nullptr) {
                    if (auto error = macros.check(*value.declaration)) errors.push_back(std::move(*error));
                }
                open_namespaces(value);
                output_.add_raw("\n");
                output_regions_.enter(value.line);
                write_line(value.line, std::move(text), value.end_line);
                write_hash_specializations(value);
                continue;
            }
            if (!based) {
                output_regions_.leave();
                output_regions_.rebase(place.line);
                based = true;
            }
            // A copy of a Cpp1 using-directive not yet copied before it, in a
            // namespace that encloses it, precedes it.
            if (value.line > cursor_line) {
                for (const auto& directive : layout_.cpp1_directive_lines) {
                    if (directive.line < cursor_line || directive.line >= value.line ||
                        regions_.excludes(directive.line, value.line) ||
                        directive.scope.size() > value.path.size() ||
                        !std::equal(directive.scope.begin(), directive.scope.end(),
                                    value.path.begin(),
                                    [](const std::string& name, const ir_declaration* space) {
                                        return name == space->name;
                                    }) ||
                        !copied_directives.insert(directive.line).second) {
                        continue;
                    }
                    close_namespaces(0);
                    output_regions_.suspend(directive.line);
                    output_regions_.enter(directive.line);
                    write_line(directive.line, line_text{directive.text});
                }
            }
            const auto pulled = place < graph.key_of(node);
            if (value.path.empty()) {
                close_namespaces(0);
                output_regions_.suspend(value.line);
                output_regions_.enter(value.line);
                write_line(value.line, std::move(text), value.end_line);
                write_hash_specializations(value);
                continue;
            }
            open_namespaces(value);
            block_ += "\n";
            // A piece on an earlier line than one before it begins a chunk of its own.
            if (pulled || value.enclosing != nullptr) block_.begin_line(value.line, value.end_line);
            else if (value.line < last_line_) {
                block_.begin_line(value.line, std::max(value.line, value.end_line));
            }
            else block_.begin_line(value.line);
            const auto first = block_.pieces().size() - 1;
            block_.append(std::move(text));
            for (auto piece = first; piece < block_.pieces().size(); ++piece) {
                last_line_ = std::max(last_line_, block_.pieces()[piece].line);
            }
            write_hash_specializations(value);
        }
        if (!in_definitions_) begin_definitions();
        close_namespaces(0);
    }

    // Writes the trailing Cpp1 text of the declarations, and copies the
    // lines after the definitions.
    auto write_tail() -> void {
        for (const auto& declaration : declarations_) {
            auto chunks = std::vector<line_chunk>{};
            trailing_cpp1(declaration, chunks);
            for (auto& chunk : chunks) {
                if (chunk.text.empty()) continue;
                output_.add_raw("\n");
                output_regions_.enter(chunk.line);
                write_line(chunk.line, std::move(chunk.text), chunk.end_line);
            }
        }
        output_regions_.leave();
        copied_through_ = 0;
        for (auto index = tail_index_; index < source_.lines().size(); ++index) copy_source_line(index);
    }

private:
    auto write_line(std::uint32_t line_number, line_text text, std::uint32_t end_line = 0) -> void {
        output_.add_line(line_number, std::move(text), end_line);
    }

    // Writes, at namespace scope after the piece `value`, the `std::hash`
    // specializations not written yet of the types it defines: its type and
    // the types nested in it but those defined in a piece of their own.
    auto write_hash_specializations(const piece_graph::output_piece& value) -> void {
        if (value.declaration == nullptr || !is_type(*value.declaration)) return;
        auto text = line_text{};
        const auto add = [&](const auto& self, const ir_declaration& type) -> void {
            if (const auto found = hashes_.find(&type); found != hashes_.end()) {
                text.append(lowering_detail::tagged_text(found->second, generated_node(type)));
                text += "\n";
                hashes_.erase(found);
            }
            for (const auto& member : type.members) {
                if (is_type(member) && !layout_.placement.nested_types_defined_late.contains(&member)) {
                    self(self, member);
                }
            }
        };
        add(add, *value.declaration);
        if (text.empty()) return;
        close_namespaces(0);
        if (in_definitions_) output_.add_raw("\n");
        else output_regions_.suspend(value.line);
        output_regions_.enter(value.line);
        write_line(value.line, std::move(text));
    }

    // Writes the using-directives emitted first, after the namespaces they may name.
    auto write_early_directives() -> void {
        const auto declare = [&](const auto& self, const ir_declaration& declaration) -> std::string {
            auto scope = lowering_detail::tag_scope{declaration_node(declaration)};
            auto inner = std::string{};
            for (const auto& member : declaration.members) {
                if (is_namespace(member)) inner += self(self, member);
            }
            if (inner.empty() && !layout_.directive_namespaces.contains(declaration.name)) return {};
            return scope.close(namespace_head(declaration.name) + " { " + inner + "}") + " ";
        };
        auto namespaces = std::string{};
        for (const auto& declaration : declarations_) {
            if (is_namespace(declaration)) namespaces += declare(declare, declaration);
        }
        if (!namespaces.empty()) {
            const auto first = std::ranges::find_if(declarations_, [](const auto& value) { return is_namespace(value); });
            write_line((*first).span.begin.line, line_text{namespaces});
        }
        const auto write_directives = [&](const auto& self, const ir_declaration& declaration,
                                          std::vector<const ir_declaration*>& path) -> void {
            if (layout_.early_directives.contains(&declaration)) {
                auto result = line_text{};
                result.begin_line(declaration.span.begin.line, declaration.span.end.line);
                for (const auto* space : path) {
                    result.append(lowering_detail::tagged_text(namespace_head(space->name) + " {",
                                                               declaration_node(*space)));
                    result += " ";
                }
                const auto target = layout_.early_directive_targets.find(&declaration);
                result.append(lowering_detail::tagged_text(
                    render_using(target != layout_.early_directive_targets.end()
                        ? std::string_view{target->second} : std::string_view{declaration.using_name}),
                    declaration_node(declaration)));
                for (auto level = path.size(); level-- > 0;) {
                    result += " ";
                    result.append(lowering_detail::tagged_text("}", declaration_node(*path[level])));
                }
                result += "\n";
                output_regions_.enter(declaration.span.begin.line);
                output_.add_raw(std::move(result));
            }
            if (!is_namespace(declaration)) return;
            path.push_back(&declaration);
            for (const auto& member : declaration.members) self(self, member, path);
            path.pop_back();
        };
        auto path = std::vector<const ir_declaration*>{};
        for (const auto& declaration : declarations_) {
            write_directives(write_directives, declaration, path);
        }
    }

    // Writes a top-level declaration's piece in its regions.
    auto write_in_regions(const ir_declaration& declaration, line_text text) -> void {
        if (text.empty()) return;
        output_regions_.enter(declaration.span.begin.line);
        output_.add_raw(std::move(text));
    }

    // Writes `text`, which defines `value` early, in its namespaces, from its line to `end_line`.
    auto write_early(const early_definitions::namespace_member& value, line_text text,
                     std::uint32_t end_line) -> void {
        const auto line = value.declaration->span.begin.line;
        auto result = line_text{};
        result.begin_line(line, end_line);
        const auto& path = value.path;
        for (const auto* space : path) {
            result.append(lowering_detail::tagged_text(namespace_head(space->name) + " {",
                                                       declaration_node(*space)));
            result += " ";
        }
        result.append(std::move(text));
        for (auto level = path.size(); level-- > 0;) {
            result += " ";
            result.append(lowering_detail::tagged_text("}", declaration_node(*path[level])));
        }
        result += "\n";
        output_regions_.enter(line);
        output_.add_raw(std::move(result));
    }

    // Copies the source line at `index` unless it is Cpp2.
    auto copy_source_line(std::size_t index) -> void {
        const auto& line = source_.lines()[index];
        const auto line_number = line_number_at(index);
        if (line.category == source_category::cpp2) return;
        output_regions_.leave();
        if (line.category == source_category::raw_string) {
            output_.add_verbatim_line(line_number, line.text);
            copied_through_ = line_number;
            return;
        }
        if (continues_line(source_, index)) {
            output_.add_verbatim_line(line_number,
                                      lowering_detail::cpp1_include_line(source_, index, line.text));
            copied_through_ = line_number;
            return;
        }
        if (line.category == source_category::preprocessor ||
            line.category == source_category::import) {
            const auto header = whole_include_header(line.text);
            if (!header.empty() && output_.has_include(header)) {
                copied_through_ = 0;
                return;
            }
        }
        const auto text = line.category == source_category::preprocessor
            ? lowering_detail::cpp1_include_line(source_, index, line.text) : line.text;
        if (copied_through_ != 0 && copied_through_ + 1 == line_number) {
            output_.add_verbatim_line(line_number, text);
        }
        else {
            output_.add_raw("\n");
            write_line(line_number, lowering_detail::tagged_text(
                text, cpp1_line_node(line_number, text.size()), piece_role::cpp1));
        }
        // A `#line` in a group the preprocessor skips is a line of it, so the
        // line after the group's end begins with a `#line`.
        const auto directive = line.category == source_category::preprocessor
            ? directive_name(source_, index) : std::string_view{};
        copied_through_ = directive == "else" || directive.starts_with("elif") ||
                directive == "endif" ? 0 : line_number;
    }

    auto close_namespaces(std::size_t keep) -> void {
        for (; open_.size() > keep; open_.pop_back()) {
            if (in_definitions_) {
                output_.add_raw("\n");
                output_regions_.enter(open_.back()->span.end.line);
                write_line(open_.back()->span.end.line,
                           lowering_detail::tagged_text("}", declaration_node(*open_.back())));
            }
            else {
                block_ += "\n";
                block_.append(lowering_detail::tagged_text("}", declaration_node(*open_.back())));
            }
        }
        if (open_.empty() && !block_.empty()) {
            write_line(block_line_, std::exchange(block_, line_text{}), block_end_);
        }
    }
    auto open_namespaces(const piece_graph::output_piece& value) -> void {
        const auto& path = value.path;
        const auto* chain = &output_regions_.chain_at(value.line);
        auto shared = std::size_t{0};
        if (chain == open_chain_) {
            while (shared < open_.size() && shared < path.size() &&
                   open_[shared]->name == path[shared]->name) {
                ++shared;
            }
        }
        close_namespaces(shared);
        if (open_.empty()) open_chain_ = chain;
        for (auto level = shared; level < path.size(); ++level) {
            const auto& space = *path[level];
            const auto head = lowering_detail::tagged_text(namespace_head(space.name) + " {",
                                                           declaration_node(space));
            if (in_definitions_) {
                output_.add_raw("\n");
                output_regions_.enter(space.span.begin.line);
                write_line(space.span.begin.line, head);
            }
            else if (open_.empty()) {
                output_regions_.suspend(value.line);
                output_regions_.enter(value.line);
                block_ = line_text{head};
                block_line_ = space.span.begin.line;
                block_end_ = space.span.end.line;
                last_line_ = block_line_;
            }
            else {
                block_ += "\n";
                if (space.span.begin.line > last_line_) {
                    block_.begin_line(space.span.begin.line);
                    last_line_ = space.span.begin.line;
                }
                block_.append(head);
            }
            open_.push_back(&space);
        }
    }
    // The definitions follow the Cpp1 lines, in the regions at their end.
    auto begin_definitions() -> void {
        close_namespaces(0);
        output_regions_.resume();
        output_regions_.leave();
        output_regions_.rebase(static_cast<std::uint32_t>(tail_index_ + 1));
        in_definitions_ = true;
    }

    // The trailing Cpp1 text of the declarations in `declaration`, its
    // namespaces and its types, in the namespaces that enclose them.
    static auto trailing_cpp1(const ir_declaration& declaration, std::vector<line_chunk>& result)
        -> void {
        if (is_namespace(declaration)) {
            const auto size = result.size();
            result.push_back({declaration.span.begin.line,
                              lowering_detail::tagged_text(namespace_head(declaration.name) + " {",
                                                           declaration_node(declaration))});
            for (const auto& member : declaration.members) trailing_cpp1(member, result);
            if (result.size() == size + 1) result.pop_back();
            else {
                result.push_back({declaration.span.end.line,
                                  lowering_detail::tagged_text("}", declaration_node(declaration))});
            }
            return;
        }
        if (auto text = lowering_detail::tagged_text(declaration.trailing_cpp1,
                                                     generated_node(declaration));
            !text.empty()) {
            result.push_back({declaration.span.begin.line, std::move(text),
                              declaration.span.end.line});
        }
        if (is_type(declaration)) {
            for (const auto& member : declaration.members) trailing_cpp1(member, result);
        }
    }

    lowering_detail::output_builder& output_;
    const source_text& source_;
    const ir_detail::emitted_declarations declarations_;
    const directive_regions& regions_;
    const program_layout& layout_;
    region_writer output_regions_;
    std::size_t top_index_ = 0;
    std::size_t tail_index_ = 0;
    // The last source line copied, when nothing was emitted after it. A Cpp1
    // line that follows it is copied without a `#line`, which could split a
    // macro invocation or a block comment.
    std::uint32_t copied_through_ = 0;
    // The namespaces open around the pieces emitted last, entered in the
    // regions `open_chain_`. Before the definitions, the declarations in them
    // gather in `block_`, a namespace's text that begins on `block_line_`.
    std::vector<const ir_declaration*> open_;
    const std::vector<std::size_t>* open_chain_ = nullptr;
    line_text block_;
    std::uint32_t block_line_ = 0;
    std::uint32_t block_end_ = 0;
    std::uint32_t last_line_ = 0;
    bool in_definitions_ = false;
    // The `std::hash` specializations not written yet.
    std::unordered_map<const ir_declaration*, std::string> hashes_;
};

// The lazy objects of `program` and the headers it includes (experiment
// `lazy`): every mention of one reads it through `.value()`.
auto lazy_objects_of(const ir_program& program, const experiment_set& experiments)
    -> std::vector<lazy_object> {
    auto result = std::vector<lazy_object>{};
    if (!experiments.enabled("lazy")) return result;
    for (const auto* declarations : {&program.declarations, &program.included}) {
        ir_detail::visit_declarations(*declarations, [&](const ir_declaration& declaration) {
            if (declaration.is_lazy) result.push_back({declaration.name, declaration.symbol});
        });
    }
    return result;
}

// The includes generated for `program`, in order.
auto generated_includes_of(const ir_program& program, const source_text& source,
                           const token_list& tokens, const translation_options& options)
    -> std::vector<std::string> {
    auto result = std::vector<std::string>{};
    const auto add_include = [&](std::string header) { result.push_back(std::move(header)); };
    const auto all_std = options.standard_library != standard_library_mode::inferred;
    const auto uses_metafunction = [&](std::string_view name) {
        const auto uses = [&](const auto& self, const ir_declaration& declaration) -> bool {
            return has_metafunction(declaration, name) ||
                std::any_of(declaration.members.begin(), declaration.members.end(),
                            [&](const ir_declaration& member) { return self(self, member); });
        };
        return std::any_of(program.declarations.begin(), program.declarations.end(),
                           [&](const ir_declaration& declaration) {
                               return uses(uses, declaration);
                           });
    };
    // As upstream, the headers that metafunctions need come before cpp2util.h.
    for (const auto& include : autodiff_includes(program.declarations)) add_include(include);
    if (uses_metafunction("regex")) add_include("\"cpp2regex.h\"");
    if (source.has_cpp2() || all_std) add_include("\"cpp2util.h\"");
    if (options.experiments.enabled("newtype") && uses_metafunction("unit")) {
        add_include("\"cpp2units.h\"");
    }
    // An included header that declares a lazy object includes `cpp2lazy.h` itself.
    if (options.experiments.enabled("lazy")) {
        auto declares_lazy = false;
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
            declares_lazy = declares_lazy || declaration.is_lazy;
        });
        if (declares_lazy) add_include("\"cpp2lazy.h\"");
    }
    if (!all_std) {
        for (const auto& include : standard_include_directives(source, tokens)) {
            add_include(include);
        }
    }
    return result;
}

// `source` without Cpp2, as upstream unchanged, but that an `#include "x.h2"`
// or `<x.h2>` includes `x.h`, and a header has its guard, `guard_opening`.
auto pass_through(const source_text& source, const std::string& guard_opening) -> emit_result {
    auto result = emit_result{source.data()};
    for (auto index = source.lines().size(); index-- > 0;) {
        const auto& line = source.lines()[index];
        if (line.category != source_category::preprocessor) continue;
        result.cpp1.replace(source.line_starts()[index], line.text.size(),
                            lowering_detail::cpp1_include_line(source, index, line.text));
    }
    if (!guard_opening.empty()) {
        // A last line that ends, and does not continue onto the next.
        const auto& text = result.cpp1;
        const auto ended = text.empty() || (text.ends_with('\n') && !text.ends_with("\\\n") &&
                                            !text.ends_with("\\\r\n"));
        result.cpp1 = guard_opening + result.cpp1 + (ended ? "" : "\n") + "#endif\n";
    }
    // The source lines follow the guard's.
    result.lowered.text = result.cpp1;
    const auto begin = static_cast<std::uint32_t>(guard_opening.size());
    result.lowered.lines = {{}, {begin, 0, 1, static_cast<std::uint32_t>(source.lines().size())}};
    return result;
}

// Writes the lines before the source's: the generated comment, the header
// guard `guard_opening` and the macros that `cpp2util.h` reads.
auto write_opening(lowering_detail::output_builder& output, const translation_options& options,
                   const std::string& guard_opening) -> void {
    if (options.emit_version_info) {
        output.add_raw("// Generated by cppfrontier " CPPFRONTIER_VERSION "\n");
    }
    output.add_raw(guard_opening);
    if (options.standard_library == standard_library_mode::include_all) {
        output.add_raw("#define CPP2_INCLUDE_STD         Yes\n");
    }
    else if (options.standard_library == standard_library_mode::import_all) {
        output.add_raw("#define CPP2_IMPORT_STD          Yes\n");
    }
    if (!options.exceptions) output.add_raw("#define CPP2_NO_EXCEPTIONS       Yes\n");
    if (!options.rtti) output.add_raw("#define CPP2_NO_RTTI             Yes\n");
}

// Writes the leading `#include` lines of `source` and the generated ones; the
// index of the first line after the leading ones.
auto write_includes(lowering_detail::output_builder& output, const source_text& source,
                    const std::vector<std::string>& generated_includes) -> std::size_t {
    // As upstream, the source's leading `#include` lines of Cpp1 headers, up
    // to its first other line but empty and comment lines, come before the
    // generated ones, so that they precede the runtime's `import std.compat;`.
    auto leading_end = std::size_t{0};
    for (; leading_end < source.lines().size(); ++leading_end) {
        const auto& line = source.lines()[leading_end];
        if (line.category == source_category::empty ||
            line.category == source_category::comment) {
            continue;
        }
        const auto header = whole_include_header(line.text);
        if (line.category != source_category::preprocessor || header.empty() ||
            is_h2_header(header) || continues_line(source, leading_end + 1)) {
            break;
        }
        if (std::ranges::find(generated_includes, header) == generated_includes.end()) {
            output.add_line(static_cast<std::uint32_t>(leading_end + 1), line.text);
        }
    }
    for (const auto& include : generated_includes) output.add_include(include);
    return leading_end;
}

// Includes the runtime header of each experiment that `text` uses, as
// `cpp2checked.h` for a `cpp2::checked_*` call, after `cpp2util.h`.
auto add_runtime_headers(line_text& text, const translation_options& options, bool hoists_try)
    -> void {
    const auto add_runtime_header = [&](std::string_view header) {
        constexpr auto runtime = std::string_view{"#include \"cpp2util.h\"\n"};
        auto added = false;
        text.replace_each([&](const std::string& piece, auto& replacements) {
            const auto at = added ? std::string::npos : piece.find(runtime);
            if (at == std::string::npos) return;
            replacements.push_back({at + runtime.size(), 0,
                                    "#include \"" + std::string{header} + "\"\n"});
            added = true;
        });
    };
    const auto uses = [&](std::string_view name) {
        return std::ranges::any_of(text.pieces(), [&](const auto& piece) {
            return piece.text.find(name) != std::string::npos;
        });
    };
    if (options.checked_arithmetic &&
        (uses("cpp2::checked_") || uses("cpp2::wrapping_") || uses("arithmetic_safety"))) {
        add_runtime_header("cpp2checked.h");
    }
    if (options.experiments.enabled("comprehension") && uses("cpp2::comprehend")) {
        add_runtime_header("cpp2comprehension.h");
    }
    if (hoists_try || (options.experiments.enabled("typed-throws") && uses("cpp2::try_error"))) {
        add_runtime_header("cpp2try.h");
    }
}

// Records in `lowered` what the checks on Clang's tree read of the declarations.
auto record_declarations(lowered_file& lowered, const ir_program& program,
                         const std::vector<const ir_declaration*>& lambdas,
                         const initialization_plan& plan) -> void {
    for (const auto* lambda : lambdas) {
        const auto node = plan.assumed_const.contains(lambda->symbol) ? declaration_node(*lambda)
                                                                       : std::nullopt;
        if (node) lowered.assumed_const.push_back(*node);
    }
    const auto add_noexcept = [&](const ir_declaration& declaration) {
        if (!declaration.is_noexcept) return;
        if (const auto node = declaration_node(declaration)) lowered.declared_noexcept.push_back(node->span);
    };
    std::ranges::for_each(lambdas, [&](const auto* lambda) { add_noexcept(*lambda); });
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        add_noexcept(declaration);
        if (declaration.requires_message.empty()) return;
        lowered.constraint_messages.emplace_back(declaration.requires_span, declaration.requires_message);
    });
    std::ranges::sort(lowered.declared_noexcept);
}

auto emit_program(const ir_program& input, const cpp1_model& cpp1, const scope_model& scopes,
                  const name_table& names, const source_text& source, const token_list& tokens,
                  const translation_options& options, const initialization_plan& plan)
    -> emit_result {
    const auto tagged = tagged_source{source, input};
    // Collects the tags of the text rendered from here on.
    auto output = lowering_detail::output_builder{options.source_path};
    const auto guard_opening = options.header_guard.empty() ? std::string{}
        : "#ifndef " + options.header_guard + "\n#define " + options.header_guard + "\n\n";
    const auto has_cpp2 = source.has_cpp2() ||
        options.standard_library != standard_library_mode::inferred;
    if (!has_cpp2) return pass_through(source, guard_opening);

    // What is known of the program before its declarations are placed.
    const auto declarations = declaration_index{input};
    const auto bindings = declaration_bindings{names, input, scopes, options.checked_arithmetic};
    const auto scan = declaration_scan{input, scopes, tokens};
    const auto prologue = find_module_prologue(source);
    const auto code_begin = code_begin_index(source);
    const auto top_index = prologue ? prologue->end : code_begin;
    // A declaration may name what a Cpp1 line or directive after the leading
    // lines declares or includes: one naming, by its first part, a word of
    // such a line before it other than `std`, which only a header may
    // declare, or after an `#include` or import there any name but its own
    // parameters' and those of Cpp2 and the runtime, stays in source order.
    const auto neighbors = cpp1_neighbors{cpp1, source, scopes, bindings, scan, input,
                                          static_cast<std::uint32_t>(top_index)};
    const auto known = program_analyses{input, source, cpp1, scopes, bindings, scan, neighbors};
    // Function expressions are rendered where they are used, not as
    // declarations: the passes read the program's other declarations
    // (`ir_detail::emitted_declarations`).
    const auto expressions = function_expression_index{input, scopes, names, scan.source_tokens()};
    const auto lazy_objects = lazy_objects_of(input, options.experiments);
    // The inline namespace of the named return structs of namespace functions.
    const auto file_tag = file_name_tag(options.source_path, source.data());
    const auto returns_space = file_tag.empty() ? std::string{} : "cpp2_returns_" + file_tag;
    const auto unplaced = lowering_context{
        .checks = {.division_by_zero = options.check_division_by_zero,
                   .subscripts = options.check_subscripts,
                   .null_dereference = options.check_null_dereference,
                   .comparisons = options.check_comparisons,
                   .arithmetic = options.checked_arithmetic},
        .experiments = options.experiments,
        .lazy_objects = &lazy_objects,
        .names = &names,
        .bindings = &bindings,
        .decided = options.decided ? &*options.decided : nullptr,
        .declarations = &declarations,
        .guided_types = &cpp1.deduction_guides,
        .program = &input,
        .named_return_space = returns_space};

    // Where each declaration is emitted and in which forms.
    const auto layout = program_layout{known, unplaced};
    const auto context = [&] {
        auto result = unplaced;
        result.alias_decisions = &layout.aliases();
        return result;
    }();
    auto try_hoists = try_hoisting{};
    const auto expression_options = [&] {
        auto result = lowering_options{};
        result.context = &context;
        result.scopes = &scopes;
        result.plan = &plan;
        result.out_arguments = &plan.out_arguments;
        result.placement = &layout.placement;
        result.capture_free_lambdas = &expressions.capture_free();
        result.inline_definitions = !options.header_guard.empty();
        if (options.experiments.enabled("try-operator")) result.try_hoists = &try_hoists;
        return result;
    }();
    const auto heads = type_heads{known, layout};
    const auto early = early_definitions{known, layout, heads, static_cast<std::uint32_t>(code_begin)};
    const auto forms = declaration_forms{known, layout, heads, early, expression_options};
    // A function or object named as a type may need its own type defined, a
    // cycle that error explains.
    auto order_errors = check_values_as_types(input, bindings, declarations);
    auto graph = piece_graph{known, layout, early, forms, expressions, expression_options,
                             options.header_guard, top_index, order_errors.empty()};
    const auto add_errors = [&](const std::vector<diagnostic>& errors) {
        order_errors.insert(order_errors.end(), errors.begin(), errors.end());
    };
    add_errors(graph.cycle_errors());
    add_errors(check_deduced_constants(input, bindings, scopes));
    add_errors(check_incomplete_type_evaluations(input, bindings, layout, expressions, context));

    // Phases follow upstream: type declarations, then type definitions and
    // function declarations in source order, then function definitions.
    // Trailing Cpp1 text follows the third.
    if (prologue) output.add_raw("module;\n");
    write_opening(output, options, guard_opening);
    const auto leading_end =
        write_includes(output, source, generated_includes_of(input, source, tokens, options));
    auto writer = program_writer{output, source, input, cpp1.regions, layout, top_index};
    writer.write_preamble(leading_end, code_begin, prologue);
    writer.write_type_declarations(early, forms);
    auto macros = changed_macros{source, cpp1, neighbors, bindings, top_index};
    writer.write_pieces(graph, macros, order_errors);
    writer.write_tail();
    if (!options.header_guard.empty()) output.add_raw("\n#endif\n");
    auto text = substitute_function_expressions(output.take(), [&](const std::string& name) {
        return graph.lambda(name);
    });
    call_ufcs_lambdas(text);
    add_runtime_headers(text, options, try_hoists.count > 0);
    auto lowered = output.finish(text, options.line_directives);
    record_declarations(lowered, input, expressions.lambdas(), plan);
    auto cpp1_text = lowered.text;
    return {std::move(cpp1_text), std::move(lowered), std::move(order_errors)};
}

}

auto emit_cpp1(const ir_program& input, const scope_model& scopes, const name_table& names,
               const source_text& source, const token_list& tokens,
               const translation_options& options, const initialization_plan& plan)
    -> emit_result {
    return emit_program(input, input.cpp1, scopes, names, source, tokens, options, plan);
}

}
