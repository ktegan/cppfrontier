#include "piece_graph.hpp"
#include "chain.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <numeric>
#include <ranges>
#include <span>

#include "cpp1_text.hpp"
#include "generated_members.hpp"
#include "ir_walk.hpp"
#include "mentions.hpp"
#include "source_nodes.hpp"

namespace cppfrontier {

namespace {

// A function that Cpp1 declares as a template: one with template parameters,
// a parameter of deduced type, a pack, or a `forward` parameter.
auto is_function_template(const ir_declaration& value) -> bool {
    return value.kind == declaration_kind::function &&
        (!value.template_parameters.empty() ||
         std::ranges::any_of(value.parameters, [](const parameter& each) {
             return each.name != "this" &&
                 (each.type.core().is_wildcard() || each.is_variadic ||
                  each.passing == passing_style::forward);
         }));
}

// The members of `type`, at any depth, that are in a type template.
auto add_template_members(const ir_declaration& type, bool templated,
                          std::unordered_set<const ir_declaration*>& members) -> void {
    templated = templated || !type.template_parameters.empty();
    for (const auto& member : type.members) {
        if (templated) members.insert(&member);
        add_template_members(member, templated, members);
    }
}

// The names of the function expressions in `text`.
auto function_expressions_in(std::string_view text) -> std::vector<std::string_view> {
    static constexpr auto prefix = std::string_view{"__cpp2_function_expression_"};
    auto result = std::vector<std::string_view>{};
    for (auto at = text.find(prefix); at != std::string_view::npos; at = text.find(prefix, at + 1)) {
        auto end = at + prefix.size();
        while (end < text.size() && detail::is_identifier_continue(text[end])) ++end;
        result.push_back(text.substr(at, end - at));
    }
    return result;
}

}

piece_graph::piece_graph(const program_analyses& known, const program_layout& layout,
                         const early_definitions& early, const declaration_forms& forms,
                         const function_expression_index& expressions,
                         const lowering_options& options, const std::string& header_guard,
                         std::size_t top_index, bool reports_cycles)
    : declarations_{known.program}, source_{known.source}, cpp1_{known.cpp1},
      scopes_{known.scopes}, bindings_{known.bindings}, scan_{known.scan},
      neighbors_{known.neighbors}, layout_{layout}, forms_{forms}, early_{early},
      expressions_{expressions}, context_{options.lowering()}, options_{options},
      returns_space_{context_.named_return_space}, top_index_{top_index},
      chains_{known.cpp1.regions, top_index}, operator_needs_{known, layout, context_},
      ufcs_objects_{known.cpp1.regions, chains_, header_guard} {
    collect_pieces();
    add_binding_edges();
    add_directive_edges();
    add_trait_edges();
    add_operator_edges();
    add_macro_edges();
    add_run_edges();
    add_run_use_edges();
    index_definitions();
    add_definition_edges();
    add_ufcs_objects();
    const auto unbroken = break_dependency_cycles();
    if (reports_cycles) {
        report_cycles(unbroken);
        report_held_types();
    }
    order_ = sort_by_first_need(graph_, [&](std::size_t node) {
        return pieces_[node].is_run();
    }, [&](std::size_t node) { return pieces_[node].is_operator_set(); });
}

auto piece_graph::lambda(const std::string& name) const -> std::optional<rendered_lambda> {
    const auto piece = lambda_pieces_.find(name);
    if (piece == lambda_pieces_.end()) return render_lambda(expressions_, name, options_);
    auto rendered = std::optional{lambda_texts_.at(name)};
    call_ufcs_objects(pieces_[piece->second], rendered->text);
    return rendered;
}

auto piece_graph::collect_pieces() -> void {
    {
        auto covered = std::vector<bool>(source_.lines().size() + 2, false);
        for (const auto& declaration : declarations_) {
            for (auto line = declaration.span.begin.line;
                 line <= declaration.span.end.line && line < covered.size(); ++line) {
                covered[line] = true;
            }
        }
        auto next = declarations_.begin();
        auto path = std::vector<const ir_declaration*>{};
        // Whether the current run is only Cpp1 code, comments and empty lines,
        // and its last code line closes its statements.
        auto only_code = false;
        auto closed = false;
        const auto tail_index = chains_.tail_index(source_.lines().size());
        for (auto index = top_index_; index < tail_index; ++index) {
            const auto line_number = line_number_at(index);
            for (; next != declarations_.end() && next->span.begin.line <= line_number;
                 ++next) {
                add_leaf(*next, path);
            }
            const auto& line = source_.lines()[index];
            if (covered[line_number] || line.category == source_category::cpp2) {
                continue;
            }
            const auto* model = cpp1_.line_at(line_number);
            // An `#include`, `#define` or `#undef` is split from the code
            // around it as a statement is.
            const auto code = model != nullptr && (line.category == source_category::cpp1 ||
                                                   model->directive.starts_with("include") ||
                                                   model->directive == "define" || model->directive == "undef");
            if (!runs_.empty() && pieces_[runs_.back()].end_index == index &&
                !(only_code && closed && code && !line.nested && !line.spliced)) {
                pieces_[runs_.back()].end_index = index + 1;
                pieces_[runs_.back()].end_line = line_number;
                only_code = only_code && (code || line.category == source_category::comment ||
                                          line.category == source_category::empty);
                if (code) closed = model->closes_statements;
                continue;
            }
            only_code = code || line.category == source_category::comment ||
                line.category == source_category::empty;
            closed = code && model->closes_statements;
            auto value = output_piece{nullptr, {}, {}, line_number, line_number};
            value.first_index = index;
            value.end_index = index + 1;
            runs_.push_back(add_piece(std::move(value), {0, line_number, 0, 0}));
        }
        for (; next != declarations_.end(); ++next) add_leaf(*next, path);
    }
    for (std::size_t index = 0; index < definitions_.size(); ++index) {
        const auto& chunk = definitions_[index];
        const auto* defined = defines_entity(index) ? chunk.declaration : nullptr;
        auto value = output_piece{defined == nullptr ? infos_[index].leaf : defined,
                                  infos_[index].path, {}, chunk.line, chunk.end_line, index};
        infos_[index].piece = add_piece(std::move(value),
                                            {1, static_cast<std::uint32_t>(index), 0, 0});
        if (defined != nullptr) defining_piece_.emplace(defined, infos_[index].piece);
    }
    {
        auto directive_lines = std::set<std::uint32_t>{};
        for (const auto& directive : layout_.cpp1_directive_lines) {
            if (!directive.declares) directive_lines.insert(directive.line);
        }
        for (const auto run : runs_) {
            auto& value = pieces_[run];
            value.passable = true;
            // The conditional groups open in the run, which it must close.
            auto open = 0;
            for (auto index = value.first_index; index < value.end_index; ++index) {
                const auto number = line_number_at(index);
                const auto macro = cpp1_.macro_lines.find(number);
                const auto* line = cpp1_.line_at(number);
                const auto directive = line != nullptr ? std::string_view{line->directive} : "";
                if (macro != cpp1_.macro_lines.end() && !macro->second.empty()) {
                    value.macros.push_back(macro->second);
                }
                else if (directive == "if" || directive == "ifdef" || directive == "ifndef") {
                    ++open;
                }
                else if (directive.starts_with("elif") || directive == "else" || directive == "endif") {
                    if (open == 0) value.passable = false;
                    else if (directive == "endif") --open;
                }
                else if ((source_.lines()[index].category == source_category::preprocessor &&
                          directive != "error" && directive != "warning" &&
                          !std::ranges::binary_search(neighbors_.include_lines(), number)) ||
                         directive_lines.contains(number)) {
                    value.passable = false;
                }
            }
            if (open != 0) value.passable = false;
        }
    }
}

auto piece_graph::add_binding_edges() -> void {
    declaration_of_ = [&] {
        auto result = std::unordered_map<symbol_id, const ir_declaration*>{};
        ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
            if (value.symbol != invalid_symbol) result.emplace(value.symbol, &value);
        });
        return result;
    }();
    index_implementations();
    // The type that holds each member, and the function objects each type's
    // template head calls.
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
        if (!is_type(value)) return;
        for (const auto& member : value.members) type_of_member_.emplace(&member, &value);
    });
    auto head_calls = std::unordered_map<const ir_declaration*, std::vector<const declaration_binding*>>{};
    for (std::size_t index = 0; index < pieces_.size(); ++index) {
        const auto& value = pieces_[index];
        if (value.declaration == nullptr) continue;
        const auto& declaration = *value.declaration;
        if (value.enclosing != nullptr) {
            const auto outer = find_piece(declaring_piece_, value.enclosing);
            add_edge(index, outer != dependency_graph::none
                                ? outer : find_piece(defining_piece_, value.enclosing),
                     binding_need::complete);
            add_type_edges(index, declaration, false);
            continue;
        }
        if (!value.is_definition()) {
            if (is_type(declaration)) add_type_edges(index, declaration, false);
            else {
                add_bound_edges(index, declaration,
                                !(declaration.kind == declaration_kind::function &&
                                  !layout_.is_defined_in_place(declaration)) &&
                                    !is_deferred_object(declaration),
                                false);
            }
            continue;
        }
        // A definition follows the declaration of what it defines, or of the
        // type that holds it.
        const auto found = leaf_of_.find(&declaration);
        const auto* leaf = found == leaf_of_.end() ? &declaration : found->second;
        if (leaf != &declaration || !defines_entity(value.chunk)) {
            const auto outer = find_piece(declaring_piece_, leaf);
            add_edge(index, outer != dependency_graph::none ? outer : find_piece(defining_piece_, leaf),
                     binding_need::declared);
        }
        else {
            add_edge(index, find_piece(declaring_piece_, &declaration), binding_need::declared);
        }
        // A lazy member's definition, of the type `declaration`, calls the
        // function objects its value does.
        if (!defines_entity(value.chunk)) {
            for (const auto& binding : bindings_.of(definitions_[value.chunk].declaration->symbol)) {
                if (binding.function_object) add_object_call(index, binding);
            }
            continue;
        }
        if (is_type(declaration)) {
            if (find_piece(defining_piece_, &declaration) == index) {
                add_type_edges(index, declaration, true);
            }
        }
        else {
            add_bound_edges(index, declaration, true, true);
        }
        // A member's definition repeats the template heads of its types.
        for (auto type = type_of_member_.find(&declaration); type != type_of_member_.end();
             type = type_of_member_.find(type->second)) {
            auto [callees, added] = head_calls.try_emplace(type->second);
            if (added) {
                for (const auto& binding : bindings_.of(type->second->symbol)) {
                    if (binding.function_object && binding.piece == binding_piece::template_head) {
                        callees->second.push_back(&binding);
                    }
                }
            }
            for (const auto* callee : callees->second) add_object_call(index, *callee);
        }
    }
}

auto piece_graph::add_directive_edges() -> void {
    // A piece follows a using-directive before it in a namespace that
    // encloses it, unless the directive needs it, as a namespace alias the
    // directive names.
    {
        const auto needs = [&](std::size_t directive, std::size_t index) {
            return std::ranges::any_of(graph_.needs(directive), [&](const auto edge) {
                return graph_.edge_at(edge).to == index;
            });
        };
        const auto path_key = [](const std::vector<const ir_declaration*>& path, std::size_t size) {
            auto result = std::string{};
            for (std::size_t level = 0; level < size; ++level) result += path[level]->name + "::";
            return result;
        };
        auto latest = std::unordered_map<std::string, std::size_t>{};
        for (std::size_t index = 0; index < pieces_.size(); ++index) {
            const auto& value = pieces_[index];
            if (value.declaration == nullptr) continue;
            for (std::size_t size = 0; size <= value.path.size(); ++size) {
                if (const auto found = latest.find(path_key(value.path, size));
                    found != latest.end() && !needs(found->second, index)) {
                    add_edge(index, found->second, binding_need::declared);
                }
            }
            if (!value.is_definition() &&
                value.declaration->kind == declaration_kind::using_declaration &&
                using_declared_name(*value.declaration) == "_") {
                latest[path_key(value.path, value.path.size())] = index;
            }
        }
    }
}

auto piece_graph::index_implementations() -> void {
    for (const auto& [declaration, _] : leaf_of_) {
        if (declaration->implementation == invalid_symbol) continue;
        const auto function = provider(*declaration, binding_need::declared);
        if (function == dependency_graph::none) continue;
        implementations_[declaration->trait].insert(function);
        if (!declaration_of_.contains(declaration->trait)) header_implementations_.insert(function);
    }
}

auto piece_graph::add_trait_edges() -> void {
    // The function that declares an implementation needs its type complete.
    for (const auto& [declaration, _] : leaf_of_) {
        const auto type = declaration_of_.find(declaration->implementation);
        if (declaration->implementation == invalid_symbol || type == declaration_of_.end()) continue;
        const auto function = provider(*declaration, binding_need::declared);
        if (function == dependency_graph::none) continue;
        add_edge(function, provider(*type->second, binding_need::complete), binding_need::complete);
    }
    // The functions that a trait adds to a type have types that may name the
    // associated types of the type's own ones, `Iterator_Item<Item>`, which
    // needs them complete; a cycle loses that first.
    for (std::size_t index = 0, count = pieces_.size(); index < count; ++index) {
        const auto* type = pieces_[index].declaration;
        if (type == nullptr || pieces_[index].is_definition() || !has_metafunction(*type, "impl")) continue;
        for (const auto& member : type->members) {
            if (member.kind != declaration_kind::type || member.alias.empty() || member.is_generated) continue;
            for (const auto& binding : bindings_.of(member.symbol)) {
                const auto target = binding.target == nullptr ? declaration_of_.end()
                                                              : declaration_of_.find(binding.target->symbol);
                if (target == declaration_of_.end() || !is_type(*target->second)) continue;
                add_edge(index, provider(*target->second, binding_need::complete), binding_need::complete, true);
            }
        }
    }
}

auto piece_graph::add_operator_edges() -> void {
    // A piece needs the namespace-scope operator functions it may call, which
    // its bindings do not show: defined to evaluate a constant, and in a
    // function's body as it needs a function it calls.
    // The operator sets are added after the pieces_.
    for (std::size_t index = 0, count = pieces_.size(); index < count; ++index) {
        const auto& value = pieces_[index];
        if (value.declaration == nullptr ||
            (value.is_definition() && !defines_entity(value.chunk))) {
            continue;
        }
        const auto& declaration = *value.declaration;
        const auto is_object = declaration.kind == declaration_kind::object;
        if (!is_type(declaration) && !is_object && declaration.kind != declaration_kind::function) {
            continue;
        }
        const auto signature = declaration.kind == declaration_kind::function &&
            !value.is_definition() && !layout_.is_defined_in_place(declaration);
        const auto constant = is_type(declaration) ||
            (is_object && (!declaration.alias.empty() || layout_.constants_defined_late.contains(&declaration))) ||
            declaration.is_constexpr;
        const auto needs = signature
            ? operator_needs_.signature_needs_of(declaration, binding_need::declared)
            : operator_needs_.needs_of(declaration, constant && !is_type(declaration)
                                           ? binding_need::defined : binding_need::declared);
        // An operator that a call may not select is what a cycle loses first.
        for (const auto& [target, need] : needs.functions) {
            const auto leaf = leaf_of_.find(target);
            if (leaf == leaf_of_.end() || leaf->second != target) continue;
            add_edge(index, provider(*target, need), need,
                     !needs.certain.contains(target) ||
                         (declaration.kind == declaration_kind::function && !deduces_result_type(*target)));
        }
        for (const auto& [name, need] : needs.any_named) {
            const auto set = operator_set(name, need);
            if (!operator_set_members_[set].contains(index)) {
                add_edge(index, set, need, true);
                continue;
            }
            for (const auto id : graph_.needs(set)) add_edge(index, graph_.edge_at(id).to, need, true);
        }
        for (const auto* function : needs.measured) {
            for (const auto& used : bindings_.of(function->symbol)) {
                if (used.piece != binding_piece::signature || used.kind != binding_kind::declaration ||
                    used.need != binding_need::complete || used.target == nullptr ||
                    used.target->kind != scope_model::entry_kind::type) {
                    continue;
                }
                if (const auto found = declaration_of_.find(used.target->symbol); found != declaration_of_.end()) {
                    add_edge(index, provider(*found->second, binding_need::complete), binding_need::complete,
                             needs.measured.size() > 1);
                }
            }
        }
    }
}

auto piece_graph::operator_set(const std::string& name, binding_need need) -> std::size_t {
    const auto [found, added] = operator_sets_.try_emplace({name, need}, pieces_.size());
    const auto set = found->second;
    if (!added) return set;
    auto value = output_piece{};
    value.operators = name;
    constexpr auto last = std::numeric_limits<std::uint32_t>::max();
    static_cast<void>(add_piece(std::move(value), {last, last, last, last}));
    auto& members = operator_set_members_[set];
    for (const auto* function : scan_.operators().named(name)) {
        const auto leaf = leaf_of_.find(function);
        if (leaf == leaf_of_.end() || leaf->second != function) continue;
        const auto to = provider(*function, need);
        if (to == dependency_graph::none || !members.insert(to).second) continue;
        add_edge(set, to, need, true);
    }
    return set;
}

auto piece_graph::add_macro_edges() -> void {
    // A piece needs a namespace-scope declaration it names through a macro,
    // which may use it in any way, as a definition would: complete for a
    // type, else defined.
    if (cpp1_.macros.empty()) return;
    for (std::size_t index = 0; index < pieces_.size(); ++index) {
        const auto& value = pieces_[index];
        if (value.declaration == nullptr || (value.is_definition() && !defines_entity(value.chunk))) {
            continue;
        }
        const auto add = [&](const ir_declaration& part) {
            for (const auto& binding : bindings_.of(part.symbol)) {
                if (binding.name->origin != name_origin::macro || binding.kind != binding_kind::declaration) {
                    continue;
                }
                const auto found = declaration_of_.find(binding.target->symbol);
                if (found == declaration_of_.end()) continue;
                const auto& target = *found->second;
                if (const auto leaf = leaf_of_.find(&target); leaf == leaf_of_.end() || leaf->second != &target) {
                    continue;
                }
                const auto need = is_type(target) ? binding_need::complete : binding_need::defined;
                add_edge(index, provider(target, need), need, true);
            }
        };
        add(*value.declaration);
        ir_detail::visit_declarations(value.declaration->members, add);
    }
}

auto piece_graph::add_run_edges() -> void {
    // A run follows the run before it and the pieces between, a piece before
    // it that it names or past which it may change what that piece means
    // firmly; a piece follows the last run before it that may declare or
    // include what it names.
    {
        // Whether a run names a piece, or one of its namespaces other than by
        // reopening it, `namespace ns {`.
        const auto names_in_run = [&](const output_piece& run, const output_piece& value) {
            const auto named = [&](const std::string& name, bool space) {
                const auto word = neighbors_.words().find(name);
                if (word == neighbors_.words().end()) return false;
                const auto first = std::ranges::lower_bound(word->second, run.line);
                const auto last = std::ranges::upper_bound(word->second, run.end_line);
                return std::any_of(first, last, [&](std::uint32_t number) {
                    const auto* line = cpp1_.line_at(number);
                    if (!space || line == nullptr) return true;
                    const auto& words = line->words;
                    for (std::size_t index = 0; index < words.size(); ++index) {
                        auto expanded = std::set<std::string>{};
                        if (cpp1_.macros.contains(words[index])) {
                            neighbors_.add_macro_words(expanded = {words[index]});
                        }
                        if (expanded.contains(name) ||
                            (words[index] == name &&
                             !(index > 0 && words[index - 1] == "namespace" &&
                               (index == 1 || words[index - 2] != "using")))) {
                            return true;
                        }
                    }
                    return false;
                });
            };
            return named(value.declaration->name, false) ||
                std::ranges::any_of(value.path, [&](const auto* space) { return named(space->name, true); });
        };
        // Whether a piece names a macro the run defines or undefines that a
        // line before the run holds or Cpp2 declares, whose meaning there the
        // run changes.
        const auto names_changed_macro = [&](const output_piece& run, const output_piece& value) {
            if (run.macros.empty()) return false;
            const auto& declaration = *value.declaration;
            auto names = std::set<std::string>{};
            for (auto current = std::lower_bound(scan_.source_tokens().begin(), scan_.source_tokens().end(),
                     line_column(declaration.span.begin), [&](const auto* token, const auto& position) {
                         return line_column(token->span.begin) < position;
                     });
                 current != scan_.source_tokens().end() && line_column((*current)->span.begin) <= scan_.end_of(declaration);
                 ++current) {
                if ((*current)->kind == token_kind::identifier) names.insert((*current)->text);
            }
            neighbors_.add_macro_words(names);
            return std::ranges::any_of(run.macros, [&](const std::string& macro) {
                const auto word = neighbors_.words().find(macro);
                return names.contains(macro) &&
                    ((word != neighbors_.words().end() && word->second.front() < run.line) ||
                     neighbors_.cpp2_names().contains(macro));
            });
        };
        auto order = std::vector<std::size_t>{};
        for (std::size_t index = 0; index < pieces_.size(); ++index) {
            if (graph_.key_of(index).rank == 0) order.push_back(index);
        }
        std::ranges::sort(order, [&](std::size_t left, std::size_t right) {
            return graph_.key_of(left) < graph_.key_of(right);
        });
        auto previous = std::optional<std::size_t>{};
        auto between = std::vector<std::size_t>{};
        auto run_lines = std::vector<std::uint32_t>{};
        auto run_ordered = std::vector<std::size_t>{};
        for (const auto index : order) {
            const auto& value = pieces_[index];
            if (value.declaration != nullptr) {
                between.push_back(index);
                continue;
            }
            for (const auto other : between) {
                add_edge(index, other, std::nullopt,
                         value.passable && !names_in_run(value, pieces_[other]) &&
                             !names_changed_macro(value, pieces_[other]));
            }
            between.clear();
            if (previous) add_edge(index, *previous, std::nullopt);
            previous = index;
            run_lines.push_back(value.line);
            run_ordered.push_back(index);
        }
        // A type whose text in its definition, an alias or concept, or a
        // function's or object's declaration, and definition when it is
        // defined there, name what no Cpp1 line before it holds and later
        // Cpp1 lines declare, in its namespace or one that encloses it, as a
        // macro, follows the run of the last such line, as one naming what the
        // header of a later `#include` declares follows that line's run.
        const auto follow_later_declarations = [&](std::size_t index, const ir_declaration& declaration,
                                                   const std::vector<const ir_declaration*>& path) {
            auto space = std::string{};
            for (const auto* part : path) space += (space.empty() ? "" : "::") + part->name;
            const auto line = declaration.span.begin.line;
            const auto follow_run_of = [&](std::uint32_t last) {
                const auto run = std::ranges::upper_bound(run_lines, last) - run_lines.begin();
                if (last == 0 || run == 0) return;
                const auto found = run_ordered[static_cast<std::size_t>(run) - 1];
                if (last <= pieces_[found].end_line) add_edge(index, found, std::nullopt);
            };
            const auto follow = [&](const declaration_binding& binding) {
                follow_run_of(neighbors_.later_declaration(binding, line, space));
            };
            follow_run_of(neighbors_.std_include_before_use(declaration, [&](const ir_declaration& user) {
                return find_piece(defining_piece_, &user) != dependency_graph::none;
            }));
            if (!is_type(declaration)) {
                const auto whole = find_piece(defining_piece_, &declaration) == dependency_graph::none;
                for (const auto& binding : bindings_.of(declaration.symbol)) {
                    if (whole || (binding.piece != binding_piece::body &&
                                  binding.piece != binding_piece::value)) {
                        follow(binding);
                    }
                }
                return;
            }
            in_class_parts(declaration, [&](const ir_declaration& part, bool all) {
                for (const auto& binding : bindings_.of(part.symbol)) {
                    if (all || binding.piece == binding_piece::template_head ||
                        binding.piece == binding_piece::signature || binding.piece == binding_piece::type) {
                        follow(binding);
                    }
                }
            });
        };
        for (std::size_t index = 0; index < pieces_.size(); ++index) {
            const auto& value = pieces_[index];
            if (value.declaration == nullptr || value.enclosing != nullptr ||
                (value.is_definition() && !defines_entity(value.chunk))) {
                continue;
            }
            const auto& declaration = *value.declaration;
            const auto line = declaration.span.begin.line;
            auto count = static_cast<std::size_t>(std::ranges::lower_bound(run_lines, line) -
                                                  run_lines.begin());
            // A using-declaration follows the last run before it that names
            // what it declares, which may declare an overload of it.
            if (declaration.kind == declaration_kind::using_declaration && count > 0) {
                const auto word = neighbors_.words().find(using_declared_name(declaration));
                if (word != neighbors_.words().end()) {
                    const auto named = std::ranges::lower_bound(word->second, line);
                    if (named != word->second.begin() && *std::prev(named) >= run_lines.front()) {
                        const auto run = std::ranges::upper_bound(run_lines, *std::prev(named)) -
                                         run_lines.begin() - 1;
                        add_edge(index, run_ordered[static_cast<std::size_t>(run)], std::nullopt);
                    }
                }
            }
            if ((declaration.kind == declaration_kind::type ||
                 (declaration.kind == declaration_kind::namespace_node && !declaration.alias.empty()) ||
                 declaration.kind == declaration_kind::function ||
                 declaration.kind == declaration_kind::object ||
                 declaration.kind == declaration_kind::concept_declaration ||
                 declaration.kind == declaration_kind::using_declaration) &&
                !value.is_definition() && find_piece(declaring_piece_, &declaration) == index) {
                follow_later_declarations(index, declaration, value.path);
            }
            // The last run before it that it may need, found by halving.
            const auto signature_only = declaration.kind == declaration_kind::function &&
                !value.is_definition() && find_piece(defining_piece_, &declaration) != dependency_graph::none;
            if (count == 0 || !neighbors_.cpp1_between(run_lines.front(), line, declaration, signature_only)) continue;
            auto low = std::size_t{0};
            while (count - low > 1) {
                const auto middle = low + (count - low) / 2;
                if (neighbors_.cpp1_between(run_lines[middle], line, declaration, signature_only)) low = middle;
                else count = middle;
            }
            add_edge(index, run_ordered[low], std::nullopt);
        }
    }
}

auto piece_graph::add_run_use_edges() -> void {
    // A run that names a namespace-scope declaration, on a line that declares
    // no Cpp1 entity of that name other than by a using-declaration, follows
    // it softly when the regions that enclose the declaration enclose the
    // run: the definition of an object, so that the object is initialized
    // first, and of a constant defined late or a function that is constexpr
    // or deduces its result type, so that it can be evaluated (an operator
    // function by the first run that may call it, as below); a type defined
    // with the definitions, and a later type, complete; a later type alias; and a later function or object declared, with the types
    // that a function's signature names complete. A run that holds a token
    // that may call a later free operator function and names a type its
    // signature names follows that function's declaration too.
    {
        auto run_lines = std::vector<std::uint32_t>{};
        for (const auto run : runs_) run_lines.push_back(pieces_[run].line);
        auto declared_at = std::set<std::pair<std::uint32_t, std::string_view>>{};
        for (const auto& declared : cpp1_.declarations) {
            if (declared.kind != cpp1_model::declaration_kind::using_name) {
                declared_at.emplace(declared.line, declared.name);
            }
        }
        // The first run from line `from` that names `name` on a line that
        // declares no Cpp1 entity of that name, in the regions that enclose
        // line `at`.
        const auto first_run_naming = [&](const std::string& name, std::uint32_t from,
                                          std::uint32_t at) -> std::size_t {
            const auto word = neighbors_.words().find(name);
            if (word == neighbors_.words().end()) return dependency_graph::none;
            const auto& outer = chains_.chain_at(at);
            for (auto line = std::ranges::lower_bound(word->second, from); line != word->second.end();
                 ++line) {
                if (declared_at.contains({*line, name})) continue;
                const auto found = std::ranges::upper_bound(run_lines, *line) - run_lines.begin();
                if (found == 0) continue;
                const auto run = runs_[static_cast<std::size_t>(found) - 1];
                const auto& inner = chains_.chain_at(*line);
                if (*line <= pieces_[run].end_line && outer.size() <= inner.size() &&
                    std::equal(outer.begin(), outer.end(), inner.begin())) {
                    return run;
                }
            }
            return dependency_graph::none;
        };
        // The first run that holds a token that may call the free operator
        // function `declaration` and names a type its signature names, a Cpp2
        // type or a Cpp1 type or alias, on a line that does not declare it, in
        // the regions that enclose it, found once for each type and operator.
        auto calling_runs = std::map<std::tuple<std::string_view, std::string_view,
                                                const std::vector<std::size_t>*>, std::size_t>{};
        const auto first_run_calling = [&](const ir_declaration& declaration) -> std::size_t {
            const auto uses = cpp1_.operator_uses.find(declaration.name);
            if (uses == cpp1_.operator_uses.end()) return dependency_graph::none;
            const auto& outer = chains_.chain_at(declaration.span.begin.line);
            auto result = dependency_graph::none;
            for (const auto& binding : bindings_.of(declaration.symbol)) {
                if (binding.piece != binding_piece::signature) continue;
                auto name = std::string_view{};
                if (binding.kind == binding_kind::declaration) {
                    const auto type = declaration_of_.find(binding.target->symbol);
                    if (type == declaration_of_.end() || !is_type(*type->second)) continue;
                    name = type->second->name;
                }
                else if (binding.kind == binding_kind::cpp1 &&
                         (binding.target->cpp1->kind == cpp1_model::declaration_kind::type ||
                          binding.target->cpp1->kind == cpp1_model::declaration_kind::alias)) {
                    name = binding.target->cpp1->name;
                }
                else {
                    continue;
                }
                const auto word = neighbors_.words().find(name);
                if (word == neighbors_.words().end()) continue;
                const auto [found, added] = calling_runs.try_emplace(
                    {word->first, uses->first, &outer}, dependency_graph::none);
                if (added) {
                    for (const auto line : word->second) {
                        const auto at = std::ranges::upper_bound(run_lines, line) - run_lines.begin();
                        if (at == 0 || declared_at.contains({line, word->first})) continue;
                        const auto run = runs_[static_cast<std::size_t>(at) - 1];
                        const auto use = std::ranges::lower_bound(uses->second, pieces_[run].line);
                        const auto& inner = chains_.chain_at(line);
                        if (line <= pieces_[run].end_line && use != uses->second.end() &&
                            *use <= pieces_[run].end_line && outer.size() <= inner.size() &&
                            std::equal(outer.begin(), outer.end(), inner.begin())) {
                            found->second = run;
                            break;
                        }
                    }
                }
                if (found->second != dependency_graph::none &&
                    (result == dependency_graph::none || pieces_[found->second].line < pieces_[result].line)) {
                    result = found->second;
                }
            }
            return result;
        };
        // Whether `member` is in a type template nested in `type`.
        const auto in_template = [](const auto& self, const ir_declaration& type,
                                    const ir_declaration& member, bool templated) -> bool {
            return std::ranges::any_of(type.members, [&](const ir_declaration& inner) {
                if (&inner == &member) return templated;
                return is_type(inner) &&
                    self(self, inner, member, templated || !inner.template_parameters.empty());
            });
        };
        // The objects at namespace scope of each type at namespace scope, by its
        // name: a Cpp2 object whose declared type, or the value of a constant
        // that deduces its type, names it, and a Cpp1 object on a line that
        // names it.
        auto objects_of = std::unordered_map<std::string_view, std::vector<std::string_view>>{};
        auto seen = std::unordered_set<const ir_declaration*>{};
        for (const auto& value : pieces_) {
            const auto* object = value.declaration;
            const auto holder = object == nullptr ? leaf_of_.end() : leaf_of_.find(object);
            if (holder == leaf_of_.end() || holder->second != object ||
                object->kind != declaration_kind::object || !seen.insert(object).second) {
                continue;
            }
            for (const auto& binding : bindings_.of(object->symbol)) {
                if (binding.kind != binding_kind::declaration ||
                    !(binding.piece == binding_piece::type ||
                      (binding.piece == binding_piece::value && object->type.is_wildcard()))) {
                    continue;
                }
                const auto type = declaration_of_.find(binding.target->symbol);
                const auto leaf = type == declaration_of_.end() ? leaf_of_.end() : leaf_of_.find(type->second);
                if (leaf != leaf_of_.end() && is_type(*leaf->second)) {
                    objects_of[leaf->second->name].push_back(object->name);
                }
            }
        }
        for (const auto& declared : cpp1_.declarations) {
            const auto* line = declared.kind == cpp1_model::declaration_kind::object &&
                    declared.at_namespace_scope
                ? cpp1_.line_at(declared.line)
                : nullptr;
            if (line == nullptr) continue;
            for (const auto& word : line->words) {
                if (word != declared.name) objects_of[word].push_back(declared.name);
            }
        }
        // The runs that name a type at namespace scope, or an object of it, in
        // the regions that enclose the type, found once for each type.
        auto type_runs = std::unordered_map<const ir_declaration*, std::set<std::size_t>>{};
        const auto runs_naming_type = [&](const ir_declaration& type) -> const std::set<std::size_t>& {
            const auto [found, added] = type_runs.try_emplace(&type);
            if (!added) return found->second;
            const auto at = type.span.begin.line;
            const auto add_runs = [&](const std::string& name) {
                for (auto run = first_run_naming(name, 0, at); run != dependency_graph::none;
                     run = first_run_naming(name, pieces_[run].end_line + 1, at)) {
                    found->second.insert(run);
                }
            };
            add_runs(type.name);
            if (const auto objects = objects_of.find(type.name); objects != objects_of.end()) {
                for (const auto name : objects->second) add_runs(std::string{name});
            }
            return found->second;
        };
        for (std::size_t index = 0; index < definitions_.size(); ++index) {
            const auto* defined = definitions_[index].declaration;
            const auto* leaf = defines_entity(index) ? leaf_of_.at(defined) : nullptr;
            if (leaf == nullptr || !defined->template_parameters.empty() ||
                (defined->kind != declaration_kind::object &&
                 !(defined->kind == declaration_kind::function &&
                   (defined->is_constexpr || deduces_result_type(*defined))))) {
                continue;
            }
            // A member function or constant of a type that is not a template is
            // named by a run that names its outermost type, or an object of it,
            // too, as `A().f()`, `A::f()`, `A::k` or `a.f()`.
            if (leaf != defined) {
                if (!leaf->template_parameters.empty() ||
                    in_template(in_template, *leaf, *defined, false)) {
                    continue;
                }
                const auto at = leaf->span.begin.line;
                const auto& naming = runs_naming_type(*leaf);
                for (auto run = first_run_naming(defined->name, 0, at); run != dependency_graph::none;
                     run = first_run_naming(defined->name, pieces_[run].end_line + 1, at)) {
                    if (naming.contains(run)) {
                        add_edge(run, infos_[index].piece, binding_need::defined, true);
                        break;
                    }
                }
                continue;
            }
            const auto line = defined->span.begin.line;
            const auto run = defined->kind == declaration_kind::function &&
                    defined->name.starts_with("operator")
                ? first_run_calling(*defined)
                : first_run_naming(defined->name, 0, line);
            if (run != dependency_graph::none) {
                add_edge(run, infos_[index].piece, binding_need::defined, true);
            }
            // And the first run after an object, when a cycle cuts the first.
            if (run == dependency_graph::none || pieces_[run].line > line ||
                defined->kind != declaration_kind::object || !defined->alias.empty()) {
                continue;
            }
            if (const auto after = first_run_naming(defined->name, defined->span.end.line + 1, line);
                after != dependency_graph::none) {
                add_edge(after, infos_[index].piece, binding_need::defined, true);
            }
        }
        for (std::size_t index = 0; index < pieces_.size(); ++index) {
            const auto& value = pieces_[index];
            // A type defined with the definitions, which no run after it
            // follows by its place, is named by a run after it too.
            const auto defined_late = value.declaration != nullptr && value.is_definition() &&
                value.enclosing == nullptr && is_type(*value.declaration) && defines_entity(value.chunk);
            if (value.declaration == nullptr || value.enclosing != nullptr ||
                (!defined_late && (value.is_definition() || find_piece(declaring_piece_, value.declaration) != index))) {
                continue;
            }
            const auto& declaration = *value.declaration;
            if (defined_late) {
                if (const auto run = first_run_naming(declaration.name, 0, declaration.span.begin.line);
                    run != dependency_graph::none) {
                    add_edge(run, index, binding_need::complete, true);
                }
                continue;
            }
            if (declaration.kind != declaration_kind::type && declaration.kind != declaration_kind::function &&
                declaration.kind != declaration_kind::object &&
                !(declaration.kind == declaration_kind::namespace_node && !declaration.alias.empty())) {
                continue;
            }
            const auto run = declaration.kind == declaration_kind::function &&
                    declaration.name.starts_with("operator")
                ? first_run_calling(declaration)
                : first_run_naming(declaration.name, 0, declaration.span.begin.line);
            if (run == dependency_graph::none || pieces_[run].line >= declaration.span.begin.line) continue;
            add_edge(run, index, is_type(declaration) ? binding_need::complete : binding_need::declared,
                     true);
            // A call needs the types of its signature complete.
            if (declaration.kind != declaration_kind::function) continue;
            for (const auto& binding : bindings_.of(declaration.symbol)) {
                if (binding.piece != binding_piece::signature || binding.kind != binding_kind::declaration) {
                    continue;
                }
                const auto found = declaration_of_.find(binding.target->symbol);
                if (found != declaration_of_.end() && is_type(*found->second)) {
                    add_edge(run, provider(*found->second, binding_need::complete), binding_need::complete,
                             true);
                }
            }
        }
    }
    // A run that explicitly instantiates a template of the program,
    // `template struct box<int>;` or `template int f<int>(int const&);`,
    // follows the template's definitions: a function template's and those of
    // a type template's members defined out of line, which it instantiates.
    auto instantiating = std::map<std::string_view, std::vector<std::size_t>, std::less<>>{};
    for (const auto run : runs_) {
        for (auto number = pieces_[run].line; number <= pieces_[run].end_line; ++number) {
            const auto* model = cpp1_.line_at(number);
            if (model == nullptr || model->nested || model->words.empty() ||
                model->words.front() != "template") {
                continue;
            }
            auto text = std::string_view{source_.lines()[number - 1].text};
            text.remove_prefix(std::min(text.find_first_not_of(" \t"), text.size()));
            text.remove_prefix(std::string_view{"template"}.size());
            text.remove_prefix(std::min(text.find_first_not_of(" \t"), text.size()));
            if (text.empty() || text.front() == '<') continue;
            for (const auto& word : model->words) {
                auto& runs = instantiating[word];
                if (runs.empty() || runs.back() != run) runs.push_back(run);
            }
        }
    }
    for (std::size_t index = 0; index < definitions_.size() && !instantiating.empty(); ++index) {
        const auto* leaf = infos_[index].leaf;
        const auto found = instantiating.find(leaf->name);
        if (found == instantiating.end() || leaf->template_parameters.empty() ||
            (!is_type(*leaf) && leaf->kind != declaration_kind::function)) {
            continue;
        }
        for (const auto run : found->second) {
            if (pieces_[run].line > leaf->span.end.line) {
                add_edge(run, infos_[index].piece, binding_need::defined, true);
            }
        }
    }
}

auto piece_graph::index_definitions() -> void {
    for (std::size_t index = 0; index < definitions_.size(); ++index) {
        if (const auto* declaration = definitions_[index].declaration;
            defines_entity(index) && declaration->kind == declaration_kind::function &&
            (deduces_result_type(*declaration) || declaration->is_constexpr ||
             layout_.declared_at_definition.contains(declaration))) {
            deduced_.emplace(declaration->name, index);
            // A constructor is also named by its type.
            if (const auto found = layout_.constructed_types.find(declaration);
                found != layout_.constructed_types.end()) {
                deduced_.emplace(found->second->name, index);
            }
        }
    }
    for (std::size_t index = 0; index < definitions_.size(); ++index) {
        if (!defines_entity(index)) continue;
        const auto& defined = *definitions_[index].declaration;
        if (defined.kind == declaration_kind::object && defined.alias.empty()) objects_.push_back(index);
    }
    for (std::size_t index = 0; index < definitions_.size(); ++index) {
        if (!defines_entity(index)) continue;
        auto free_uses = std::set<std::string>{};
        for (const auto& binding : bindings_.of(definitions_[index].declaration->symbol)) {
            if (binding.name->use == name_use::qualifier) continue;
            const auto& text = binding.name->name;
            auto name = text.substr(text.rfind("::") == std::string::npos ? 0 : text.rfind("::") + 2);
            const auto use = binding.name->use;
            if (use != name_use::member && use != name_use::ufcs && use != name_use::maybe_ufcs) {
                free_uses.insert(std::move(name));
            }
            else if (!known_member_call(*binding.name)) infos_[index].member_names.insert(std::move(name));
        }
        for (const auto& name : free_uses) infos_[index].member_names.erase(name);
    }
    for (std::size_t index = 0; index < definitions_.size(); ++index) {
        if (defines_entity(index)) {
            infos_[index].operators = operator_needs_.targets(
                *definitions_[index].declaration, std::nullopt, &infos_[index].certain_operators);
        }
    }
    for (std::size_t index = 0; index < definitions_.size(); ++index) {
        if (!defines_entity(index)) continue;
        const auto& defined = *definitions_[index].declaration;
        if (defined.symbol != invalid_symbol) chunk_of_.emplace(defined.symbol, index);
        infos_[index].is_constant = defined.kind == declaration_kind::object &&
            (!defined.alias.empty() || layout_.declared_at_definition.contains(&defined));
    }
    for (const auto& [name, index] : deduced_) infos_[index].is_deduced = true;
    auto template_members = std::unordered_set<const ir_declaration*>{};
    for (std::size_t index = 0; index < definitions_.size(); ++index) {
        if (!defines_entity(index)) continue;
        const auto& defined = *definitions_[index].declaration;
        const auto* leaf = infos_[index].leaf;
        if (index == 0 || leaf != infos_[index - 1].leaf) add_template_members(*leaf, false, template_members);
        infos_[index].is_templated = !defined.template_parameters.empty() || is_function_template(defined) ||
            template_members.contains(&defined);
    }
    for (const auto& info : infos_) {
        for (const auto& name : info.operators.any_named) {
            if (!deduced_operators_.try_emplace(name).second) continue;
            for (const auto* function : scan_.operators().named(name)) {
                if (const auto found = chunk_of_.find(function->symbol);
                    found != chunk_of_.end() && infos_[found->second].is_deduced) {
                    deduced_operators_[name].push_back(found->second);
                }
            }
        }
    }
    for (std::size_t index = 0; index < definitions_.size(); ++index) {
        if (const auto* defined = definitions_[index].declaration;
            defines_entity(index) && layout_.placement.types_defined_late.contains(defined)) {
            late_chunk_.emplace(defined, index);
        }
    }
}

auto piece_graph::add_definition_edges() -> void {
    for (std::size_t index = 0; index < definitions_.size(); ++index) {
        if (!defines_entity(index)) continue;
        const auto& defined = *definitions_[index].declaration;
        auto waited = std::map<std::size_t, bool>{};
        bound_waits(index, defined, waited);
        // A type defined late waits as the members defined in it do.
        if (late_chunk_.contains(&defined)) {
            ir_detail::visit_declarations(defined.members, [&](const ir_declaration& member) {
                if (member.kind != declaration_kind::function ||
                    !is_defined_out_of_line(member, layout_.placement)) {
                    bound_waits(index, member, waited);
                }
            });
        }
        for (const auto [other, possible] : waited) add_definition_edge(index, other, possible);
    }
    for (std::size_t each = 1; each < objects_.size(); ++each) {
        add_edge(infos_[objects_[each]].piece, infos_[objects_[each - 1]].piece, std::nullopt);
    }
}

auto piece_graph::add_ufcs_objects() -> void {
    {
        // The pieces that declare the functions and using-declarations of each
        // name and namespace.
        auto declaring = std::map<std::pair<std::string, std::string>, std::vector<std::size_t>>{};
        for (std::size_t index = 0; index < pieces_.size(); ++index) {
            const auto* declaration = pieces_[index].declaration;
            if (declaration == nullptr || leaf_of_.at(declaration) != declaration) continue;
            if (declaration->kind == declaration_kind::function &&
                provider(*declaration, binding_need::declared) == index) {
                declaring[{declaration->name, qualified_space(pieces_[index].path, pieces_[index].path.size())}]
                    .push_back(index);
            }
            else if (declaration->kind == declaration_kind::using_declaration &&
                     find_piece(declaring_piece_, declaration) == index) {
                declaring[{using_declared_name(*declaration),
                           qualified_space(pieces_[index].path, pieces_[index].path.size())}]
                    .push_back(index);
            }
        }
        // The function expressions outside function bodies that each piece
        // holds, directly or through others, whose lambdas call the function
        // objects of the piece.
        for (std::size_t index = 0; index < pieces_.size(); ++index) {
            const auto& value = pieces_[index];
            if (value.declaration == nullptr) continue;
            const auto& text = value.is_definition() ? definitions_[value.chunk].text : value.text;
            auto pending = std::vector<const line_text*>{&text};
            while (!pending.empty()) {
                const auto* each = pending.back();
                pending.pop_back();
                for (const auto& piece : each->pieces()) {
                    for (const auto name : function_expressions_in(piece.text)) {
                        const auto* lambda = expressions_.named(name);
                        if (lambda == nullptr || !expressions_.outside_function_bodies(*lambda) ||
                            !lambda_pieces_.emplace(lambda->name, index).second) {
                            continue;
                        }
                        auto rendered = render_lambda(expressions_, std::string{name}, options_);
                        if (!rendered) continue;
                        pending.push_back(
                            &lambda_texts_.emplace(lambda->name, std::move(*rendered)).first->second.text);
                    }
                }
            }
        }
        for (const auto& [call, later] : object_calls_) {
            const auto& [index, callee] = call;
            const auto called = ufcs_objects_.called(place_of(pieces_[index]), callee);
            if (!called) continue;
            const auto [object, added] = ufcs_objects_.add(*called, pieces_.size());
            if (added) {
                const auto line = pieces_[index].line;
                const auto path = pieces_[index].path;
                // Made for the first declaration whose calls use it.
                const auto* user = pieces_[index].declaration;
                auto text = lowering_detail::tagged_text(
                    ufcs_objects_.declaration(*called),
                    user != nullptr ? generated_node(*user) : std::nullopt);
                auto value = output_piece{nullptr, path, std::move(text), line, line};
                value.ufcs_callee = callee;
                static_cast<void>(add_piece(std::move(value), {0, line, 0, 1}));
                for (auto size = std::size_t{0}; size <= path.size(); ++size) {
                    const auto functions = declaring.find({callee, qualified_space(path, size)});
                    if (functions == declaring.end()) continue;
                    // Only a function declared at its definition may itself
                    // call the object.
                    for (const auto function : functions->second) {
                        add_edge(object, function, binding_need::declared,
                                 pieces_[function].declaration->kind != declaration_kind::function ||
                                     deduces_result_type(*pieces_[function].declaration));
                    }
                }
            }
            for (const auto id : graph_.needs(index)) {
                if (const auto to = graph_.edge_at(id).to; !graph_.edge_at(id).removed && pieces_[to].is_run()) {
                    add_edge(object, to, std::nullopt, true);
                }
            }
            // It follows the run of a later line that declares what a call names.
            const auto run = std::ranges::upper_bound(runs_, later, {}, [&](std::size_t each) {
                return pieces_[each].line;
            });
            if (later != 0 && run != runs_.begin() && later <= pieces_[*std::prev(run)].end_line) {
                add_edge(object, *std::prev(run), std::nullopt, true);
            }
            add_edge(index, object, binding_need::declared);
        }
    }
}

// Functions defined together, since a cycle between their definitions was cut.
class piece_graph::definition_groups final {
public:
    explicit definition_groups(std::size_t size) : parent_(size) {
        std::iota(parent_.begin(), parent_.end(), std::size_t{0});
    }
    auto join(std::size_t left, std::size_t right) -> void {
        members_.push_back(left);
        members_.push_back(right);
        parent_[group_of(left)] = group_of(right);
    }
    [[nodiscard]] auto group_of(std::size_t node) -> std::size_t {
        while (parent_[node] != node) node = parent_[node] = parent_[parent_[node]];
        return node;
    }
    // The nodes joined, some more than once.
    [[nodiscard]] auto members() const -> const std::vector<std::size_t>& { return members_; }

private:
    std::vector<std::size_t> parent_;
    std::vector<std::size_t> members_;
};

auto piece_graph::split_cycle(std::span<const std::size_t> cycle, definition_groups& groups)
    -> bool {
    const auto in_cycle = std::unordered_set<std::size_t>(cycle.begin(), cycle.end());
    for (const auto node : cycle) {
        if (pieces_[node].is_operator_set()) continue;
        auto cut = std::vector<std::size_t>{};
        for (const auto id : graph_.needs(node)) {
            if (const auto& edge = graph_.edge_at(id); edge.soft && !edge.removed && in_cycle.contains(edge.to)) {
                cut.push_back(id);
            }
        }
        auto callees = std::vector<std::size_t>{};
        for (const auto id : cut) {
            const auto to = graph_.edge_at(id).to;
            graph_.remove_edge(id);
            if (!pieces_[to].is_operator_set()) {
                callees.push_back(to);
                continue;
            }
            const auto set_edges = graph_.needs(to);
            for (const auto each : set_edges) {
                const auto edge = graph_.edge_at(each);
                if (edge.removed) continue;
                if (edge.soft && in_cycle.contains(edge.to)) callees.push_back(edge.to);
                else add_edge(node, edge.to, edge.need, edge.soft);
            }
        }
        for (const auto to : callees) {
            const auto& callee = pieces_[to];
            if (!pieces_[node].is_definition() || !callee.is_definition() ||
                callee.declaration == nullptr ||
                callee.declaration->kind != declaration_kind::function) {
                continue;
            }
            add_edge(node, provider(*callee.declaration, binding_need::declared),
                     binding_need::declared);
            groups.join(node, to);
        }
        if (!cut.empty()) return true;
    }
    return false;
}

auto piece_graph::follow_groups(definition_groups& groups) -> void {
    // The pieces of each group that no other of it needs.
    auto needed = std::unordered_set<std::size_t>{};
    for (const auto node : groups.members()) {
        for (const auto id : graph_.needs(node)) {
            const auto& edge = graph_.edge_at(id);
            if (!edge.removed && edge.to != node && groups.group_of(edge.to) == groups.group_of(node)) {
                needed.insert(edge.to);
            }
        }
    }
    auto tops = std::unordered_map<std::size_t, std::vector<std::size_t>>{};
    auto seen = std::unordered_set<std::size_t>{};
    for (const auto node : groups.members()) {
        if (seen.insert(node).second && !needed.contains(node)) {
            tops[groups.group_of(node)].push_back(node);
        }
    }
    auto added = std::vector<std::pair<std::size_t, std::size_t>>{};
    for (const auto node : seen) {
        for (const auto id : graph_.needed_by(node)) {
            const auto& edge = graph_.edge_at(id);
            if (edge.removed || groups.group_of(edge.from) == groups.group_of(node)) continue;
            for (const auto top : tops[groups.group_of(node)]) added.emplace_back(edge.from, top);
        }
    }
    for (const auto& [from, to] : added) add_edge(from, to, binding_need::defined);
}

auto piece_graph::break_dependency_cycles() -> std::vector<edge_cycle> {
    auto groups = definition_groups{pieces_.size()};
    const auto split = [&](dependency_graph&, std::span<const dependency_graph::node_id> cycle) {
        return split_cycle(cycle, groups);
    };
    auto unbroken = break_cycles(graph_, split);
    if (groups.members().empty()) return unbroken;
    follow_groups(groups);
    auto more = break_cycles(graph_, split);
    unbroken.insert(unbroken.end(), more.begin(), more.end());
    return unbroken;
}

auto piece_graph::describe(std::size_t node) const -> std::string {
    const auto& value = pieces_[node];
    const auto line = " (line " + std::to_string(value.line) + ")";
    if (!value.ufcs_callee.empty()) return "the UFCS function object for '" + value.ufcs_callee + "'";
    if (value.is_operator_set()) return "the functions '" + value.operators + "'";
    if (value.declaration == nullptr) return "the Cpp1 code at line " + std::to_string(value.line);
    auto name = std::string{};
    for (const auto* space : value.path) name += space->name + "::";
    if (const auto leaf = leaf_of_.find(value.declaration);
        leaf != leaf_of_.end() && leaf->second != value.declaration) {
        name += leaf->second->name + "::";
    }
    return "'" + name + value.declaration->name + "'" + line;
}

auto piece_graph::report_cycles(const std::vector<edge_cycle>& cycles) -> void {
    auto reported = std::unordered_set<std::size_t>{};
    for (const auto& cycle : cycles) {
        if (cycle.empty() || std::ranges::any_of(cycle, [&](dependency_graph::edge_id id) {
                return reported.contains(graph_.edge_at(id).from);
            })) {
            continue;
        }
        for (const auto id : cycle) reported.insert(graph_.edge_at(id).from);
        auto message = "no declaration order: " + describe(graph_.edge_at(cycle.front()).from);
        // The fix for each kind of step, in the order of `need_names`, then a Cpp1 piece's.
        static constexpr const char* fixes[] = {
            "define one of them without naming the next", "hold one of them through a pointer, as std::unique_ptr",
            "declare the type of one of them instead of deducing it, or compute one without the other",
            "move the Cpp1 code"};
        auto used = std::array<bool, 4>{};
        for (const auto id : cycle) {
            static constexpr const char* need_names[] = {"declared", "complete", "defined"};
            const auto need = graph_.edge_at(id).need;
            used[need ? static_cast<std::size_t>(*need) : 3] = true;
            if (id != cycle.front()) message += ", which";
            message += need ? " needs " + describe(graph_.edge_at(id).to) + " " +
                                  need_names[static_cast<std::size_t>(*need)]
                            : " follows " + describe(graph_.edge_at(id).to);
        }
        message += " - break the cycle:";
        for (auto index = std::size_t{}, count = std::size_t{}; index < used.size(); ++index) {
            if (used[index]) message += std::string{count++ ? ", or " : " "} + fixes[index];
        }
        const auto& first = pieces_[graph_.edge_at(cycle.front()).from];
        const auto at = first.declaration != nullptr ? first.declaration->span
                                                     : source_span{{first.line, 1}, {first.line, 1}};
        cycle_errors_.push_back({"no-declaration-order", diagnostic_severity::error, at,
                                     std::move(message)});
    }
}

auto piece_graph::describe_type(std::size_t node, const ir_declaration& type) const -> std::string {
    auto name = type.name;
    for (auto outer = type_of_member_.find(&type); outer != type_of_member_.end();
         outer = type_of_member_.find(outer->second)) {
        name = outer->second->name + "::" + name;
    }
    for (auto at = pieces_[node].path.rbegin(); at != pieces_[node].path.rend(); ++at) {
        name = (*at)->name + "::" + name;
    }
    return "'" + name + "' (line " + std::to_string(type.span.begin.line) + ")";
}

auto piece_graph::report_held_types() -> void {
    // Each type that holds another or is held, in a piece, as a node.
    struct held_type final {
        std::size_t piece = 0;
        const ir_declaration* type = nullptr;
        std::vector<std::size_t> holds;
    };
    auto types = std::vector<held_type>{};
    auto ids = std::map<std::pair<std::size_t, const ir_declaration*>, std::size_t>{};
    const auto id_of = [&](std::size_t piece, const ir_declaration* type) {
        const auto [found, added] = ids.try_emplace({piece, type}, types.size());
        if (added) types.push_back({piece, type, {}});
        return found->second;
    };
    for (const auto& [piece, holder, held] : held_in_piece_) {
        const auto from = id_of(piece, holder);
        const auto to = id_of(piece, held);
        types[from].holds.push_back(to);
    }
    auto nodes = std::vector<std::size_t>(types.size());
    std::iota(nodes.begin(), nodes.end(), std::size_t{0});
    const auto components = strongly_connected_components(
        nodes.size(), nodes, [&](std::size_t node) { return types[node].holds; });
    for (const auto& members : components.members) {
        // From its earliest type, the outermost of those at one position.
        const auto first = std::ranges::min(members, {}, [&](std::size_t node) {
            const auto* type = types[node].type;
            return std::tuple{type->span.begin.line, type->span.begin.column,
                              type_of_member_.contains(type)};
        });
        // A shortest path from what `first` holds back to it.
        auto reached_by = std::unordered_map<std::size_t, std::size_t>{};
        auto queue = std::vector<std::size_t>{first};
        for (std::size_t next = 0; next < queue.size() && !reached_by.contains(first); ++next) {
            for (const auto held : types[queue[next]].holds) {
                if (components.component[held] == components.component[first] &&
                    reached_by.try_emplace(held, queue[next]).second && held != first) {
                    queue.push_back(held);
                }
            }
        }
        if (!reached_by.contains(first)) continue;
        auto cycle = std::vector<std::size_t>{first};
        for (auto at = reached_by.at(first); at != first; at = reached_by.at(at)) cycle.push_back(at);
        std::ranges::reverse(cycle.begin() + 1, cycle.end());
        cycle.push_back(first);
        const auto named = [&](std::size_t node) {
            return describe_type(types[node].piece, *types[node].type);
        };
        auto message = "no declaration order: " + named(first);
        for (std::size_t index = 1; index < cycle.size(); ++index) {
            message += std::string{index > 1 ? ", which" : ""} + " needs " + named(cycle[index]) +
                " complete";
        }
        message += " - hold one of them through a pointer, as std::unique_ptr";
        cycle_errors_.push_back({"no-declaration-order", diagnostic_severity::error,
                                     types[first].type->span, std::move(message)});
    }
}

auto piece_graph::add_piece(output_piece value, dependency_graph::key at) -> std::size_t {
    static_cast<void>(graph_.add_node(at));
    pieces_.push_back(std::move(value));
    return pieces_.size() - 1;
}

auto piece_graph::find_piece(const std::unordered_map<const ir_declaration*, std::size_t>& map,
                           const ir_declaration* value) -> std::size_t {
    const auto found = map.find(value);
    return found == map.end() ? dependency_graph::none : found->second;
}

auto piece_graph::add_definitions(const ir_declaration& leaf, const std::vector<const ir_declaration*>& path) -> void {
    const auto first = definitions_.size();
    if (is_type(leaf)) {
        if (layout_.placement.types_defined_late.contains(&leaf)) {
            definitions_.push_back({leaf.span.begin.line,
                                   forms_.definition(leaf,
                                                           nullptr, true),
                                   leaf.span.end.line, &leaf});
        }
        render_out_of_line_members(leaf, options_, definitions_);
    }
    else if ((leaf.kind == declaration_kind::function && !layout_.is_defined_in_place(leaf)) ||
             is_deferred_object(leaf) || layout_.constants_defined_late.contains(&leaf)) {
        auto text = line_text{};
        const auto first_declaration = leaf.kind == declaration_kind::function &&
            layout_.declared_at_definition.contains(&leaf);
        if (first_declaration) {
            text += render_named_return_struct(leaf, &context_, false, {}, returns_space_);
        }
        text.append(render_declaration(leaf, options_, {.first_declaration = first_declaration}));
        definitions_.push_back({leaf.span.begin.line, std::move(text), leaf.span.end.line, &leaf});
    }
    for (auto index = first; index < definitions_.size(); ++index) {
        infos_.push_back({.path = path, .leaf = &leaf});
    }
}

auto piece_graph::add_leaf(const ir_declaration& leaf, std::vector<const ir_declaration*>& path) -> void {
    if (is_namespace(leaf)) {
        path.push_back(&leaf);
        for (const auto& member : leaf.members) add_leaf(member, path);
        path.pop_back();
        return;
    }
    leaf_of_.emplace(&leaf, &leaf);
    ir_detail::visit_declarations(leaf.members, [&](const ir_declaration& member) {
        leaf_of_.emplace(&member, &leaf);
    });
    if (leaf.kind != declaration_kind::function) {
        auto name = std::string{};
        for (const auto* outer : path) name += outer->name + "::";
        auto& others = alternates_[name + leaf.name];
        others.push_back(&leaf);
        alternates_of_.emplace(&leaf, &others);
    }
    if (!early_.is_moved(leaf)) {
        if (auto text = forms_.definition(leaf); !text.empty()) {
            const auto index = add_piece({&leaf, path, std::move(text), leaf.span.begin.line,
                                          leaf.span.end.line},
                                         {0, leaf.span.begin.line, leaf.span.begin.column, 0});
            declaring_piece_.emplace(&leaf, index);
            ir_detail::visit_declarations(leaf.members, [&](const ir_declaration& member) {
                member_piece_.emplace(&member, index);
            });
        }
    }
    // Its nested types defined after the types they hold that need it.
    if (is_type(leaf)) {
        auto kind = std::uint32_t{0};
        for (const auto* nested : nested_types_defined_after(leaf, &context_,
                                                             &layout_.placement.nested_types_defined_late)) {
            if (!layout_.placement.nested_types_defined_late.contains(nested)) continue;
            auto value = output_piece{nested, path,
                render_nested_type_defined_late(leaf, *nested, options_),
                nested->span.begin.line, nested->span.end.line};
            value.enclosing = &leaf;
            const auto index = add_piece(std::move(value),
                                         {0, leaf.span.end.line, leaf.span.end.column, ++kind});
            member_piece_[nested] = index;
            ir_detail::visit_declarations(nested->members, [&](const ir_declaration& member) {
                member_piece_[&member] = index;
            });
        }
    }
    add_definitions(leaf, path);
}

auto piece_graph::add_edge(std::size_t from, std::size_t to, std::optional<binding_need> need,
                  bool weak) -> void {
    if (from == to || to == dependency_graph::none) return;
    graph_.add_edge(from, to, need, weak);
}

auto piece_graph::named_calls(const ir_declaration& declaration) const -> call_map {
    auto result = call_map{};
    for (auto& call : function_calls(scopes_, scan_.tokens_of(declaration))) {
        result.emplace(line_column(call.name), std::move(call));
    }
    return result;
}

// Whether the name `f` of a call `x.f(args)` calls a known function:
// `f(x, args)` when `x` visibly has no member `f`, else a member function
// `f` of `x`'s type.
auto piece_graph::known_member_call(const name_resolution& name) -> bool {
    return name.call.kind == call_kind::free ||
        (name.use == name_use::member && name.target != nullptr &&
         name.target->kind == scope_model::entry_kind::function);
}

// The call by name that `name` makes, of the calls `calls`: `f(args)`,
// and for a known member call `x.f(args)`, `f(x, args)` or the member's
// `args`; none for another use.
auto piece_graph::call_by(const name_resolution& name, const call_map& calls) const
        -> std::optional<function_call> {
    const auto found = calls.find(line_column(name.span.begin));
    if (found == calls.end() ||
        (found->second.receiver ? !known_member_call(name) : name.use != name_use::name)) {
        return std::nullopt;
    }
    auto call = found->second;
    if (call.receiver && name.call.kind == call_kind::free) {
        call.arguments.insert(call.arguments.begin(), *call.receiver);
    }
    return call;
}

// The overloads of the function `target` that `name` may call, of the
// calls `calls`: those `call_overloads` selects for its call, and all
// for another use.
auto piece_graph::called_overloads(const scope_model::entry& target, const name_resolution& name,
                          const call_map& calls) const -> std::vector<const scope_model::entry*> {
    const auto call = call_by(name, calls);
    if (!call || target.scope == scope_point::none) return scopes_.overloads(target);
    auto [found_set, added] = overload_sets_.try_emplace({target.scope, target.name});
    auto& set = found_set->second;
    if (added) {
        set.entries = scopes_.overloads(target);
        auto functions = std::vector<const ir_declaration*>{};
        for (std::size_t index = 0; index < set.entries.size(); ++index) {
            const auto found = declaration_of_.find(set.entries[index]->symbol);
            if (found != declaration_of_.end() && found->second->kind == declaration_kind::function) {
                functions.push_back(found->second);
                set.position.emplace(found->second, index);
            }
            else set.others.push_back(index);
        }
        set.index = scan_.overloads().index(functions);
    }
    // The entries that are not functions, and those selected, in order.
    auto positions = set.others;
    for (const auto* function : scan_.overloads().select(*call, set.index)) {
        positions.push_back(set.position.at(function));
    }
    std::ranges::sort(positions);
    auto result = std::vector<const scope_model::entry*>{};
    for (const auto index : positions) result.push_back(set.entries[index]);
    return result;
}

// The piece that a piece that needs `target` declared, complete or
// defined follows, if any. The types and the concepts and aliases emitted
// with them are declared already.
auto piece_graph::provider(const ir_declaration& target, binding_need need) const -> std::size_t {
    const auto leaf = leaf_of_.find(&target);
    if (leaf == leaf_of_.end()) return dependency_graph::none;
    const auto declaring = find_piece(declaring_piece_, &target);
    const auto defining = find_piece(defining_piece_, &target);
    const auto outer = [&] {
        const auto found = find_piece(declaring_piece_, leaf->second);
        return found != dependency_graph::none ? found : find_piece(defining_piece_, leaf->second);
    };
    if (leaf->second != &target) {
        if (need == binding_need::defined && defining != dependency_graph::none) return defining;
        // A nested type defined late is declared in its type.
        if (need == binding_need::declared && layout_.placement.nested_types_defined_late.contains(&target)) {
            return outer();
        }
        const auto found = find_piece(member_piece_, &target);
        return found != dependency_graph::none ? found : outer();
    }
    if (is_type(target)) {
        if (need == binding_need::declared && !early_.is_declared_at_definition(target)) {
            return dependency_graph::none;
        }
        return declaring != dependency_graph::none ? declaring : defining;
    }
    if (need == binding_need::defined && defining != dependency_graph::none) return defining;
    return declaring != dependency_graph::none ? declaring : defining;
}

// Whether `at` is in the trait that an `@impl` of `type` names.
static auto in_implemented_trait(const ir_declaration& type, source_position at) -> bool {
    return std::ranges::any_of(type.metafunctions, [&](const metafunction_use& use) {
        return use.name == "impl" && !use.arguments.empty() &&
            line_column(use.arguments.front().span.begin) <= line_column(at) &&
            line_column(at) < line_column(use.arguments.front().span.end);
    });
}

// The edges of piece `from` by the bindings of `value`: all of them, or
// only those of its declaration, which needs declared only what it names
// other than as a qualifier or in a default argument. With
// `declarations`, only those on pieces that are not definitions_. The calls
// of function objects among them are the piece's (`object_calls_`).
auto piece_graph::add_bound_edges(std::size_t from, const ir_declaration& value, bool all,
                         bool declarations) -> void {
    // A type alias needed complete needs complete the types it holds, and
    // a concept needs what it names.
    // Whether the binding being added is of a name a data member's type holds whole.
    auto holding = false;
    // Whether it is of a call in a default argument of a declaration, which
    // needs the function declared there.
    auto default_call = false;
    // The concepts and aliases being followed: one that leads back to itself adds nothing more.
    auto followed = chain<symbol_id>{};
    const auto add = [&](const auto& self, const scope_model::entry& entry, binding_need need,
                         bool possible = false) -> void {
        const auto found = declaration_of_.find(entry.symbol);
        if (found == declaration_of_.end()) return;
        const auto& target = *found->second;
        auto to = provider(target, need);
        if (to == from && holding && !possible && need == binding_need::complete && is_type(target)) {
            if (const auto holder = type_of_member_.find(&value); holder != type_of_member_.end()) {
                held_in_piece_.emplace_back(from, holder->second, &target);
            }
        }
        // A definition follows no definition by these edges (it waits for
        // constants, `bound_waits`), but needs declared a variable it needs
        // defined, as a contract group a constexpr function's check reads at
        // run time.
        if (to != dependency_graph::none && declarations && pieces_[to].is_definition() &&
            target.kind == declaration_kind::object && target.alias.empty()) {
            to = provider(target, binding_need::declared);
        }
        // A function's body that calls a function whose result type is
        // declared needs it defined only to evaluate it (a declaration's
        // default argument needs it declared), a call that may
        // select another overload may not need it, and a type held only
        // through a Cpp1 template may not be held whole (`possible`): these
        // are what a cycle loses first.
        if (to != dependency_graph::none && !(declarations && pieces_[to].is_definition())) {
            add_edge(from, to, need, possible || (value.kind == declaration_kind::function &&
                                                  target.kind == declaration_kind::function &&
                                                  !deduces_result_type(target) && !default_call));
        }
        // A piece needs each declaration of a name that the preprocessor
        // may choose.
        if (const auto found = alternates_of_.find(&target);
            found != alternates_of_.end() && found->second->size() > 1) {
            for (const auto* other : *found->second) {
                const auto next = other == &target ? dependency_graph::none : provider(*other, need);
                if (next != dependency_graph::none && !(declarations && pieces_[next].is_definition())) {
                    add_edge(from, next, need);
                }
            }
        }
        const auto step = chain<symbol_id>::step{followed, entry.symbol};
        if (!step.entered()) return;
        // What names a trait's concept, or a template for the types that
        // implement it, may need any implementation of the trait.
        if (const auto found = implementations_.find(target.trait);
            target.implementation == invalid_symbol && found != implementations_.end()) {
            for (const auto function : found->second) add_edge(from, function, binding_need::declared, true);
        }
        // Checking a constraint evaluates what its concept names.
        if (is_concept(target)) {
            for (const auto& binding : bindings_.of(target.symbol)) {
                if (binding.kind == binding_kind::declaration && binding.target != nullptr) {
                    self(self, *binding.target, binding.need);
                }
            }
            return;
        }
        if (need != binding_need::complete || target.kind != declaration_kind::type ||
            target.alias.empty()) {
            return;
        }
        // What it holds only softly is a need a cycle loses first.
        for (const auto* held : layout_.alias_held(target)) {
            self(self, *held, need, possible ||
                 std::ranges::all_of(bindings_.of(target.symbol), [&](const declaration_binding& binding) {
                     return binding.target != held || binding.held_softly;
                 }));
        }
    };
    // A template or function of an included header may need any
    // implementation of a header's trait.
    const auto add_header_implementations = [&](const scope_model::entry* target) {
        if (target == nullptr || !target->included ||
            !(target->is_template || target->kind == scope_model::entry_kind::function ||
              target->kind == scope_model::entry_kind::concept_declaration)) {
            return;
        }
        for (const auto function : header_implementations_) add_edge(from, function, binding_need::declared, true);
    };
    const auto calls = named_calls(value);
    // A function's definition holds no default argument.
    const auto definition = declarations && pieces_[from].declaration == &value &&
        value.kind == declaration_kind::function;
    // The types of its declaration that need what they name complete: the
    // struct of its named return values, which its declaration defines, and
    // the expressions and `decltype`s it holds.
    auto complete_spans = std::vector<source_span>{};
    const auto add_evaluated = [&](const auto& self, const type_id& type) -> void {
        if (type.kind == type_kind::decltype_of || type.kind == type_kind::expression) {
            complete_spans.push_back(type.span);
            return;
        }
        for (const auto& component : type.components) {
            for (const auto& argument : component.arguments) self(self, argument);
        }
        for (const auto& child : type.children) self(self, child);
    };
    if (!all) {
        add_evaluated(add_evaluated, value.type);
        for (const auto& parameter : value.parameters) add_evaluated(add_evaluated, parameter.type);
        for (const auto& named : value.named_returns) {
            if (value.named_returns.size() > 1) complete_spans.push_back(named.value.type.span);
            else add_evaluated(add_evaluated, named.value.type);
        }
        // A value template parameter's type and default value, and the
        // `requires` clause, are evaluated.
        const auto add_expression = [&](const parsed_expression& text) {
            const auto& tokens = text.tree().tokens;
            const auto first = tokens.empty() ? std::nullopt : text.position_of(0);
            const auto last = tokens.empty() ? std::nullopt : text.position_of(tokens.size() - 1);
            if (first && last) complete_spans.push_back({*first, {last->line, last->column + 1}});
        };
        for (const auto& parameter : value.template_parameters) {
            if (!parameter.is_type_parameter()) complete_spans.push_back(parameter.type.span);
            add_expression(parameter.default_value);
        }
        add_expression(value.requires_clause);
    }
    const auto in_complete_span = [&](source_position at) {
        return std::ranges::any_of(complete_spans, [&](const source_span& span) {
            return line_column(span.begin) <= line_column(at) && line_column(at) < line_column(span.end);
        });
    };
    for (const auto& binding : bindings_.of(value.symbol)) {
        if (!all && binding.piece != binding_piece::template_head &&
            binding.piece != binding_piece::signature && binding.piece != binding_piece::type) {
            continue;
        }
        // The trait an `@impl` names, which the checks after the type need.
        if (value.kind == declaration_kind::type && binding.piece == binding_piece::body &&
            binding.target != nullptr && has_metafunction(value, "impl") &&
            binding.target->kind == scope_model::entry_kind::concept_declaration) {
            continue;
        }
        if (binding.function_object &&
            !(definition && binding.piece == binding_piece::signature &&
              in_defaulted_parameter(value, binding.name->span.begin, expressions_, true))) {
            add_object_call(from, binding);
        }
        if (binding.kind != binding_kind::declaration || binding.target == nullptr) {
            add_header_implementations(binding.target);
            // A using-declaration or namespace alias here of what an included
            // header declares.
            if (binding.name->found != nullptr && binding.name->found != binding.target) {
                add(add, *binding.name->found, binding_need::declared, binding.held_softly);
            }
            continue;
        }
        default_call = false;
        holding = binding.piece == binding_piece::type && binding.held &&
            binding.name->use != name_use::qualifier && value.kind == declaration_kind::object &&
            value.scope == declaration_scope::type_scope && value.alias.empty() && !value.is_lazy;
        auto need = binding.need;
        // An argument of the trait an `@impl` names, `B` in `@impl<Into<B>>`.
        if (value.kind == declaration_kind::type && binding.piece == binding_piece::body &&
            in_implemented_trait(value, binding.name->span.begin)) {
            need = binding_need::declared;
        }
        if (!all && need == binding_need::complete &&
            binding.name->use != name_use::qualifier &&
            !(binding.piece == binding_piece::signature &&
              in_defaulted_parameter(value, binding.name->span.begin, expressions_)) &&
            !in_complete_span(binding.name->span.begin)) {
            need = binding_need::declared;
        }
        const auto& target = *binding.target;
        if (target.kind == scope_model::entry_kind::function) {
            const auto overloads = called_overloads(target, *binding.name, calls);
            // A call in a default argument or a data member's initializer needs
            // the types of its signature complete.
            const auto evaluated = binding.piece == binding_piece::signature
                ? !definition && in_defaulted_parameter(value, binding.name->span.begin, expressions_, true)
                : binding.piece == binding_piece::value && all &&
                    value.kind == declaration_kind::object &&
                    value.scope == declaration_scope::type_scope && value.alias.empty() && !value.is_lazy;
            default_call = evaluated && binding.piece == binding_piece::signature;
            for (const auto* overload : overloads) {
                add(add, *overload, need, overloads.size() > 1);
                if (!evaluated) continue;
                for (const auto& used : bindings_.of(overload->symbol)) {
                    if (used.piece == binding_piece::signature && used.kind == binding_kind::declaration &&
                        used.need == binding_need::complete && used.target != nullptr &&
                        used.target->kind == scope_model::entry_kind::type) {
                        add(add, *used.target, binding_need::complete, overloads.size() > 1);
                    }
                }
            }
        }
        else {
            add(add, target, need, binding.held_softly);
        }
        if (binding.name->found != nullptr && binding.name->found != binding.target) {
            add(add, *binding.name->found, need, binding.held_softly);
        }
    }
}

auto piece_graph::add_type_edges(std::size_t from, const ir_declaration& type, bool declarations) -> void {
    in_class_parts(type, [&](const ir_declaration& part, bool all) {
        add_bound_edges(from, part, all, declarations);
    });
}

auto piece_graph::in_class_parts(const ir_declaration& type,
                                 const std::function<void(const ir_declaration&, bool)>& visit) const -> void {
    visit(type, true);
    for (const auto& member : type.members) {
        if (layout_.placement.nested_types_defined_late.contains(&member)) continue;
        if (is_type(member)) {
            in_class_parts(member, visit);
            continue;
        }
        const auto out_of_line = is_defined_out_of_line(member, layout_.placement) ||
            member.is_lazy || (is_alias_defined_out_of_line(member, &context_) &&
                               !layout_.placement.aliases_defined_early.contains(&member));
        const auto bodiless = member.kind == declaration_kind::function && member.body.empty() &&
            !member.function_statements && member.cpp1_text.empty();
        visit(member, !out_of_line && !bodiless);
    }
}

auto piece_graph::add_object_call(std::size_t index, const declaration_binding& binding) -> void {
    auto space = std::string{};
    for (const auto* part : pieces_[index].path) space += (space.empty() ? "" : "::") + part->name;
    auto& last = object_calls_[{index, binding.name->name}];
    last = std::max(last, neighbors_.later_declaration(binding, pieces_[index].line, space));
}

// Whether a chunk defines a function or object, rather than a lazy member.
auto piece_graph::defines_entity(std::size_t index) const -> bool {
    const auto* defined = definitions_[index].declaration;
    return defined != nullptr &&
        !(defined->is_lazy && defined->scope == declaration_scope::type_scope);
}

auto piece_graph::chunk(const scope_model::entry* entry) const -> std::size_t {
    const auto found = entry == nullptr ? chunk_of_.end() : chunk_of_.find(entry->symbol);
    return found == chunk_of_.end() ? dependency_graph::none : found->second;
}

auto piece_graph::late_result_chunks(const scope_model::entry& entry) const
        -> const std::vector<std::size_t>& {
    const auto [found, added] = late_result_chunks_.try_emplace(entry.symbol);
    const auto declaration = declaration_of_.find(entry.symbol);
    if (!added || declaration == declaration_of_.end()) return found->second;
    const auto& value = *declaration->second;
    auto spans = std::vector<source_span>{value.type.span};
    for (const auto& named : value.named_returns) spans.push_back(named.value.type.span);
    for (const auto& binding : bindings_.of(value.symbol)) {
        const auto at = line_column(binding.name->span.begin);
        if (binding.kind != binding_kind::declaration || binding.target == nullptr ||
            !(value.kind == declaration_kind::object
                  ? binding.piece == binding_piece::type
                  : binding.piece == binding_piece::signature &&
                        std::ranges::any_of(spans, [&](const source_span& span) {
                            return line_column(span.begin) <= at && at < line_column(span.end);
                        }))) {
            continue;
        }
        const auto late = layout_.late_type_of.find(binding.target->symbol);
        if (late != layout_.late_type_of.end() && late->second->symbol == binding.target->symbol &&
            std::ranges::find(found->second, late_chunk_.at(late->second)) == found->second.end()) {
            found->second.push_back(late_chunk_.at(late->second));
        }
    }
    return found->second;
}

// What a definition with bindings, by those of `defined`, waits for:
// the constants and the deduced functions, with their overloads, that its names bind to; for a type it names,
// what its template head names and, for an object, its deduced
// constructors; what the type aliases it names name; the types
// defined late that it names, but as only declared, and those whose
// members it names, or that the result type of a function it calls or the
// declared type of an object it names names; and by name, the deduced functions a call may
// find that lookup does not show. Its uses of its own name, as a
// recursive call, are bound and wait so too.
auto piece_graph::bound_waits(std::size_t index, const ir_declaration& defined,
                     std::map<std::size_t, bool>& waited) const -> void {
    const auto calls = named_calls(defined);
    // The deduced functions of `candidates` that `call` may call, all
    // without one; with `whole`, the candidates are the overload set its
    // name finds.
    const auto called = [&](std::vector<const ir_declaration*> candidates,
                            const std::optional<function_call>& call, bool whole) {
        if (!call) return candidates;
        return whole ? scan_.overloads().select(*call, std::move(candidates))
                     : scan_.overloads().viable(*call, std::move(candidates));
    };
    // A wait that a call needs only if it selects that overload is possible.
    const auto add = [&](std::size_t other, bool possible = false) {
        if (other == dependency_graph::none || other == index) return;
        if (const auto [found, added] = waited.emplace(other, possible); !added && !possible) {
            found->second = false;
        }
    };
    for (const auto& binding : bindings_.of(defined.symbol)) {
        if (binding.target == nullptr) continue;
        const auto found = layout_.late_type_of.find(binding.target->symbol);
        if (found != layout_.late_type_of.end() &&
            (binding.need != binding_need::declared ||
             binding.target->symbol != found->second->symbol)) {
            add(late_chunk_.at(found->second));
        }
        // What a call returns, or an object or data member holds, may be a
        // deduced local's type or the operand of a member access.
        using kind = scope_model::entry_kind;
        if (binding.kind != binding_kind::declaration ||
            (binding.target->kind != kind::function && binding.target->kind != kind::object)) {
            continue;
        }
        const auto overloads = binding.target->kind == kind::function
            ? called_overloads(*binding.target, *binding.name, calls)
            : std::vector<const scope_model::entry*>{binding.target};
        for (const auto* overload : overloads) {
            for (const auto other : late_result_chunks(*overload)) add(other, overloads.size() > 1);
        }
    }
    const auto wait_function = [&](const scope_model::entry& function,
                                   const name_resolution* name) {
        const auto overloads = name == nullptr ? scopes_.overloads(function)
                                               : called_overloads(function, *name, calls);
        for (const auto* overload : overloads) {
            if (const auto other = chunk(overload);
                other != dependency_graph::none && infos_[other].is_deduced) {
                add(other, overloads.size() > 1);
            }
        }
    };
    const auto wait_constructors = [&](const scope_model::entry& type) {
        const auto* named = scopes_.aliased(type);
        if (defined.kind != declaration_kind::object || named == nullptr ||
            named->inner == scope_point::none) {
            return;
        }
        for (const auto* constructor : scopes_.declared(named->inner, "operator=")) {
            if (const auto other = chunk(constructor);
                other != dependency_graph::none && infos_[other].is_deduced) {
                add(other);
            }
        }
    };
    const auto wait_entry = [&](const scope_model::entry& target, bool constants_,
                                const name_resolution* name = nullptr) {
        using kind = scope_model::entry_kind;
        if (target.kind == kind::function) wait_function(target, name);
        else if (target.kind == kind::type) wait_constructors(target);
        else if (target.kind == kind::object && constants_) {
            if (const auto other = chunk(&target);
                other != dependency_graph::none && infos_[other].is_constant) {
                add(other);
            }
        }
    };
    // The deduced functions a call by `name` may find that its lookup
    // does not show: through argument-dependent lookup, which only
    // finds namespace-scope functions with parameters for arguments
    // that associate namespaces, or, for all, as a member or through a
    // name lookup does not resolve.
    const auto wait_named = [&](std::string_view name, bool all,
                                const std::optional<function_call>& call = std::nullopt) {
        auto candidates = std::vector<const ir_declaration*>{};
        auto indexes = std::unordered_map<const ir_declaration*, std::size_t>{};
        for (auto [entry, last] = deduced_.equal_range(std::string{name}); entry != last;
             ++entry) {
            const auto& function = *definitions_[entry->second].declaration;
            if (all || (function.scope != declaration_scope::type_scope &&
                        !function.parameters.empty())) {
                candidates.push_back(&function);
                indexes.emplace(&function, entry->second);
            }
        }
        if (!all && call && !call->associates()) return;
        candidates = called(std::move(candidates), call, false);
        for (const auto* function : candidates) add(indexes.at(function), true);
    };
    // Whether the known member call of `name` calls `f(x, args)` or a
    // member that its arguments select, so that no other function of its
    // name need be waited for.
    const auto calls_known = [&](const name_resolution& name) {
        return known_member_call(name) &&
            (name.call.kind == call_kind::free ||
             !called_overloads(*name.target, name, calls).empty());
    };
    const auto wait_binding = [&](const declaration_binding& binding) {
        const auto use = binding.name->use;
        if (use == name_use::qualifier) return;
        const auto& text = binding.name->name;
        const auto qualified = text.find("::") != std::string::npos;
        const auto name = std::string_view{text}.substr(qualified ? text.rfind("::") + 2 : 0);
        const auto member = use == name_use::member || use == name_use::ufcs ||
            use == name_use::maybe_ufcs;
        if (member && !calls_known(*binding.name)) wait_named(name, true);
        if ((!member || binding.name->call.kind == call_kind::free) && !qualified &&
            binding.kind != binding_kind::local) {
            wait_named(name, binding.kind != binding_kind::declaration,
                       call_by(*binding.name, calls));
        }
        if (binding.kind != binding_kind::declaration || binding.target == nullptr) return;
        const auto& target = *binding.target;
        wait_entry(target, true, binding.name);
        if (target.kind != scope_model::entry_kind::type) return;
        for (const auto& inner : bindings_.of(target.symbol)) {
            if (inner.piece == binding_piece::template_head &&
                inner.kind == binding_kind::declaration && inner.target != nullptr) {
                wait_entry(*inner.target, true);
            }
        }
        auto seen = std::set<const scope_model::entry*>{};
        for (auto pending = std::vector<const scope_model::entry*>{&target}; !pending.empty();) {
            const auto* alias = pending.back();
            pending.pop_back();
            if (alias->alias.empty() || !seen.insert(alias).second) continue;
            for (const auto& inner : bindings_.of(alias->symbol)) {
                if (inner.kind != binding_kind::declaration || inner.target == nullptr) continue;
                wait_entry(*inner.target, false);
                pending.push_back(inner.target);
            }
        }
    };
    for (const auto& binding : bindings_.of(defined.symbol)) wait_binding(binding);
    // A function's calls of its own name may call its other overloads.
    for (const auto& binding : bindings_.uses_of_itself(defined.symbol)) wait_binding(binding);
    for (const auto* function : infos_[index].operators.functions) {
        if (const auto found = chunk_of_.find(function->symbol);
            found != chunk_of_.end() && infos_[found->second].is_deduced) {
            add(found->second, !infos_[index].certain_operators.contains(function));
        }
    }
    for (const auto& name : infos_[index].operators.any_named) {
        for (const auto other : deduced_operators_.at(name)) add(other, true);
    }
}

// Each definition follows the constants and deduced functions it names,
// and an object the object before it. A call of a function that needs it
// only declared, as a member call `x.f()`, which may call a member
// rather than `f`, a call of one whose result type is declared, or a
// call that may select another overload, is what a cycle loses first, as is
// any call from a function template, whose body is instantiated where it is
// used.
auto piece_graph::add_definition_edge(std::size_t index, std::size_t other, bool possible) -> void {
    const auto& defined = *definitions_[other].declaration;
    add_edge(infos_[index].piece, infos_[other].piece, binding_need::defined,
             defined.kind == declaration_kind::function &&
                 (infos_[index].is_templated ||
                  ((possible || infos_[index].member_names.contains(defined.name) ||
                    !deduces_result_type(defined)) &&
                   !infos_[index].certain_operators.contains(&defined))));
}

auto piece_graph::place_of(const output_piece& value) const -> piece_place {
    const auto leaf = leaf_of_.find(value.declaration);
    return {leaf != leaf_of_.end() ? leaf->second : value.declaration, value.path, value.line};
}

auto piece_graph::call_ufcs_objects(const output_piece& value, line_text& text) const -> void {
    if (value.declaration != nullptr) ufcs_objects_.call_objects(place_of(value), text);
}

auto piece_graph::take_text(std::size_t node) -> line_text {
    auto& value = pieces_[node];
    auto text = std::move(value.is_definition() ? definitions_[value.chunk].text : value.text);
    // A type's text depends on the declaration it moves ahead of.
    const auto* ahead_of = pieces_[order_.placed_by[node]].declaration;
    if (placed_at(node) < key_of(node) && value.declaration != nullptr && is_type(*value.declaration) &&
        !value.is_definition() && value.enclosing == nullptr && ahead_of != nullptr) {
        text = forms_.definition(*value.declaration, ahead_of);
    }
    call_ufcs_objects(value, text);
    return text;
}

}
