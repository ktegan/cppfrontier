#include "layout.hpp"

#include <algorithm>
#include <cctype>
#include <limits>

#include "cpp1_text.hpp"
#include "generated_members.hpp"
#include "ir_walk.hpp"
#include "lowering.hpp"

namespace cppfrontier {

namespace {

// The words of Cpp2 and a metafunction's name, which an `#include` or import
// does not declare for Cpp2 code.
auto is_cpp2_word(std::string_view name) -> bool {
    static const auto words = std::set<std::string_view>{
        "in", "in_ref", "copy", "inout", "out", "move", "forward", "forward_ref",
        "implicit", "virtual", "override", "final", "that", "type", "pre", "post",
        "assert", "is", "as", "inspect", "next", "unique", "shared", "_"};
    return words.contains(name);
}

// The last part of a name, `c` of `a::b::c`.
auto last_part(std::string_view name) -> std::string_view {
    const auto separator = name.rfind("::");
    return separator == std::string_view::npos ? name : name.substr(separator + 2);
}

// Whether `binding` is in the declaration of `value` as its definition
// elsewhere repeats it: a namespace function's template head or signature, or
// a deferred object's type.
auto in_declaration(const ir_declaration& value, const declaration_binding& binding) -> bool {
    if (value.kind == declaration_kind::function) {
        return value.scope != declaration_scope::type_scope &&
            (binding.piece == binding_piece::template_head || binding.piece == binding_piece::signature);
    }
    return is_deferred_object(value) && binding.piece == binding_piece::type;
}

// Where in the template head of `declaration` the use at `at` is.
enum class head_part : std::uint8_t { other, default_type, default_value };
auto head_part_of(const ir_declaration& declaration, source_position at) -> head_part {
    const auto where = line_column(at);
    for (const auto& parameter : declaration.template_parameters) {
        const auto& type = parameter.default_type;
        if (!type.empty() && line_column(type.span.begin) <= where && where <= line_column(type.span.end)) {
            return head_part::default_type;
        }
        const auto& tokens = parameter.default_value.tree().tokens;
        if (tokens.empty()) continue;
        const auto first = parameter.default_value.position_of(0);
        const auto last = parameter.default_value.position_of(tokens.size() - 1);
        if (first && last && line_column(*first) <= where && where <= line_column(*last)) {
            return head_part::default_value;
        }
    }
    return head_part::other;
}

// Whether the use at `at` is the operand of a `sizeof` or `alignof` in `text`.
auto is_size_operand(const parsed_expression& text, source_position at) -> bool {
    const auto& tokens = text.tree().tokens;
    for (std::size_t index = 0; index + 2 < tokens.size(); ++index) {
        if ((tokens[index].text == "sizeof" || tokens[index].text == "alignof") &&
            tokens[index + 1].text == "(" && tokens[index + 2].kind == expression_token_kind::identifier) {
            const auto position = text.position_of(index + 2);
            if (position && line_column(*position) == line_column(at)) return true;
        }
    }
    return false;
}

// Whether a use in `declaration`, or only in its template head, calls a UFCS
// function object (`declaration_binding::function_object`), which the
// dependency graph orders.
auto calls_ufcs_object(const declaration_bindings& bindings, const ir_declaration& declaration,
                       bool head = false) -> bool {
    return std::ranges::any_of(bindings.of(declaration.symbol), [&](const declaration_binding& binding) {
        return binding.function_object && (!head || binding.piece == binding_piece::template_head);
    });
}

}

auto cpp1_declared_names(const cpp1_model& cpp1) -> std::set<std::string> {
    auto result = std::set<std::string>{};
    for (const auto& declaration : cpp1.declarations) {
        if (declaration.kind != cpp1_model::declaration_kind::function &&
            declaration.kind != cpp1_model::declaration_kind::object) {
            result.insert(declaration.name);
        }
    }
    return result;
}

declaration_scan::declaration_scan(const ir_program& program, const scope_model& scopes,
                                   const token_list& tokens)
    : scopes_{scopes}, operators_{program, scopes}, overloads_{program, scopes} {
    // The identifier tokens by position, for the names in a declaration's text.
    for (const auto& value : tokens) {
        if (value.kind == token_kind::identifier) identifiers_.push_back(&value);
    }
    std::stable_sort(identifiers_.begin(), identifiers_.end(),
        [&](const auto* left, const auto* right) {
            return line_column(left->span.begin) < line_column(right->span.begin);
        });
    for (const auto& value : tokens) source_tokens_.push_back(&value);
    std::stable_sort(source_tokens_.begin(), source_tokens_.end(),
        [&](const auto* left, const auto* right) {
            return line_column(left->span.begin) < line_column(right->span.begin);
        });
}

auto declaration_scan::end_of(const ir_declaration& declaration) const -> source_order {
    return line_column(declaration.is_generated ? declaration.span.begin : declaration.span.end);
}

auto declaration_scan::tokens_of(const ir_declaration& declaration, std::optional<source_span> within) const
    -> std::span<const token* const> {
    const auto first = std::lower_bound(source_tokens_.begin(), source_tokens_.end(),
        line_column(within ? within->begin : declaration.span.begin),
        [&](const auto* value, const auto& position) { return line_column(value->span.begin) < position; });
    const auto end = within ? line_column(within->end) : end_of(declaration);
    auto last = first;
    while (last != source_tokens_.end() && line_column((*last)->span.begin) <= end) ++last;
    return {first, last};
}

auto declaration_scan::called_operators(const ir_declaration& declaration) const -> std::set<std::string> {
    auto result = std::set<std::string>{};
    for (auto& call : operator_calls(scopes_, tokens_of(declaration))) result.insert(std::move(call.name));
    return result;
}

auto declaration_scan::operator_targets(const ir_declaration& declaration,
                                        std::optional<source_span> within,
                                        std::unordered_set<const ir_declaration*>* certain) const
    -> operator_callees {
    auto result = operator_callees{};
    auto seen = std::unordered_set<const ir_declaration*>{};
    for (const auto& call : operator_calls(scopes_, tokens_of(declaration, within))) {
        if (operators_.calls_any(call) && operators_.named(call.name).size() > 1) {
            result.any_named.insert(call.name);
            continue;
        }
        const auto candidates = operators_.candidates(call);
        for (const auto* function : candidates) {
            if (function != &declaration && seen.insert(function).second) result.functions.push_back(function);
        }
        if (certain != nullptr && call.known && candidates.size() == 1) {
            certain->insert(candidates.front());
        }
    }
    return result;
}


cpp1_neighbors::cpp1_neighbors(const cpp1_model& cpp1, const source_text& source,
                               const scope_model& scopes, const declaration_bindings& bindings,
                               const declaration_scan& scan, const ir_program& program,
                               std::uint32_t first_line)
    : cpp1_{cpp1}, source_{source}, scopes_{scopes}, bindings_{bindings}, scan_{scan},
      first_line_{first_line} {
    for (const auto& [word, lines] : cpp1_.words) {
        const auto after = std::ranges::upper_bound(lines, first_line_);
        if (after != lines.end()) words_.emplace(word, std::vector<std::uint32_t>(after, lines.end()));
    }
    for (const auto& line : cpp1_.lines) {
        if (line.number <= first_line_) continue;
        lines_.push_back(line.number);
        if (line.opaque) include_lines_.push_back(line.number);
    }
    for (const auto& [name, lines] : cpp1_.operators) {
        if (lines.back() > first_line_) operator_lines_.emplace(name, lines.back());
    }
    ir_detail::visit_declarations(ir_detail::emitted_declarations{program}, [&](const ir_declaration& declaration) {
        cpp2_names_.insert(declaration.kind == declaration_kind::using_declaration
            ? using_declared_name(declaration) : declaration.name);
    });
    for (const auto& [line, name] : cpp1_.macro_lines) {
        if (name.empty()) include_directives_.push_back(line);
        else macro_changes_[name].push_back(line);
    }
    for (const auto& value : cpp1_.declarations) {
        if (value.at_namespace_scope && value.space.empty() &&
            value.kind != cpp1_model::declaration_kind::function &&
            value.kind != cpp1_model::declaration_kind::namespace_node &&
            value.kind != cpp1_model::declaration_kind::using_name) {
            closed_lines_[value.name].push_back(value.line);
        }
    }
    for (const auto& [line, name] : cpp1_.macro_lines) {
        const auto* text = cpp1_.line_at(line);
        if (!name.empty() && text != nullptr && text->directive == "define") {
            later_declared_[name].emplace_back(line, std::string_view{});
        }
    }
    for (const auto& declared : cpp1_.declarations) {
        if (declared.at_namespace_scope) {
            later_declared_[declared.name].emplace_back(declared.line, declared.space);
        }
    }
    // A Cpp1 line outside braces that names a macro may declare each word it
    // holds through it, `foo` of `DECLARE_FOO;` or `Made` of `MAKE(Made);`.
    for (const auto& line : cpp1_.lines) {
        if (line.number <= first_line_ || line.nested || line.category != source_category::cpp1 ||
            std::ranges::none_of(line.words, [&](const std::string& word) { return cpp1_.macros.contains(word); })) {
            continue;
        }
        auto held = std::set<std::string_view>{};
        for (auto pending = std::vector<std::string_view>(line.words.begin(), line.words.end());
             !pending.empty();) {
            const auto word = pending.back();
            pending.pop_back();
            if (!held.insert(word).second) continue;
            const auto macro = cpp1_.macros.find(word);
            if (macro == cpp1_.macros.end()) {
                later_declared_[word].emplace_back(line.number, std::string_view{});
                continue;
            }
            pending.insert(pending.end(), macro->second.words.begin(), macro->second.words.end());
        }
    }
    for (auto& [name, lines] : later_declared_) std::ranges::sort(lines);
    // The first uses of aliases, using-declarations and using-directives.
    const auto first_part = [](std::string_view name) {
        if (name.starts_with("::")) name.remove_prefix(2);
        return name.substr(0, name.find("::"));
    };
    first_unbound_use_ = std::numeric_limits<std::uint32_t>::max();
    for (const auto& line : cpp1_.lines) {
        if (line.category == source_category::cpp1 && line.directive.empty() && !line.words.empty()) {
            first_unbound_use_ = line.number;
            break;
        }
    }
    ir_detail::visit_declarations(ir_detail::emitted_declarations{program}, [&](const ir_declaration& declaration) {
        for (const auto& binding : bindings_.of(declaration.symbol)) {
            const auto line = binding.name->span.begin.line != 0 ? binding.name->span.begin.line
                                                                 : declaration.span.begin.line;
            const auto in_body = binding.piece == binding_piece::body || binding.piece == binding_piece::value;
            using kind = scope_model::entry_kind;
            if (const auto* found = binding.name->found;
                found != nullptr && (found->kind == kind::using_name ||
                                     (found->kind == kind::namespace_node && !found->target.empty()))) {
                if (in_body) body_uses_[found->symbol].push_back({line, &declaration});
                else if (const auto [first, added] = first_uses_.try_emplace(found->symbol, line); !added) {
                    first->second = std::min(first->second, line);
                }
            }
            const auto part = first_part(binding.name->name);
            if ((binding.kind == binding_kind::maybe_cpp1 || binding.kind == binding_kind::unresolved) &&
                (binding.name->use == name_use::name || binding.name->use == name_use::qualifier) &&
                part != "std" && !is_cpp1_reserved_name(part) && !is_fundamental_type_keyword(part)) {
                if (in_body) unbound_body_uses_.push_back({line, &declaration});
                else first_unbound_use_ = std::min(first_unbound_use_, line);
            }
        }
    });
    const auto by_line = [](const body_use& use) { return use.line; };
    for (auto& [symbol, uses] : body_uses_) std::ranges::stable_sort(uses, {}, by_line);
    std::ranges::stable_sort(unbound_body_uses_, {}, by_line);
}

auto cpp1_neighbors::std_include_before_use(
    const ir_declaration& declaration,
    const std::function<bool(const ir_declaration&)>& apart) const -> std::uint32_t {
    const auto directive = declaration.kind == declaration_kind::using_declaration &&
        using_declared_name(declaration) == "_";
    if (!(declaration.kind == declaration_kind::namespace_node && !declaration.alias.empty()) &&
        declaration.kind != declaration_kind::using_declaration) {
        return 0;
    }
    const auto names_std = std::ranges::any_of(bindings_.of(declaration.symbol), [](const declaration_binding& binding) {
        auto name = std::string_view{binding.name->name};
        if (name.starts_with("::")) name.remove_prefix(2);
        return (binding.kind == binding_kind::maybe_cpp1 || binding.kind == binding_kind::unresolved) &&
            name.starts_with("std::");
    });
    if (!names_std) return 0;
    // The first of `uses` before `use` not emitted apart, or `use`.
    const auto first_of = [&](std::uint32_t use, const std::vector<body_use>& uses) {
        for (const auto& [line, user] : uses) {
            if (line >= use) break;
            if (!apart || !apart(*user)) return line;
        }
        return use;
    };
    auto use = std::numeric_limits<std::uint32_t>::max();
    if (directive) {
        use = first_of(first_unbound_use_, unbound_body_uses_);
    }
    else {
        if (const auto found = first_uses_.find(declaration.symbol); found != first_uses_.end()) {
            use = found->second;
        }
        if (const auto found = body_uses_.find(declaration.symbol); found != body_uses_.end()) {
            use = first_of(use, found->second);
        }
        const auto name = declaration.kind == declaration_kind::using_declaration
            ? using_declared_name(declaration) : declaration.name;
        if (const auto word = cpp1_.words.find(name); word != cpp1_.words.end() && !word->second.empty()) {
            use = std::min(use, word->second.front());
        }
    }
    const auto line = declaration.span.begin.line;
    const auto last = std::ranges::lower_bound(include_lines_, use);
    return last != include_lines_.begin() && *std::prev(last) > line ? *std::prev(last) : 0;
}

auto cpp1_neighbors::later_declaration(const declaration_binding& binding, std::uint32_t line,
                                       std::string_view space) const -> std::uint32_t {
    if (binding.kind != binding_kind::maybe_cpp1 && binding.kind != binding_kind::cpp1) return 0;
    // A header's declaration, also a namespace that qualifies a name, is
    // declared by its `#include` line.
    if (binding.kind == binding_kind::cpp1 && binding.target->included &&
        (binding.name->use != name_use::member || binding.function_object)) {
        return binding.cpp1_line > line ? binding.cpp1_line : 0;
    }
    if (binding.name->use != name_use::name && !binding.function_object) return 0;
    auto part = std::string_view{binding.name->name};
    const auto rooted = part.starts_with("::");
    if (rooted) part.remove_prefix(2);
    part = part.substr(0, part.find("::"));
    const auto word = words_.find(part);
    const auto declared = later_declared_.find(part);
    if (word == words_.end() || declared == later_declared_.end()) return 0;
    // A line before it holds the word, other than a `#define` of another
    // macro, whose definition declares nothing there.
    for (const auto number : word->second) {
        if (number > line) break;
        const auto macro = cpp1_.macro_lines.find(number);
        const auto* text = cpp1_.line_at(number);
        if (!(macro != cpp1_.macro_lines.end() && macro->second != part && text != nullptr &&
              text->directive == "define")) {
            return 0;
        }
    }
    // The last of them, after which lookup finds what it does at the end of
    // the file, as one in its own namespace.
    auto last = std::uint32_t{0};
    for (const auto& [at, within] : declared->second) {
        if (at > line && (within.empty() || (!rooted && space == within) ||
                          (!rooted && space.starts_with(std::string{within} + "::")))) {
            last = at;
        }
    }
    return last;
}

auto cpp1_neighbors::names_later_declaration(const ir_declaration& declaration,
    const std::vector<const ir_declaration*>& path) const -> bool {
    auto space = std::string{};
    for (const auto* part : path) space += (space.empty() ? "" : "::") + part->name;
    return std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
        return later_declaration(binding, declaration.span.begin.line, space) != 0;
    });
}

auto cpp1_neighbors::add_macro_words(std::set<std::string>& names) const -> void {
    for (auto pending = std::vector<std::string>(names.begin(), names.end());
         !pending.empty();) {
        const auto macro = cpp1_.macros.find(pending.back());
        pending.pop_back();
        if (macro == cpp1_.macros.end()) continue;
        for (const auto& word : macro->second.words) {
            if (names.insert(word).second) pending.push_back(word);
        }
    }
}

auto cpp1_neighbors::directive_names_cpp1(const ir_declaration& directive) const -> bool {
    const auto line = directive.span.begin.line;
    return std::ranges::any_of(bindings_.of(directive.symbol), [&](const declaration_binding& binding) {
        if (binding.name->use != name_use::qualifier ||
            (binding.kind != binding_kind::cpp1 && binding.kind != binding_kind::maybe_cpp1 &&
             binding.kind != binding_kind::unresolved)) {
            return false;
        }
        auto name = last_part(binding.name->name);
        if (constexpr auto escape = std::string_view{"__identifier__"};
            name.starts_with(escape) && name.size() > escape.size()) {
            name.remove_prefix(escape.size());
        }
        return words_.contains(name) ||
            (binding.kind == binding_kind::cpp1 && binding.target->included &&
             binding.cpp1_line > first_line_) ||
            (!is_cpp1_reserved_name(name) && !include_lines_.empty() && line > include_lines_.front());
    }) || std_include_before_use(directive, [](const ir_declaration& user) {
        return user.kind == declaration_kind::function;
    }) != 0;
}

auto cpp1_neighbors::binds_cpp1(const ir_declaration& declaration, const auto& in_piece) const
    -> bool {
    const auto line = declaration.span.begin.line;
    return std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
        if (!in_piece(binding) || binding.name->use == name_use::member ||
            (binding.kind != binding_kind::cpp1 && binding.kind != binding_kind::maybe_cpp1 &&
             binding.kind != binding_kind::unresolved)) {
            return false;
        }
        auto name = std::string_view{binding.name->name};
        if (name.starts_with("::")) name.remove_prefix(2);
        name = name.substr(0, name.find("::"));
        if (is_cpp1_reserved_name(name) || is_fundamental_type_keyword(name)) return false;
        const auto word = words_.find(name);
        return (!include_lines_.empty() && line > include_lines_.front()) ||
            (name != "std" && word != words_.end() && word->second.front() < line);
    });
}

auto cpp1_neighbors::chain_of(std::uint32_t line) const -> const std::vector<std::size_t>& {
    return cpp1_.regions.chains[cpp1_.regions.line_chains[line - 1]];
}

auto cpp1_neighbors::crosses_directive(std::uint32_t from, std::uint32_t to) const -> bool {
    for (auto line = std::ranges::lower_bound(cpp1_.pragmas, from); line != cpp1_.pragmas.end() && *line < to;
         ++line) {
        if (!cpp1_.regions.excludes(*line, to)) return true;
    }
    // Whether a line from `first` to before `last` that line `at` may be
    // compiled with may change the conditions of the regions `chain` holds
    // from index `shared` on: an `#include`, or a `#define` or `#undef` of
    // a word of the directives that enter them other than `defined`, or of
    // a macro they name.
    const auto changes = [&](const std::vector<std::size_t>& chain, std::size_t shared,
                             std::uint32_t first, std::uint32_t last, std::uint32_t at) {
        auto words = std::set<std::string>{};
        for (auto index = shared; index < chain.size(); ++index) {
            for (const auto opening : cpp1_.regions.opening(chain[index])) {
                for (auto line = opening;; ++line) {
                    if (const auto* value = cpp1_.line_at(line)) {
                        words.insert(value->words.begin() + (line == opening ? 1 : 0),
                                     value->words.end());
                    }
                    if (!continues_line(source_, line)) break;
                }
            }
        }
        add_macro_words(words);
        words.erase("defined");
        const auto changed = [&](const std::vector<std::uint32_t>& lines) {
            for (auto line = std::ranges::lower_bound(lines, first); line != lines.end() && *line < last;
                 ++line) {
                if (!cpp1_.regions.excludes(*line, at)) return true;
            }
            return false;
        };
        return !words.empty() &&
            (changed(include_directives_) || std::ranges::any_of(words, [&](const std::string& word) {
                 const auto found = macro_changes_.find(word);
                 return found != macro_changes_.end() && changed(found->second);
             }));
    };
    const auto& outer = chain_of(from);
    const auto& inner = chain_of(to);
    const auto shared = static_cast<std::size_t>(
        std::ranges::mismatch(outer, inner).in1 - outer.begin());
    return (shared < inner.size() &&
            changes(inner, shared, from, cpp1_.regions.opening(inner.back()).back(), to)) ||
        (shared < outer.size() &&
         changes(outer, shared, cpp1_.regions.opening(outer[shared]).front(), from, from));
}

auto cpp1_neighbors::cpp1_lines_of(const declaration_binding& binding) const
    -> const std::vector<std::uint32_t>& {
    const auto [found, added] = entry_lines_.try_emplace(binding.target);
    if (added && binding.target->included) found->second.push_back(binding.cpp1_line);
    else if (added) {
        for (const auto* entry : scopes_.lookup_cpp1(binding.name->name, scopes_.at(binding.name->span.begin))) {
            const auto& declared = *entry->cpp1;
            if (!(declared.kind == cpp1_model::declaration_kind::using_name &&
                  declared.at_namespace_scope && !declared.space.empty())) {
                found->second.push_back(declared.line);
            }
        }
    }
    return found->second;
}

auto cpp1_neighbors::cpp1_between(std::uint32_t from, std::uint32_t to,
                                  const ir_declaration& declaration, bool signature_only) const -> bool {
    if (crosses_directive(from, to)) return true;
    const auto within = [&](std::uint32_t line) {
        return line >= from && line < to && !cpp1_.regions.excludes(line, to);
    };
    // A name it binds to declarations of Cpp1 lines, other than a
    // using-declaration in namespace braces, which is copied before it.
    // The last part of a name so bound, other than a namespace's, may be
    // declared by those lines only, unless a use of it binds otherwise.
    auto binds_cpp1 = false;
    auto bound = std::set<std::string_view>{};
    auto unbound = std::set<std::string_view>{};
    const auto check = [&](const ir_declaration& part) {
        for (const auto& binding : bindings_.of(part.symbol)) {
            if (signature_only && binding.piece == binding_piece::body) continue;
            const std::string_view text = binding.name->name;
            if (binding.kind == binding_kind::cpp1) {
                binds_cpp1 = binds_cpp1 || std::ranges::any_of(cpp1_lines_of(binding), within);
                if (binding.target->cpp1->kind != cpp1_model::declaration_kind::namespace_node) {
                    const auto last = text.rfind("::");
                    bound.insert(last == std::string_view::npos ? text : text.substr(last + 2));
                }
            }
            else if (binding.kind == binding_kind::maybe_cpp1 ||
                     binding.kind == binding_kind::unresolved) {
                for (std::size_t begin = text.starts_with("::") ? 2 : 0; begin < text.size();) {
                    const auto end = std::min(text.find("::", begin), text.size());
                    unbound.insert(text.substr(begin, end - begin));
                    begin = end + 2;
                }
            }
        }
    };
    check(declaration);
    ir_detail::visit_declarations(declaration.members, check);
    if (binds_cpp1) return true;
    // An operator function its operator tokens may call, which such a line
    // may declare, as `constexpr V operator+(V a, V b)` for `v + v`.
    if (!signature_only && !cpp1_.operators.empty() &&
        std::ranges::any_of(scan_.called_operators(declaration), [&](const std::string& name) {
            const auto found = cpp1_.operators.find(name);
            return found != cpp1_.operators.end() && std::ranges::any_of(found->second, within);
        })) {
        return true;
    }
    for (const auto name : unbound) bound.erase(name);
    const auto included = std::ranges::any_of(include_lines_, within);
    // A name bound to no declaration may be declared by such a line through
    // its first part, or, qualified by `std`, by an `#include` or import.
    const auto may_declare = [&](std::string_view name) {
        if (name.starts_with("::")) name.remove_prefix(2);
        const auto part = name.substr(0, name.find("::"));
        if (part == "std") return included && part.size() < name.size();
        if (cpp2_names_.contains(part) || bound.contains(part) ||
            is_cpp1_reserved_name(part) || is_fundamental_type_keyword(part)) {
            return false;
        }
        if (included && !is_cpp2_word(part)) return true;
        const auto word = words_.find(part);
        return word != words_.end() && std::ranges::any_of(word->second, within);
    };
    const auto names_declared = [&](const ir_declaration& part) {
        return std::ranges::any_of(bindings_.of(part.symbol), [&](const declaration_binding& binding) {
            return !(signature_only && binding.piece == binding_piece::body) &&
                (binding.kind == binding_kind::maybe_cpp1 || binding.kind == binding_kind::unresolved) &&
                binding.name->use != name_use::member && may_declare(binding.name->name);
        });
    };
    if (names_declared(declaration)) return true;
    auto found = false;
    ir_detail::visit_declarations(declaration.members, [&](const ir_declaration& member) {
        found = found || names_declared(member);
    });
    return found;
}

auto cpp1_neighbors::names_later_cpp1(const ir_declaration& declaration) const -> bool {
    if (!operator_lines_.empty() &&
        std::ranges::any_of(scan_.called_operators(declaration), [&](const std::string& name) {
            const auto found = operator_lines_.find(name);
            return found != operator_lines_.end() &&
                found->second > declaration.span.begin.line;
        })) {
        return true;
    }
    const auto& tokens = scan_.source_tokens();
    const auto at = [&](source_position position) {
        return std::lower_bound(tokens.begin(), tokens.end(), line_column(position),
            [&](const auto* value, const auto& wanted) { return line_column(value->span.begin) < wanted; });
    };
    const auto first = at(declaration.span.begin);
    auto last = first;
    while (last != tokens.end() && line_column((*last)->span.begin) <= scan_.end_of(declaration)) ++last;
    // A literal `5_km` calls `operator""_km`.
    const auto calls_later_literal = [&](const token& value) {
        if (value.kind != token_kind::integer_literal &&
            value.kind != token_kind::string_literal &&
            value.kind != token_kind::character_literal) {
            return false;
        }
        constexpr auto prefix = std::string_view{"operator\"\""};
        for (auto entry = operator_lines_.lower_bound(prefix);
             entry != operator_lines_.end() && entry->first.starts_with(prefix); ++entry) {
            if (entry->second > declaration.span.begin.line &&
                value.text.ends_with(entry->first.substr(prefix.size()))) {
                return true;
            }
        }
        return false;
    };
    // A later `#include` or import may declare any name not declared in
    // Cpp2, other than the words of Cpp2.
    const auto includes_after =
        !include_lines_.empty() && include_lines_.back() > declaration.span.begin.line;
    // Whether the first part of a name is such a word.
    const auto later_word = [&](std::string_view part) {
        if (cpp2_names_.contains(part) || is_cpp1_reserved_name(part) ||
            is_fundamental_type_keyword(part) || part == "std") {
            return false;
        }
        const auto declared_before = [&] {
            const auto found = closed_lines_.find(part);
            return found != closed_lines_.end() &&
                std::ranges::any_of(found->second, [&](std::uint32_t line) {
                    return line < declaration.span.begin.line &&
                        !cpp1_.regions.excludes(line, declaration.span.begin.line);
                });
        };
        if (includes_after && !is_cpp2_word(part) && !declared_before()) {
            return true;
        }
        const auto word = words_.find(part);
        return word != words_.end() && word->second.front() > declaration.span.begin.line;
    };
    if (std::any_of(first, last, [&](const token* value) { return calls_later_literal(*value); })) {
        return true;
    }
    // The names bound to no Cpp2 declaration, other than members after `.`.
    const auto names_later = [&](const ir_declaration& part) {
        return std::ranges::any_of(bindings_.of(part.symbol), [&](const declaration_binding& binding) {
            const auto use = binding.name->use;
            if (binding.kind == binding_kind::local || binding.kind == binding_kind::declaration ||
                use == name_use::member || use == name_use::ufcs || use == name_use::maybe_ufcs) {
                return false;
            }
            auto name = std::string_view{binding.name->name};
            if (name.starts_with("::")) name.remove_prefix(2);
            return later_word(name.substr(0, name.find("::")));
        });
    };
    if (names_later(declaration)) return true;
    auto found = false;
    ir_detail::visit_declarations(declaration.members, [&](const ir_declaration& member) {
        found = found || names_later(member);
    });
    return found;
}

program_layout::program_layout(const ir_program& input, const cpp1_model& cpp1, const scope_model& scopes,
                               const declaration_bindings& bindings, const declaration_scan& scan,
                               const cpp1_neighbors& neighbors, program_aliases& aliases,
                               const lowering_context& context, std::string_view returns_space)
    : declarations_{input}, cpp1_{cpp1}, scopes_{scopes}, bindings_{bindings},
      scan_{scan}, neighbors_{neighbors}, aliases_{aliases}, context_{context},
      returns_space_{returns_space} {
    find_names();
    decide_directives();
    find_complete_types();
    index_namespace_members();
    decide_late_types();
    decide_early_aliases();
    decide_late_constants();
    index_late_types();
}

auto program_layout::find_names() -> void {
    for (auto& name : cpp1_declared_names(cpp1_)) cpp1_names_.insert(std::move(name));
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
        if (value.symbol != invalid_symbol) declaration_of_.emplace(value.symbol, &value);
    });
}

auto program_layout::decide_directives() -> void {
    for (const auto& directive : cpp1_.using_directives) {
        add_directive_namespace(directive.target);
        if (directive.at_namespace_scope) add_cpp1_directive(directive, false);
    }
    for (const auto& declaration : cpp1_.using_declarations) {
        if (declaration.at_namespace_scope && !declaration.space.empty()) {
            add_cpp1_directive(declaration, true);
        }
    }
    std::ranges::stable_sort(cpp1_directive_lines, {}, &cpp1_directive::line);
    for (const auto& declaration : declarations_) {
        collect_directives(declaration);
    }
    // A Cpp2 using-directive that names what a Cpp1 line may declare, or a
    // namespace alias of a namespace not declared in Cpp2, applies from where
    // it appears; one of an alias of a Cpp2 namespace names that namespace.
    for (const auto* directive : cpp2_directives_) {
        auto names_alias = false;
        for (const auto& binding : bindings_.of(directive->symbol)) {
            const auto* alias = binding.name->found;
            if (alias == nullptr || alias->target.empty() ||
                alias->kind != scope_model::entry_kind::namespace_node) {
                continue;
            }
            const auto* space = scopes_.resolve(*alias);
            const auto name = space != nullptr && space != alias && space->target.empty() &&
                space->kind == scope_model::entry_kind::namespace_node ? scopes_.qualified_name(*space)
                                                                       : std::string{};
            if (name.empty()) names_alias = true;
            else {
                add_directive_namespace(name);
                early_directive_targets.insert_or_assign(directive, name + "::_");
            }
        }
        if (names_alias || neighbors_.directive_names_cpp1(*directive)) early_directive_targets.erase(directive);
        else early_directives.insert(directive);
    }
}

auto program_layout::find_complete_types() -> void {
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        if (declaration.kind == declaration_kind::function && !declaration.is_constexpr &&
            deduces_result_type(declaration)) {
            deduced_runtime_names_.insert(declaration.name);
        }
    });
    using kind = scope_model::entry_kind;
    const auto node = [&](symbol_id symbol) {
        const auto [found, added] = holder_ids_.try_emplace(symbol, holder_ids_.size());
        if (added) holder_edges_.emplace_back();
        return found->second;
    };
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& holder) {
        if (holder.kind != declaration_kind::type && !is_concept(holder)) return;
        auto held = std::vector<symbol_id>{};
        // A type alias needs complete the types it holds, through the aliases
        // `followed` not yet followed.
        auto followed = chain<symbol_id>{};
        const auto add = [&](const auto& self, const scope_model::entry& target) -> void {
            if (target.kind != kind::type && target.kind != kind::concept_declaration) return;
            held.push_back(target.symbol);
            const auto found = declaration_of_.find(target.symbol);
            if (found == declaration_of_.end() || found->second->alias.empty()) return;
            const auto step = chain<symbol_id>::step{followed, target.symbol};
            if (!step.entered()) return;
            for (const auto* inner : alias_held(*found->second)) self(self, *inner);
        };
        for (const auto& binding : bindings_.of(holder.symbol)) {
            if (binding.kind != binding_kind::declaration || binding.target == nullptr ||
                (is_concept(holder) && binding.piece != binding_piece::template_head)) {
                continue;
            }
            if (binding.need == binding_need::complete ||
                (binding.piece == binding_piece::template_head &&
                 binding.target->kind == kind::concept_declaration)) {
                add(add, *binding.target);
            }
        }
        // The types its data members, and its nested types', hold whole, and
        // that qualify a name in its own data members' initializers.
        const auto members = [&](const auto& self, const ir_declaration& type, bool direct) -> void {
            for (const auto& member : type.members) {
                if (is_type(member)) self(self, member, false);
                if (member.kind != declaration_kind::object) continue;
                for (const auto& binding : bindings_.of(member.symbol)) {
                    if (binding.kind != binding_kind::declaration || binding.target == nullptr) continue;
                    if ((binding.piece == binding_piece::type && binding.need == binding_need::complete &&
                         !member.is_lazy) ||
                        (direct && binding.piece == binding_piece::value &&
                         binding.name->use == name_use::qualifier)) {
                        add(add, *binding.target);
                    }
                }
            }
        };
        if (is_type(holder)) members(members, holder, true);
        const auto to = node(holder.symbol);
        for (const auto symbol : held) {
            if (symbol != holder.symbol) {
                const auto from = node(symbol);
                holder_edges_[from].push_back(to);
            }
        }
    });
    holder_components_ = [&] {
        auto nodes = std::vector<std::size_t>(holder_ids_.size());
        for (std::size_t index = 0; index < nodes.size(); ++index) nodes[index] = index;
        return strongly_connected_components(nodes.size(), nodes,
                                             [&](std::size_t from) { return holder_edges_[from]; });
    }();
    {
        // What each type holds whole or derives from, by its bindings_.
        auto types = std::unordered_map<symbol_id, const ir_declaration*>{};
        ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
            if (is_type(value)) types.emplace(value.symbol, &value);
        });
        auto held_of = std::unordered_map<symbol_id, std::vector<symbol_id>>{};
        const auto held_by_type = [&](symbol_id symbol) -> const std::vector<symbol_id>& {
            const auto [found, added] = held_of.try_emplace(symbol);
            if (!added || !types.contains(symbol)) return found->second;
            const auto add = [&](const ir_declaration& part) {
                for (const auto& binding : bindings_.of(part.symbol)) {
                    if (binding.kind == binding_kind::declaration && binding.target != nullptr &&
                        binding.need == binding_need::complete &&
                        binding.piece == binding_piece::type) {
                        found->second.push_back(binding.target->symbol);
                    }
                }
            };
            const auto& type = *types.at(symbol);
            add(type);
            ir_detail::visit_declarations(type.members, add);
            return found->second;
        };
        const auto find = [&](const auto& self, const auto& members) -> void {
            for (const auto& type : members) {
                if (is_namespace(type)) self(self, type.members);
                if (!is_type(type)) continue;
                auto own = std::set<symbol_id>{type.symbol};
                ir_detail::visit_declarations(type.members, [&](const ir_declaration& member) {
                    own.insert(member.symbol);
                });
                // The types each nested type holds whole, by its bindings_.
                const auto held = [&](const ir_declaration& nested) {
                    auto result = std::vector<const scope_model::entry*>{};
                    const auto add = [&](const ir_declaration& part) {
                        for (const auto& binding : bindings_.of(part.symbol)) {
                            if (binding.kind == binding_kind::declaration &&
                                binding.target != nullptr &&
                                binding.target->kind == scope_model::entry_kind::type &&
                                binding.need == binding_need::complete &&
                                binding.piece == binding_piece::type) {
                                result.push_back(binding.target);
                            }
                        }
                    };
                    add(nested);
                    ir_detail::visit_declarations(nested.members, add);
                    return result;
                };
                // Those that hold such an outside type, then those that hold one
                // of them, through the members that hold each nested type.
                auto found = std::vector<const ir_declaration*>{};
                auto late = std::set<symbol_id>{};
                auto holding = std::unordered_multimap<symbol_id, const ir_declaration*>{};
                for (const auto& member : type.members) {
                    if (!is_type(member)) continue;
                    auto needed = false;
                    for (const auto* target : held(member)) {
                        holding.emplace(target->symbol, &member);
                        if (own.contains(target->symbol) ||
                            std::ranges::none_of(held_by_type(target->symbol), [&](symbol_id other) {
                                return own.contains(other);
                            })) {
                            continue;
                        }
                        needed = true;
                    }
                    if (needed && late.insert(member.symbol).second) found.push_back(&member);
                }
                for (std::size_t index = 0; index < found.size(); ++index) {
                    const auto [first, last] = holding.equal_range(found[index]->symbol);
                    for (auto entry = first; entry != last; ++entry) {
                        if (late.insert(entry->second->symbol).second) found.push_back(entry->second);
                    }
                }
                nested_types_defined_late.insert(found.begin(), found.end());
            }
        };
        find(find, declarations_);
    }
}

auto program_layout::index_namespace_members() -> void {
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        const auto at_namespace_scope = declaration.scope == declaration_scope::file ||
            declaration.scope == declaration_scope::namespace_scope;
        if (at_namespace_scope && (declaration.kind == declaration_kind::function ||
                                   (declaration.kind == declaration_kind::object &&
                                    !declaration.alias.empty()))) {
            in_namespace_.emplace(declaration.name, &declaration);
            if (declaration.symbol != invalid_symbol) {
                in_namespace_by_symbol_.emplace(declaration.symbol, &declaration);
            }
        }
    });
}

auto program_layout::decide_late_types() -> void {
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        const auto object = declaration.kind == declaration_kind::object && declaration.alias.empty();
        if (!object && !(declaration.kind == declaration_kind::type && !declaration.alias.empty())) return;
        const auto raise = [&](std::uint32_t& line) {
            line = std::max(line, declaration.span.begin.line);
            return false;
        };
        for (const auto& binding : bindings_.of(declaration.symbol)) {
            if (object ? binding.piece != binding_piece::type &&
                             !(binding.piece == binding_piece::value &&
                               declaration.scope == declaration_scope::type_scope)
                       : binding.piece != binding_piece::value) {
                continue;
            }
            static_cast<void>(may_name(binding, [&](const scope_model::entry& target) {
                return target.kind == scope_model::entry_kind::function &&
                    raise(overload_lines_[{target.scope, target.name}]);
            }, [&](std::string_view name) { return raise(unbound_name_lines_[std::string{name}]); }));
        }
    });
    for (const auto& declaration : declarations_) find_types(declaration);
    const auto& index = *context_.declarations;
    const auto constrained_by_enclosing = [&](const ir_declaration& type) {
        const auto begin = type.requires_clause.position_of(0);
        return begin && std::ranges::any_of(bindings_.of(type.symbol), [&](const declaration_binding& binding) {
            if (binding.piece != binding_piece::template_head || binding.kind != binding_kind::declaration ||
                binding.target == nullptr || line_column(binding.name->span.begin) < line_column(*begin)) {
                return false;
            }
            const auto* named = declaration_of(binding.target->symbol);
            const auto* owner = named == nullptr ? nullptr : index.parent(*named);
            return owner != nullptr && owner != &type && is_type(*owner) && index.within(type, *owner);
        });
    };
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& member) {
        if (member.kind != declaration_kind::function || member.scope != declaration_scope::type_scope) return;
        for (const auto* type = index.parent(member); type != nullptr && is_type(*type);
             type = index.parent(*type)) {
            if (constrained_by_enclosing(*type)) {
                members_in_constrained_class.insert(&member);
                break;
            }
        }
    });
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& member) {
        if (!in_type(member) || member.is_constexpr) return;
        if (members_defined_late.erase(&member) == 0) deduced_members_in_class.insert(&member);
    });
}

auto program_layout::decide_early_aliases() -> void {
    for (const auto& declaration : declarations_) {
        find_early_aliases(declaration);
    }
}

auto program_layout::may_name_in_namespace(const declaration_binding& binding,
                                           const auto& predicate) const -> bool {
    if (binding.kind == binding_kind::local || binding.name->use == name_use::qualifier) return false;
    if (binding.kind == binding_kind::declaration) {
        const auto found = in_namespace_by_symbol_.find(binding.target->symbol);
        return found != in_namespace_by_symbol_.end() && predicate(*found->second);
    }
    const auto [first, last] = in_namespace_.equal_range(last_part(binding.name->name));
    return std::any_of(first, last, [&](const auto& entry) { return predicate(*entry.second); });
}

auto program_layout::may_name(const declaration_binding& binding, const auto& bound,
                              const auto& named) const -> bool {
    if (binding.kind == binding_kind::local) return false;
    if (binding.kind != binding_kind::declaration) return named(last_part(binding.name->name));
    return bound(*binding.target);
}

auto program_layout::names_one_of(const ir_declaration& declaration,
                                  const declaration_set& declarations) const -> bool {
    return !declarations.names.empty() &&
        std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
            return may_name(binding, [&](const scope_model::entry& target) { return declarations.contains(target); },
                            [&](std::string_view name) { return declarations.names.contains(name); });
        });
}

auto program_layout::decide_late_constants() -> void {
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
        if (value.kind != declaration_kind::type || value.alias.empty() ||
            value.scope == declaration_scope::type_scope) {
            return;
        }
        for (const auto& binding : bindings_.of(value.symbol)) {
            if (binding.kind == binding_kind::declaration) aliases_of_.emplace(binding.target->symbol, &value);
        }
    });
    {
        // The outermost type of each type-scope constant defined out of line,
        // and those constants of each outermost type.
        auto alias_types = std::map<const ir_declaration*, const ir_declaration*>{};
        auto type_aliases = std::multimap<const ir_declaration*, const ir_declaration*>{};
        auto outermost_types = std::map<const ir_declaration*, const ir_declaration*>{};
        const auto collect = [&](const auto& self, const ir_declaration& declaration,
                                 const ir_declaration* outermost) -> void {
            if (is_type(declaration) && outermost == nullptr) outermost = &declaration;
            for (const auto& member : declaration.members) {
                if (outermost != nullptr) outermost_types.emplace(&member, outermost);
                if (is_type(declaration) && member.kind == declaration_kind::function &&
                    member.name == "operator=") {
                    constructed_types.emplace(&member, &declaration);
                }
                if (is_type(declaration) && !member.is_lazy &&
                    is_alias_defined_out_of_line(member, &context_)) {
                    alias_types.emplace(&member, outermost);
                    type_aliases.emplace(outermost, &member);
                }
                self(self, member, outermost);
            }
        };
        for (const auto& declaration : declarations_) collect(collect, declaration, nullptr);
        // The declarations that may become late, by the names and symbols they mention.
        auto by_name = std::multimap<std::string, const ir_declaration*, std::less<>>{};
        auto by_symbol = std::multimap<symbol_id, const ir_declaration*>{};
        auto late = std::set<const ir_declaration*>{};
        auto pending = std::vector<const ir_declaration*>{};
        const auto make_late = [&](const ir_declaration& declaration) {
            if (!late.insert(&declaration).second) return;
            pending.push_back(&declaration);
            if (declaration.kind == declaration_kind::function) {
                if (declaration.scope != declaration_scope::type_scope) return;
                members_defined_late.insert(&declaration);
                const auto found = outermost_types.find(&declaration);
                if (found == outermost_types.end()) return;
                for (auto [entry, last] = type_aliases.equal_range(found->second); entry != last;
                     ++entry) {
                    aliases_defined_early.erase(entry->second);
                    if (!late.contains(entry->second)) {
                        late.insert(entry->second);
                        pending.push_back(entry->second);
                    }
                }
            }
            else if (alias_types.contains(&declaration)) aliases_defined_early.erase(&declaration);
            else if (is_type(declaration)) types_defined_late.insert(&declaration);
            else if (declaration.scope == declaration_scope::type_scope) {
                // A typed constant defined in its class that names a late
                // constant is defined out of line, with the late constants.
                aliases_.define_out_of_line(declaration);
                const auto* outermost = outermost_types.at(&declaration);
                alias_types.emplace(&declaration, outermost);
                type_aliases.emplace(outermost, &declaration);
            }
            else constants_defined_late.insert(&declaration);
        };
        const auto index = [&](const ir_declaration& declaration) {
            for (const auto& binding : bindings_.of(declaration.symbol)) {
                if (binding.kind == binding_kind::local || binding.name->use == name_use::qualifier) continue;
                const std::string_view text = binding.name->name;
                if (binding.kind == binding_kind::declaration) {
                    by_symbol.emplace(binding.target->symbol, &declaration);
                    // `M::w::f` found only as a scope that holds `f`, as the
                    // alias `w` of a template specialization, names it by name.
                    if (last_part(text) == binding.target->name) continue;
                }
                for (std::size_t begin = text.starts_with("::") ? 2 : 0; begin < text.size();) {
                    const auto end = std::min(text.find("::", begin), text.size());
                    const auto part = text.substr(begin, end - begin);
                    if (part != declaration.name) by_name.emplace(part, &declaration);
                    begin = end + 2;
                }
            }
            for (auto& name : scan_.called_operators(declaration)) {
                if (name != declaration.name) by_name.emplace(std::move(name), &declaration);
            }
        };
        // The constants that may become late.
        const auto is_indexed_constant = [](const ir_declaration& value) {
            return value.kind == declaration_kind::object && !value.alias.empty() &&
                (value.scope == declaration_scope::file ||
                 value.scope == declaration_scope::namespace_scope ||
                 (value.scope == declaration_scope::type_scope && !value.is_lazy &&
                  !value.type.is_wildcard() && value.template_parameters.empty()));
        };
        ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
            if ((value.kind == declaration_kind::function && value.is_constexpr) ||
                alias_types.contains(&value) || is_indexed_constant(value)) {
                index(value);
            }
        });
        // A namespace-scope type by what its definition needs other than its
        // own members: its template heads, data members' types and bases.
        const auto index_type = [&](const ir_declaration& type) {
            auto own = std::set<symbol_id>{type.symbol};
            ir_detail::visit_declarations(type.members, [&](const ir_declaration& member) {
                own.insert(member.symbol);
            });
            const auto add = [&](const ir_declaration& part) {
                for (const auto& binding : bindings_.of(part.symbol)) {
                    if (binding.kind == binding_kind::declaration && binding.target != nullptr &&
                        binding.need != binding_need::declared &&
                        (binding.piece == binding_piece::type ||
                         binding.piece == binding_piece::template_head) &&
                        !own.contains(binding.target->symbol)) {
                        by_symbol.emplace(binding.target->symbol, &type);
                    }
                }
            };
            add(type);
            ir_detail::visit_declarations(type.members, [&](const ir_declaration& member) {
                if (is_type(member) ||
                    (member.kind == declaration_kind::object && member.alias.empty() &&
                     !member.is_lazy)) {
                    add(member);
                }
            });
        };
        const auto index_types = [&](const auto& self, const auto& members) -> void {
            for (const auto& member : members) {
                if (is_namespace(member)) self(self, member.members);
                else if (is_type(member)) index_type(member);
            }
        };
        index_types(index_types, declarations_);
        // Whether a binding may name a function whose result type is deduced
        // at run time.
        const auto calls_deduced_at_run_time = [&](const declaration_binding& binding) {
            if (binding.kind == binding_kind::local || binding.name->use == name_use::qualifier) return false;
            if (binding.kind != binding_kind::declaration) {
                return deduced_runtime_names_.contains(std::string{last_part(binding.name->name)});
            }
            const auto* other = declaration_of(binding.target->symbol);
            return other != nullptr && other->kind == declaration_kind::function && !other->is_constexpr &&
                deduces_result_type(*other);
        };
        ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
            if (members_defined_late.contains(&value) ||
                (alias_types.contains(&value) && !aliases_defined_early.contains(&value))) {
                late.insert(&value);
                pending.push_back(&value);
            }
            // A namespace-scope constant can name, or use the operator token
            // of, a function whose result type is deduced at run time only
            // where it is not evaluated, as in a function expression's body,
            // which still needs that type.
            else if (value.kind == declaration_kind::object && !value.alias.empty() &&
                     (value.scope == declaration_scope::file ||
                      value.scope == declaration_scope::namespace_scope) &&
                     (std::ranges::any_of(bindings_.of(value.symbol), [&](const declaration_binding& binding) {
                          return calls_deduced_at_run_time(binding);
                      }) ||
                      std::ranges::any_of(scan_.called_operators(value), [&](const std::string& name) {
                          return deduced_runtime_names_.contains(name);
                      }))) {
                make_late(value);
            }
        });
        // The declaration that holds each one below file scope.
        auto holder = std::map<const ir_declaration*, const ir_declaration*>{};
        const auto hold = [&](const auto& self, const ir_declaration& declaration) -> void {
            for (const auto& member : declaration.members) {
                holder.emplace(&member, &declaration);
                self(self, member);
            }
        };
        for (const auto& declaration : declarations_) hold(hold, declaration);
        const auto chain = [&](const ir_declaration* declaration) {
            auto result = std::vector<const ir_declaration*>{};
            for (; declaration != nullptr; declaration = holder.contains(declaration)
                     ? holder.at(declaration) : nullptr) {
                result.push_back(declaration);
            }
            std::ranges::reverse(result);
            return result;
        };
        // Whether a binding of `declaration` may name a namespace function or
        // `==` constant that `predicate` accepts.
        const auto names_declaration = [&](const ir_declaration& declaration,
                                           const auto& predicate) {
            return std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
                return may_name_in_namespace(binding, predicate);
            });
        };
        // Whether `constant`, a constant or constexpr function outside the
        // namespace `space`, names a constant of `space` or of a namespace in
        // it, or such a function when `constant` is a constant, itself or
        // through such constants and
        // functions: a function needs only the functions it names declared.
        auto reaches = std::map<std::pair<const ir_declaration*, const ir_declaration*>, bool>{};
        const auto reaches_space = [&](const auto& self, const ir_declaration& constant,
                                       const ir_declaration& space) -> bool {
            const auto [found, added] = reaches.try_emplace({&constant, &space}, false);
            if (!added) return found->second;
            const auto result = names_declaration(constant, [&](const ir_declaration& other) {
                if (std::ranges::count(chain(&other), &space) != 0) {
                    return other.kind == declaration_kind::object ||
                        constant.kind == declaration_kind::object;
                }
                return (other.kind == declaration_kind::object || other.is_constexpr) &&
                    self(self, other, space);
            });
            reaches[{&constant, &space}] = result;
            return result;
        };
        // Whether the constant or constexpr function `value` names a constant
        // or constexpr function of a later declaration than a namespace that
        // holds it, other than a block of that namespace, that `reaches_space`
        // that namespace: neither can then be defined before the other's block.
        const auto names_back = [&](const ir_declaration& value) {
            const auto own = chain(&value);
            return names_declaration(value, [&](const ir_declaration& other) {
                if (other.kind != declaration_kind::object && !other.is_constexpr) return false;
                const auto theirs = chain(&other);
                const auto shared = static_cast<std::size_t>(
                    std::ranges::mismatch(own, theirs).in1 - own.begin());
                if (shared + 1 >= own.size() || shared >= theirs.size()) return false;
                const auto& space = *own[shared];
                const auto& block = *theirs[shared];
                return is_namespace(space) && block.name != space.name &&
                    line_column(block.span.begin) > line_column(space.span.begin) &&
                    reaches_space(reaches_space, other, space);
            });
        };
        // Whether the type-scope constant `value` qualifies a name with a type
        // that needs its outermost type complete, as `U` in `d: int == U::c;`
        // where `U` names `T::b`: it is defined after the types, so that
        // neither type needs the other complete.
        const auto qualifies_holder = [&](const ir_declaration& value) {
            if (value.scope != declaration_scope::type_scope) return false;
            const auto found = outermost_types.find(&value);
            if (found == outermost_types.end()) return false;
            auto own = std::unordered_set<symbol_id>{};
            const auto add_own = [&](const auto& self, const ir_declaration& type) -> void {
                own.insert(type.symbol);
                for (const auto& member : type.members) {
                    if (is_type(member)) self(self, member);
                }
            };
            add_own(add_own, *found->second);
            return std::ranges::any_of(bindings_.of(value.symbol), [&](const declaration_binding& binding) {
                return binding.kind == binding_kind::declaration &&
                    binding.name->use == name_use::qualifier &&
                    binding.target->kind == scope_model::entry_kind::type &&
                    !own.contains(binding.target->symbol) &&
                    needs_complete(*found->second, binding.target->symbol);
            });
        };
        // A namespace function or object whose declaration names a later
        // constant or constexpr function that a Cpp1 line or directive between
        // them keeps after it is first declared where it is defined, and a
        // constant whose value names one, or that `names_back`, is defined
        // late, as is what names a constexpr function that `names_back`, and
        // a type-scope constant whose value names a word of a later Cpp1 line,
        // as a constexpr member function that does is.
        ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
            const auto kept_after = [&](const ir_declaration& constant) {
                return (constant.kind == declaration_kind::object ||
                        (constant.kind == declaration_kind::function && constant.is_constexpr)) &&
                    constant.span.begin.line > value.span.begin.line &&
                    neighbors_.cpp1_between(value.span.begin.line, constant.span.begin.line, constant);
            };
            if (is_indexed_constant(value) &&
                (names_kept_after(value) || names_back(value) || neighbors_.names_later_cpp1(value) ||
                 qualifies_holder(value))) {
                make_late(value);
            }
            else if (std::ranges::any_of(bindings_.of(value.symbol), [&](const declaration_binding& binding) {
                         return in_declaration(value, binding) && may_name_in_namespace(binding, kept_after);
                     })) {
                declared_at_definition.insert(&value);
                pending.push_back(&value);
            }
            if (value.kind == declaration_kind::function && value.is_constexpr &&
                value.scope == declaration_scope::namespace_scope && names_back(value)) {
                make_late(value);
            }
        });
        // A namespace function or object whose declaration names a late
        // constant or a late constexpr member is first declared where it is
        // defined, which makes what names it late in turn.
        for (;;) {
            while (!pending.empty()) {
                const auto* declaration = pending.back();
                pending.pop_back();
                // A constructor is named by its type.
                if (const auto found = constructed_types.find(declaration);
                    found != constructed_types.end()) {
                    declaration = found->second;
                }
                for (const auto* value : named_with_aliases(*declaration)) {
                    for (auto [entry, last] = by_name.equal_range(value->name); entry != last;
                         ++entry) {
                        make_late(*entry->second);
                    }
                    if (value->symbol == invalid_symbol) continue;
                    for (auto [entry, last] = by_symbol.equal_range(value->symbol); entry != last;
                         ++entry) {
                        make_late(*entry->second);
                    }
                }
            }
            auto late_symbols = std::unordered_set<symbol_id>{};
            auto late_names = std::set<std::string, std::less<>>{};
            for (const auto* set : {&constants_defined_late, &members_defined_late, &declared_at_definition}) {
                for (const auto* declaration : *set) {
                    late_symbols.insert(declaration->symbol);
                    late_names.insert(declaration->name);
                }
            }
            ir_detail::visit_declarations(declarations_, [&](const ir_declaration& value) {
                if (declared_at_definition.contains(&value)) return;
                if (std::ranges::any_of(bindings_.of(value.symbol), [&](const declaration_binding& binding) {
                        if (!in_declaration(value, binding) || binding.kind == binding_kind::local ||
                            binding.name->use == name_use::qualifier) {
                            return false;
                        }
                        return binding.kind == binding_kind::declaration
                            ? late_symbols.contains(binding.target->symbol)
                            : late_names.contains(last_part(binding.name->name));
                    })) {
                    declared_at_definition.insert(&value);
                    pending.push_back(&value);
                }
            });
            if (pending.empty()) break;
        }
    }
}

auto program_layout::index_late_types() -> void {
    for (const auto* member : members_after_type_) {
        if (!members_defined_late.contains(member)) aliases_defined_early.insert(member);
    }
    for (const auto* type : types_defined_late) {
        late_type_of.emplace(type->symbol, type);
        ir_detail::visit_declarations(type->members, [&](const ir_declaration& member) {
            if (member.symbol != invalid_symbol) late_type_of.emplace(member.symbol, type);
        });
    }
}

auto program_layout::add_directive_namespace(std::string_view target) -> void {
    const auto separator = target.rfind("::");
    auto name = separator == std::string_view::npos ? target : target.substr(separator + 2);
    // A namespace's name omits the `__identifier__` that may spell it.
    if (constexpr auto escape = std::string_view{"__identifier__"};
        name.starts_with(escape) && name.size() > escape.size()) {
        name.remove_prefix(escape.size());
    }
    directive_namespaces.emplace(name);
}

auto program_layout::add_cpp1_directive(const cpp1_model::using_directive& directive, bool declares) -> void {
    auto value = cpp1_directive{directive.line,
                                (declares ? "using " : "using namespace ") + directive.target + ";",
                                {}, declares};
    const auto parts = [](const std::string& path) {
        auto result = std::vector<std::string>{};
        for (std::size_t begin = 0; begin < path.size();) {
            const auto end = std::min(path.find("::", begin), path.size());
            result.push_back(path.substr(begin, end - begin));
            begin = end + 2;
        }
        return result;
    };
    const auto space = parts(directive.space);
    for (auto part = space.size(); part-- > 0;) {
        value.text = (part < directive.inline_parts.size() && directive.inline_parts[part] ? "inline " : "") +
            namespace_head(space[part]) + " { " + value.text + " }";
    }
    value.scope = parts(directive.scope);
    cpp1_directive_lines.push_back(std::move(value));
}

auto program_layout::collect_directives(const ir_declaration& declaration) -> void {
    if (declaration.kind == declaration_kind::using_declaration && using_declared_name(declaration) == "_") {
        cpp2_directives_.push_back(&declaration);
        const auto& target = declaration.using_name;
        add_directive_namespace(std::string_view{target}.substr(0, target.size() - 3));
    }
    if (declaration.kind != declaration_kind::namespace_node) return;
    // A namespace alias, like a using-directive, needs its namespace declared.
    if (!declaration.alias.empty()) add_directive_namespace(declaration.alias.source());
    for (const auto& member : declaration.members) collect_directives(member);
}

auto program_layout::declaration_of(symbol_id symbol) const -> const ir_declaration* {
    const auto found = declaration_of_.find(symbol);
    return found == declaration_of_.end() ? nullptr : found->second;
}

auto program_layout::bound_to(const declaration_binding& binding) const -> bound {
    using kind = scope_model::entry_kind;
    // A using-declaration or namespace alias here, also of what a header declares.
    if (const auto* via = binding.name->found;
        via != nullptr && binding.target != nullptr && !via->included &&
        (via->kind == kind::using_name || (via->kind == kind::namespace_node && !via->target.empty()))) {
        return bound::using_name;
    }
    // A header's declaration is complete and declared by its `#include`
    // line, which `cpp1_neighbors` orders.
    if (binding.kind == binding_kind::cpp1 && binding.target->included) return bound::other;
    if (binding.kind == binding_kind::cpp1) {
        return binding.target->cpp1->kind != cpp1_model::declaration_kind::function &&
            binding.target->cpp1->kind != cpp1_model::declaration_kind::object ? bound::cpp1 : bound::other;
    }
    if (binding.kind == binding_kind::maybe_cpp1 || binding.kind == binding_kind::unresolved) {
        auto text = std::string_view{binding.name->name};
        // Each qualifier `a` and `a::b` of `a::b::c` has its own binding, so
        // only its last part is checked.
        auto begin = text.starts_with("::") ? std::size_t{2} : 0;
        if (const auto last = text.rfind("::"); binding.name->use == name_use::qualifier &&
                                                last != std::string_view::npos && last >= begin) {
            begin = last + 2;
        }
        while (begin < text.size()) {
            const auto end = std::min(text.find("::", begin), text.size());
            if (cpp1_names_.contains(text.substr(begin, end - begin))) return bound::cpp1;
            begin = end + 2;
        }
        return bound::other;
    }
    if (binding.kind != binding_kind::declaration) return bound::other;
    if (binding.target->kind == kind::type || binding.target->kind == kind::concept_declaration) {
        return bound::type;
    }
    const auto* value = declaration_of(binding.target->symbol);
    if (value == nullptr || (value->scope != declaration_scope::file &&
                             value->scope != declaration_scope::namespace_scope)) {
        return bound::other;
    }
    if (value->kind == declaration_kind::object) return bound::object;
    return value->kind == declaration_kind::function ? bound::function : bound::other;
}

auto program_layout::alias_held(const ir_declaration& alias) const
    -> std::vector<const scope_model::entry*> {
    auto result = std::vector<const scope_model::entry*>{};
    for (const auto& binding : bindings_.of(alias.symbol)) {
        if (binding.kind != binding_kind::declaration || binding.target == nullptr ||
            binding.target->kind != scope_model::entry_kind::type) {
            continue;
        }
        const auto found = declaration_of_.find(binding.target->symbol);
        if (binding.held || binding.name->use == name_use::qualifier ||
            (found != declaration_of_.end() && !found->second->alias.empty())) {
            result.push_back(binding.target);
        }
    }
    return result;
}

auto program_layout::needs_complete(const ir_declaration& type, symbol_id held) const -> bool {
    const auto target = holder_ids_.find(held);
    if (target == holder_ids_.end()) return false;
    const auto bound = holder_components_.component[target->second];
    auto seen = std::unordered_set<std::size_t>{};
    auto pending = std::vector<std::size_t>{};
    const auto add = [&](const auto& self, const ir_declaration& nested) -> void {
        if (const auto found = holder_ids_.find(nested.symbol);
            found != holder_ids_.end() && holder_components_.component[found->second] >= bound &&
            seen.insert(found->second).second) {
            pending.push_back(found->second);
        }
        for (const auto& member : nested.members) {
            if (is_type(member)) self(self, member);
        }
    };
    add(add, type);
    while (!pending.empty()) {
        const auto node = pending.back();
        pending.pop_back();
        for (const auto next : holder_edges_[node]) {
            if (next == target->second) return true;
            if (holder_components_.component[next] >= bound && seen.insert(next).second) {
                pending.push_back(next);
            }
        }
    }
    return false;
}

auto program_layout::defined_before(const scope_model::entry& target,
                                          std::optional<source_order> before) const -> bool {
    const auto overloads = scopes_.declared(target.scope, target.name);
    if (overloads.empty()) return false;
    return std::ranges::all_of(overloads, [&](const scope_model::entry* entry) {
        const auto found = in_namespace_by_symbol_.find(entry->symbol);
        if (found == in_namespace_by_symbol_.end()) return false;
        const auto* value = found->second;
        if (before && scan_.end_of(*value) >= *before) return false;
        if (const auto known = in_order_.find(value); known != in_order_.end()) {
            return known->second;
        }
        // A function in a cycle is not.
        in_order_.emplace(value, false);
        const auto names_later = [&](const declaration_binding& binding) {
            const auto kind = bound_to(binding);
            if (kind == bound::cpp1 || kind == bound::using_name || kind == bound::type) return true;
            if (binding.kind != binding_kind::declaration) return false;
            const auto* other = declaration_of(binding.target->symbol);
            if (other == nullptr) return false;
            if (other->kind == declaration_kind::function && !other->is_constexpr &&
                deduces_result_type(*other)) {
                return true;
            }
            return (kind == bound::object || kind == bound::function) &&
                !defined_before(*binding.target, std::nullopt);
        };
        const auto result = (value->kind == declaration_kind::object || is_defined_in_place(*value)) &&
            std::ranges::none_of(bindings_.of(value->symbol), names_later) && !names_kept_after(*value);
        in_order_[value] = result;
        return result;
    });
}

auto program_layout::names_late(const ir_declaration& declaration,
                                      const std::unordered_set<symbol_id>& complete,
                                      const ir_declaration* before) const -> bool {
    const auto line = (before == nullptr ? declaration : *before).span.begin.line;
    const auto cpp1_before = [&](std::string_view text) {
        const auto separator = text.rfind("::");
        const auto part = std::string{separator == std::string_view::npos ? text : text.substr(separator + 2)};
        const auto word = neighbors_.words().find(part);
        return !neighbors_.cpp2_names().contains(part) && word != neighbors_.words().end() &&
            word->second.back() < line &&
            (neighbors_.include_lines().empty() || neighbors_.include_lines().back() < line);
    };
    auto constants_end = before == nullptr ? std::pair{0u, 0u} : line_column(before->span.begin);
    if (before != nullptr && declaration.scope == declaration_scope::type_scope) {
        const auto next = std::ranges::upper_bound(neighbors_.lines(), scan_.end_of(*before).first);
        constants_end = next == neighbors_.lines().end() ? std::pair{UINT32_MAX, UINT32_MAX}
                                                 : std::pair{*next, 0u};
    }
    // Through the aliases `followed` not yet followed.
    auto followed = chain<symbol_id>{};
    const auto late_type = [&](const auto& self, const ir_declaration& type) -> bool {
        if (!complete.contains(type.symbol) &&
            (before == nullptr || late_type_of.contains(type.symbol) ||
             line_column(type.span.end) >= line_column(before->span.begin) ||
             (is_type(*before) && needs_complete(*before, type.symbol)))) {
            return true;
        }
        if (type.alias.empty()) return false;
        const auto step = chain<symbol_id>::step{followed, type.symbol};
        return step.entered() && std::ranges::any_of(alias_held(type), [&](const scope_model::entry* held) {
            const auto found = declaration_of_.find(held->symbol);
            return found != declaration_of_.end() && self(self, *found->second);
        });
    };
    const auto named_late = [&](std::string_view name, const scope_model::entry* target) {
        return !cpp1_before(name) &&
            (before == nullptr || target == nullptr || !defined_before(*target, constants_end));
    };
    using kind = scope_model::entry_kind;
    const auto in_type = declaration.scope == declaration_scope::type_scope;
    // A declaration a metafunction generates names nothing late.
    const auto generated = declaration.is_generated || declaration.span.begin.column >= generated_column;
    return (!generated && std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
        const auto& name = binding.name->name;
        if (binding.kind == binding_kind::cpp1) {
            // A header's declaration is declared by its `#include` line.
            const auto& includes = neighbors_.include_lines();
            return binding.target->cpp1->kind != cpp1_model::declaration_kind::function &&
                binding.target->cpp1->kind != cpp1_model::declaration_kind::object &&
                (binding.target->included ? binding.cpp1_line >= line ||
                     (!includes.empty() && includes.back() >= line)
                                          : named_late(name, nullptr));
        }
        if (binding.kind == binding_kind::maybe_cpp1 || binding.kind == binding_kind::unresolved) {
            auto text = std::string_view{name};
            for (std::size_t begin = text.starts_with("::") ? 2 : 0; begin < text.size();) {
                const auto end = std::min(text.find("::", begin), text.size());
                const auto part = text.substr(begin, end - begin);
                if (cpp1_names_.contains(std::string{part}) && named_late(part, nullptr)) return true;
                begin = end + 2;
            }
            return false;
        }
        if (binding.kind != binding_kind::declaration || binding.target == nullptr) return false;
        const auto& target = *binding.target;
        if (const auto* via = binding.name->found;
            via != nullptr && (via->kind == kind::using_name ||
                               (via->kind == kind::namespace_node && !via->target.empty()))) {
            return named_late(name, nullptr);
        }
        const auto found = declaration_of_.find(target.symbol);
        if (found == declaration_of_.end()) return false;
        const auto& other = *found->second;
        if (target.kind == kind::type || target.kind == kind::concept_declaration) {
            return late_type(late_type, other);
        }
        const auto at_namespace_scope = other.scope == declaration_scope::file ||
            other.scope == declaration_scope::namespace_scope;
        if (other.kind == declaration_kind::function && !other.is_constexpr &&
            deduces_result_type(other) && (at_namespace_scope || !in_type)) {
            return true;
        }
        if (!at_namespace_scope) return false;
        if (other.kind == declaration_kind::function || other.kind == declaration_kind::object) {
            return named_late(name, &target);
        }
        return false;
    })) || neighbors_.names_later_cpp1(declaration);
}

auto program_layout::names_kept_after(const ir_declaration& value) const -> bool {
    const auto kept = [&](const ir_declaration& other) {
        if (other.kind == declaration_kind::function && other.is_constexpr) {
            const auto [found, added] = later_cpp1_functions_.try_emplace(&other, false);
            if (added) found->second = neighbors_.names_later_cpp1(other);
            if (found->second) return true;
        }
        return (other.kind == declaration_kind::object || other.is_constexpr) &&
            other.span.begin.line > value.span.begin.line &&
            neighbors_.cpp1_between(value.span.begin.line, other.span.begin.line, other);
    };
    return value.kind == declaration_kind::object &&
        std::ranges::any_of(bindings_.of(value.symbol), [&](const declaration_binding& binding) {
            return may_name_in_namespace(binding, kept);
        });
}

auto program_layout::declaration_naming_line(const ir_declaration& function) const -> std::uint32_t {
    const auto overloads = overload_lines_.find({scopes_.outside(function.symbol).scope, function.name});
    const auto named = unbound_name_lines_.find(function.name);
    return std::max(overloads == overload_lines_.end() ? 0 : overloads->second,
                    named == unbound_name_lines_.end() ? 0 : named->second);
}

auto program_layout::is_defined_in_place(const ir_declaration& declaration) const -> bool {
    const auto named_after = [&] {
        const auto word = neighbors_.words().find(declaration.name);
        return (word != neighbors_.words().end() && word->second.back() > declaration.span.end.line) ||
            declaration_naming_line(declaration) > declaration.span.end.line;
    };
    return declaration.kind == declaration_kind::function &&
        declaration.scope != declaration_scope::type_scope &&
        (declaration.is_constexpr || (deduces_result_type(declaration) && named_after())) &&
        !names_late(declaration, {}, &declaration);
}

auto program_layout::in_type(const ir_declaration& member) const -> bool {
    return member.kind == declaration_kind::function &&
        member.scope == declaration_scope::type_scope &&
        (member.is_constexpr ||
         (deduces_result_type(member) && (neighbors_.words().contains(member.name) ||
                                          declaration_naming_line(member) != 0)));
}

auto program_layout::find_late_members(const ir_declaration& declaration,
                                       const std::unordered_set<symbol_id>& complete,
                                       const declaration_set& aliases_after,
                                       const ir_declaration& outermost, bool templated,
                                       std::vector<const ir_declaration*>& functions,
                                       const enclosing_type* outer) -> void {
    templated = templated || !declaration.template_parameters.empty();
    const auto enclosing = enclosing_type{&declaration, outer};
    for (const auto& member : declaration.members) {
        if (in_type(member)) {
            const auto in_template = templated || !member.template_parameters.empty();
            const auto reads_alias = !in_template && names_one_of(member, aliases_after);
            if (names_late(member, complete, &outermost)) members_defined_late.insert(&member);
            else if ((reads_alias && !deduces_result_type(member)) ||
                     (!in_template &&
                      is_named_return_struct_defined_after(member, &enclosing, &context_))) {
                members_after_type_.insert(&member);
            }
            functions.push_back(&member);
        }
        if (is_type(member)) {
            find_late_members(member, complete, aliases_after, outermost, templated, functions,
                 &enclosing);
        }
    }
}

auto program_layout::find_late_calls(const std::vector<const ir_declaration*>& functions) -> void {
    auto deduced_members = std::multimap<std::string_view, std::size_t>{};
    auto deduced_overloads = std::multimap<std::pair<std::size_t, std::string_view>, std::size_t>{};
    for (std::size_t index = 0; index < functions.size(); ++index) {
        if (deduces_result_type(*functions[index])) {
            deduced_members.emplace(functions[index]->name, index);
            deduced_overloads.emplace(std::pair{scopes_.outside(functions[index]->symbol).scope,
                                                std::string_view{functions[index]->name}}, index);
        }
    }
    // The functions that name each deduced one, and those late at first:
    // named late, or naming a later deduced one.
    auto users = std::vector<std::vector<std::size_t>>(functions.size());
    auto pending = std::vector<std::size_t>{};
    for (std::size_t index = 0; index < functions.size(); ++index) {
        const auto* member = functions[index];
        auto late = members_defined_late.contains(member);
        const auto use = [&](std::size_t other) {
            const auto* callee = functions[other];
            if (callee == member) return false;
            users[other].push_back(index);
            if (line_column(callee->span.begin) > line_column(member->span.begin)) late = true;
            return false;
        };
        for (const auto& binding : bindings_.of(member->symbol)) {
            static_cast<void>(may_name(binding, [&](const scope_model::entry& target) {
                for (auto [entry, last] = deduced_overloads.equal_range({target.scope, target.name});
                     entry != last; ++entry) {
                    use(entry->second);
                }
                return false;
            }, [&](std::string_view name) {
                for (auto [entry, last] = deduced_members.equal_range(name); entry != last; ++entry) {
                    use(entry->second);
                }
                return false;
            }));
        }
        if (late) {
            members_defined_late.insert(member);
            pending.push_back(index);
        }
    }
    while (!pending.empty()) {
        const auto callee = pending.back();
        pending.pop_back();
        for (const auto user : users[callee]) {
            if (members_defined_late.insert(functions[user]).second) pending.push_back(user);
        }
    }
}

auto program_layout::find_types(const ir_declaration& declaration) -> void {
    if (is_type(declaration)) {
        auto complete = std::unordered_set<symbol_id>{};
        const auto collect = [&](const auto& inner, const ir_declaration& type) -> void {
            complete.insert(type.symbol);
            const auto after = nested_types_defined_after(type, &context_,
                                                          &nested_types_defined_late);
            for (const auto& member : type.members) {
                if (is_type(member) && std::ranges::find(after, &member) == after.end()) {
                    inner(inner, member);
                }
            }
        };
        collect(collect, declaration);
        auto aliases_after = declaration_set{};
        const auto collect_aliases = [&](const auto& inner, const ir_declaration& type) -> void {
            for (const auto& member : type.members) {
                if (is_type(member)) inner(inner, member);
                else if (!member.is_lazy &&
                         is_alias_defined_out_of_line(member, &context_)) {
                    aliases_after.insert(member, scopes_);
                }
            }
        };
        collect_aliases(collect_aliases, declaration);
        auto functions = std::vector<const ir_declaration*>{};
        find_late_members(declaration, complete, aliases_after, declaration,
                          false, functions, nullptr);
        find_late_calls(functions);
        return;
    }
    for (const auto& member : declaration.members) find_types(member);
}

auto program_layout::find_early_aliases(const ir_declaration& declaration) -> void {
    if (!is_type(declaration)) {
        for (const auto& member : declaration.members) find_early_aliases(member);
        return;
    }
    auto complete = std::unordered_set<symbol_id>{};
    auto aliases = std::vector<const ir_declaration*>{};
    // The functions defined after the aliases, which they cannot call.
    auto after_aliases = declaration_set{};
    auto ready = true;
    const auto collect = [&](const auto& inner, const ir_declaration& type) -> void {
        complete.insert(type.symbol);
        for (const auto& member : type.members) {
            if (is_type(member)) inner(inner, member);
            else if (members_defined_late.contains(&member)) ready = false;
            else if (members_after_type_.contains(&member)) after_aliases.insert(member, scopes_);
            else if (!member.is_lazy && is_alias_defined_out_of_line(member, &context_)) {
                aliases.push_back(&member);
            }
        }
    };
    collect(collect, declaration);
    if (!ready) return;
    // An alias that names a namespace function, or whose value may call a
    // namespace operator function, waits for its definition.
    const auto calls_function = [&](const ir_declaration& alias) {
        if (std::ranges::any_of(bindings_.of(alias.symbol), [&](const declaration_binding& binding) {
                return bound_to(binding) == bound::function;
            })) {
            return true;
        }
        if (!alias.alias.begin()) return false;
        const auto callees = scan_.operator_targets(alias, source_span{*alias.alias.begin(), alias.span.end});
        const auto free = [](const ir_declaration* function) {
            return function->scope != declaration_scope::type_scope;
        };
        return std::ranges::any_of(callees.functions, free) ||
            std::ranges::any_of(callees.any_named, [&](const std::string& name) {
                return std::ranges::any_of(scan_.operators().named(name), free);
            });
    };
    auto early = std::unordered_map<symbol_id, const ir_declaration*>{};
    for (const auto* alias : aliases) {
        if (!names_late(*alias, complete) && !calls_function(*alias) &&
            !names_one_of(*alias, after_aliases)) {
            early.emplace(alias->symbol, alias);
        }
    }
    // Nor is one that names another of them defined after the type.
    const auto names_later = [&](const ir_declaration& alias) {
        return std::ranges::any_of(bindings_.of(alias.symbol), [&](const declaration_binding& binding) {
            return binding.target != nullptr && binding.target->symbol != alias.symbol &&
                !early.contains(binding.target->symbol) &&
                std::ranges::any_of(aliases, [&](const ir_declaration* other) {
                    return other->symbol == binding.target->symbol;
                });
        });
    };
    for (auto changed = true; changed;) {
        changed = std::erase_if(early, [&](const auto& entry) { return names_later(*entry.second); }) > 0;
    }
    for (const auto* alias : aliases) {
        if (early.contains(alias->symbol)) aliases_defined_early.insert(alias);
    }
}

auto program_layout::named_with_aliases(const ir_declaration& declaration) const
    -> std::vector<const ir_declaration*> {
    auto named = std::vector<const ir_declaration*>{&declaration};
    for (std::size_t index = 0; index < named.size(); ++index) {
        for (auto [entry, last] = aliases_of_.equal_range(named[index]->symbol); entry != last;
             ++entry) {
            if (std::ranges::find(named, entry->second) == named.end()) {
                named.push_back(entry->second);
            }
        }
    }
    return named;
}


rendered_names::rendered_names(const cpp1_neighbors& neighbors, const scope_model& scopes,
                               const declaration_bindings& bindings,
                               const function_expressions& expressions)
    : neighbors_{neighbors}, scopes_{scopes}, bindings_{bindings}, expressions_{expressions} {}

auto rendered_names::names_in(const line_text& rendered) const -> std::set<std::string> {
    auto names = std::set<std::string>{};
    for (const auto& piece : rendered.pieces()) {
        const auto& text = piece.text;
        // Whether the word at hand is qualified by `cpp2::`, a runtime name
        // such as `cpp2::impl::in`, which no declaration names.
        auto runtime = false;
        for (std::size_t at = 0; at < text.size();) {
            // A literal or comment names nothing.
            if (const auto lexeme = detail::lexeme_at(text, at);
                lexeme.kind != detail::lexeme_kind::none) {
                at = std::max(lexeme.end, at + 1);
                continue;
            }
            const auto first = static_cast<unsigned char>(text[at]);
            if (!std::isalnum(first) && first != '_') {
                ++at;
                continue;
            }
            auto end = at;
            while (end < text.size() &&
                   (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_')) {
                ++end;
            }
            const auto qualified = at >= 3 && text.compare(at - 2, 2, "::") == 0 &&
                (detail::is_identifier_continue(text[at - 3]) || text[at - 3] == '>');
            const auto word = std::string_view{text}.substr(at, end - at);
            runtime = qualified ? runtime : word == "cpp2";
            if (!std::isdigit(first) && !(qualified && runtime)) {
                const auto name = std::string_view{text}.substr(at, end - at);
                if (const auto found = expressions_.source_names().find(name);
                    found != expressions_.source_names().end()) {
                    names.insert(found->second.begin(), found->second.end());
                }
                else names.emplace(name);
                // `cpp2_class` renders the name `class`.
                if (constexpr auto escape = std::string_view{"cpp2_"};
                    name.starts_with(escape) && is_escapable_cpp1_name(name.substr(escape.size()))) {
                    names.emplace(name.substr(escape.size()));
                }
            }
            at = end;
        }
    }
    // A macro names the words of its definition.
    neighbors_.add_macro_words(names);
    return names;
}

auto rendered_names::own_names(const ir_declaration& declaration) const
    -> std::set<std::string> {
    auto names = std::set<std::string>{declaration.name};
    if (is_type(declaration)) {
        for (const auto& member : declaration.members) names.insert(member.name);
    }
    // A name qualified as another declaration's, `::k` or `n::k`, in the
    // text of `declaration` or of a declaration nested in it.
    const auto erase_qualified = [&](const ir_declaration& value) {
        for (const auto& binding : bindings_.of(value.symbol)) {
            const auto& name = binding.name->name;
            const auto last = name.rfind("::");
            const auto* target = binding.name->found;
            if (last == std::string::npos ||
                (target != nullptr && scopes_.enclosing_namespace(target->scope) != target->scope)) {
                continue;
            }
            names.erase(name.substr(last + 2));
        }
    };
    erase_qualified(declaration);
    ir_detail::visit_declarations(declaration.members, erase_qualified);
    return names;
}

type_heads::type_heads(const ir_program& program, const program_layout& layout,
                       const cpp1_neighbors& neighbors, const declaration_bindings& bindings)
    : declarations_{program}, layout_{layout}, neighbors_{neighbors}, bindings_{bindings} {
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        if (!is_concept(declaration)) return;
        concepts_.insert(declaration.symbol);
    });
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        if (is_type(declaration) && !named_concepts(declaration, false, true).empty()) {
            constrained_.insert(declaration.symbol);
        }
    });
    // A type whose template head names what a later Cpp1 line declares, or
    // may, as `Made` of a later `MAKE(Made);`, is declared with its definition.
    const auto head_names_later = [&](const auto& self, const ir_declaration& declaration,
                                      const std::string& space) -> void {
        if (is_type(declaration) &&
            std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
                return binding.piece == binding_piece::template_head &&
                    neighbors_.later_declaration(binding, declaration.span.begin.line, space) != 0;
            })) {
            heads_named_late_.insert(&declaration);
        }
        if (!is_namespace(declaration) && !is_type(declaration)) return;
        const auto inner = !is_namespace(declaration) ? space
            : space.empty() ? declaration.name : space + "::" + declaration.name;
        for (const auto& member : declaration.members) self(self, member, inner);
    };
    for (const auto& declaration : declarations_) head_names_later(head_names_later, declaration, std::string{});
    using bound = program_layout::bound;
    // What a concept names late: a function, what a using-declaration or
    // namespace alias names, a constrained type, or a Cpp2 type it needs
    // complete, as `Z::k`, `sizeof(Z)` or a template parameter's default
    // value do.
    const auto names_late = [&](const ir_declaration& value, const declaration_binding& binding) {
        const auto kind = layout_.bound_to(binding);
        if (kind == bound::using_name || kind == bound::function) return true;
        if (kind != bound::type) return false;
        if (constrained_.contains(binding.target->symbol) ||
            (binding.name->use == name_use::qualifier && !binding.target->is_template)) {
            return true;
        }
        if (binding.piece == binding_piece::template_head) {
            return head_part_of(value, binding.name->span.begin) == head_part::default_value;
        }
        return is_size_operand(value.body, binding.name->span.begin);
    };
    auto late = std::vector<symbol_id>{};
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        if (!is_concept(declaration)) return;
        for (const auto concept_symbol : named_concepts(declaration, false)) {
            users_[concept_symbol].push_back(declaration.symbol);
        }
        if (neighbors_.binds_cpp1(declaration, [](const declaration_binding&) { return true; }) ||
            std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
                return names_late(declaration, binding);
            })) {
            late.push_back(declaration.symbol);
        }
    });
    add_dependent_concepts(std::move(late));
    // So is a type whose template head or `requires` clause calls a UFCS
    // function object, which the dependency graph orders.
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        if (is_type(declaration) &&
            calls_ufcs_object(bindings_, declaration, true)) {
            heads_named_late_.insert(&declaration);
        }
    });
}

auto type_heads::named_concepts(const ir_declaration& declaration, bool head, bool signature) const
    -> std::vector<symbol_id> {
    auto result = std::vector<symbol_id>{};
    for (const auto& binding : bindings_.of(declaration.symbol)) {
        if (binding.kind == binding_kind::declaration && binding.target != nullptr &&
            (!head || binding.piece == binding_piece::template_head) &&
            (!signature || binding.piece == binding_piece::template_head ||
             binding.piece == binding_piece::signature) &&
            concepts_.contains(binding.target->symbol)) {
            result.push_back(binding.target->symbol);
        }
    }
    return result;
}

auto type_heads::add_dependent_concepts(std::vector<symbol_id> pending) -> void {
    while (!pending.empty()) {
        const auto symbol = pending.back();
        pending.pop_back();
        if (!late_concepts_.insert(symbol).second) continue;
        if (const auto found = users_.find(symbol); found != users_.end()) {
            pending.insert(pending.end(), found->second.begin(), found->second.end());
        }
    }
}

auto type_heads::add_late_concepts(const std::vector<const ir_declaration*>& late) -> void {
    auto pending = std::vector<symbol_id>{};
    for (const auto* declaration : late) pending.push_back(declaration->symbol);
    add_dependent_concepts(std::move(pending));
}

auto type_heads::is_constrained_type(const ir_declaration& declaration) const -> bool {
    return constrained_.contains(declaration.symbol);
}

auto type_heads::names_in_head(const ir_declaration& declaration, bool defaults,
                               const auto& predicate) const -> bool {
    return std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
        return binding.piece == binding_piece::template_head &&
            (head_part_of(declaration, binding.name->span.begin) != head_part::other) == defaults &&
            predicate(binding, layout_.bound_to(binding));
    });
}

auto type_heads::has_late_head(const ir_declaration& declaration) const -> bool {
    using bound = program_layout::bound;
    return names_in_head(declaration, false, [](const declaration_binding&, bound kind) {
        return kind != bound::other && kind != bound::type;
    });
}

auto type_heads::is_declared_at_definition(const ir_declaration& declaration) const -> bool {
    if (!is_type(declaration)) return false;
    if (heads_named_late_.contains(&declaration)) return true;
    using bound = program_layout::bound;
    // What a later Cpp1 line or `#include` declares, or may, is late too.
    const auto names_late = [&](const declaration_binding& binding, bound kind) {
        return kind == bound::using_name || kind == bound::function ||
            ((binding.kind == binding_kind::cpp1 || binding.kind == binding_kind::maybe_cpp1) &&
             binding.cpp1_line > declaration.span.begin.line);
    };
    if (neighbors_.binds_cpp1(declaration, [](const declaration_binding& binding) {
            return binding.piece == binding_piece::template_head;
        }) ||
        names_in_head(declaration, false, names_late) || names_in_head(declaration, true, names_late) ||
        std::ranges::any_of(named_concepts(declaration, true), [&](symbol_id concept_symbol) {
            return late_concepts_.contains(concept_symbol);
        })) {
        return true;
    }
    // A default type needs complete only the types that qualify names in it.
    return !is_constrained_type(declaration) &&
        (names_in_head(declaration, false, [](const declaration_binding&, bound kind) {
             return kind == bound::type;
         }) ||
         std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
             const auto part = head_part_of(declaration, binding.name->span.begin);
             return binding.piece == binding_piece::template_head && layout_.bound_to(binding) == bound::type &&
                 (part == head_part::default_value ||
                  (part == head_part::default_type && binding.name->use == name_use::qualifier));
         }));
}

auto type_heads::has_late_defaults(const ir_declaration& declaration) const -> bool {
    return names_in_head(declaration, true, [](const declaration_binding&, program_layout::bound kind) {
        return kind != program_layout::bound::other;
    });
}

auto declaration_forms::type_declarations(const ir_declaration& declaration, type_stage stage) const
    -> line_text {
    // A namespace that a using-directive names is declared, even if empty.
    const auto in_stage = [&](const ir_declaration& value) {
        if (is_namespace(value)) {
            return stage == type_stage::early && layout_.directive_namespaces.contains(value.name);
        }
        if (!is_type(value)) return false;
        if (heads_.is_declared_at_definition(value)) return false;
        if (heads_.is_constrained_type(value)) return stage == type_stage::late;
        if (heads_.has_late_head(value)) return stage == type_stage::defaults;
        return stage == type_stage::early ||
            (stage == type_stage::defaults && heads_.has_late_defaults(value));
    };
    // Each declaration begins on its source line, and its parameters on theirs.
    const auto on_line = [&](line_text text) {
        auto result = line_text{};
        auto lines = std::uint32_t{0};
        for (const auto& piece : text.pieces()) {
            lines += static_cast<std::uint32_t>(std::ranges::count(piece.text, '\n'));
        }
        result.begin_line(declaration.span.begin.line,
                          std::max(declaration.span.begin.line + lines, declaration.requires_span.end.line));
        result.append(std::move(text));
        result += "\n";
        return result;
    };
    if (!is_namespace(declaration) && in_stage(declaration)) {
        if (is_type(declaration)) {
            const auto with_defaults = stage != type_stage::early ||
                heads_.is_constrained_type(declaration) || !heads_.has_late_defaults(declaration);
            return on_line(tagged_declaration(declaration, [&] {
                return render_template_prefix(declaration, &context_, &scopes_, with_defaults) +
                    render_constraint(declaration, &context_, &scopes_) + "struct " +
                    declared_name(declaration) + ";";
            }));
        }
        return on_line(render_function_declaration(declaration, &context_, &scopes_, returns_space_));
    }
    if (!is_namespace(declaration) || !namespace_contains(declaration, in_stage)) return {};
    const auto& [begin, end] = declaration.span;
    auto result = line_text{};
    result.begin_line(begin.line, begin.line);
    result.append(lowering_detail::tagged_text(namespace_head(declaration.name) + " {",
                                               declaration_node(declaration)));
    result += "\n";
    for (const auto& member : declaration.members) result.append(type_declarations(member, stage));
    result.begin_line(end.line, end.line);
    result.append(lowering_detail::tagged_text("}", declaration_node(declaration)));
    result += "\n";
    return result;
}

auto declaration_forms::definition(const ir_declaration& declaration,
                                   const ir_declaration* ahead_of, bool late) const -> line_text {
    if (!late && layout_.types_defined_late.contains(&declaration)) return {};
    auto options = options_;
    options.defined_ahead_of = ahead_of;
    // A function defined in place is first declared there.
    if (layout_.is_defined_in_place(declaration)) {
        options.first_declaration = true;
        auto result = line_text{render_named_return_struct(declaration, &context_, false, {}, returns_space_)};
        result.append(render_declaration(declaration, options));
        return result;
    }
    if (declaration.kind == declaration_kind::function) {
        return layout_.declared_at_definition.contains(&declaration)
            ? std::string{} : render_function_declaration(declaration, &context_, &scopes_, returns_space_);
    }
    if (is_concept(declaration)) {
        return heads_.is_late_concept(declaration)
            ? render_declaration(declaration, options) : line_text{};
    }
    if (layout_.constants_defined_late.contains(&declaration) ||
        layout_.declared_at_definition.contains(&declaration)) {
        return {};
    }
    if (is_deferred_object(declaration)) {
        return tagged_declaration(declaration, [&] {
            const auto name = declared_name(declaration);
            return "extern " + (declaration.is_lazy
                ? render_lazy_declarator(declaration.type, name, &context_)
                : render_cpp1_type_declaration(declaration.type, name, &context_)) + ";";
        });
    }
    auto result = line_text{};
    if (heads_.is_declared_at_definition(declaration)) {
        result += tagged_declaration(declaration, [&] {
            return render_template_prefix(declaration, &context_, &scopes_) +
                render_constraint(declaration, &context_, &scopes_) + "struct " +
                declared_name(declaration) + ";";
        }) + "\n";
        result.begin_line(declaration.span.begin.line);
    }
    result.append(render_declaration(declaration, options,
                                     member_mode::declaration));
    if (is_type(declaration)) {
        render_nested_types_defined_after(declaration, options,
                                          member_mode::declaration, result);
        render_named_return_structs_defined_after(declaration, options, result);
        auto aliases = std::vector<line_chunk>{};
        render_out_of_line_members(declaration, options, aliases, true);
        // The functions read the aliases.
        std::ranges::stable_partition(aliases, [](const line_chunk& chunk) {
            return chunk.declaration->kind != declaration_kind::function;
        });
        for (auto& alias : aliases) {
            result += "\n";
            result.begin_line(alias.line, alias.end_line);
            result.append(std::move(alias.text));
        }
    }
    return result;
}


early_definitions::early_definitions(const ir_program& program, type_heads& heads, const declaration_forms& forms,
                                     const cpp1_neighbors& neighbors,
                                     const scope_model& scopes, const declaration_bindings& bindings,
                                     const lowering_options& options, std::uint32_t code_begin)
    : declarations_{program}, heads_{heads}, forms_{forms},
      neighbors_{neighbors}, scopes_{scopes}, bindings_{bindings}, options_{options},
      code_begin_{code_begin} {
    {
        auto path = std::vector<const ir_declaration*>{};
        const auto collect = [&](const auto& self, const ir_declaration& declaration) -> void {
            if (is_concept(declaration) && !heads_.is_late_concept(declaration)) {
                concepts_.push_back({&declaration, path});
            }
            if (!is_namespace(declaration)) return;
            path.push_back(&declaration);
            for (const auto& member : declaration.members) self(self, member);
            path.pop_back();
        };
        for (const auto& declaration : declarations_) collect(collect, declaration);
    }
    for (std::size_t index = 0; index < concepts_.size(); ++index) {
        concept_of_.emplace(concepts_[index].declaration->symbol, index);
    }
    auto path = std::vector<const ir_declaration*>{};
    const auto collect = [&](const auto& self, const ir_declaration& declaration) -> void {
        if ((declaration.kind == declaration_kind::type ||
             declaration.kind == declaration_kind::object) && !declaration.alias.empty()) {
            candidates_.emplace(declaration.name, namespace_member{&declaration, path});
        }
        if (is_type(declaration) && (heads_.is_constrained_type(declaration) ||
                heads_.has_late_head(declaration) || heads_.is_declared_at_definition(declaration) ||
                std::ranges::any_of(declaration.template_parameters,
                    [](const auto& parameter) { return parameter.has_default(); }))) {
            types_declared_late_.insert(declaration.symbol);
        }
        if (!is_namespace(declaration)) return;
        path.push_back(&declaration);
        for (const auto& member : declaration.members) self(self, member);
        path.pop_back();
    };
    for (const auto& declaration : declarations_) collect(collect, declaration);
    for (const auto& [name, item] : candidates_) candidate_of_.emplace(item.declaration->symbol, &item);
}

auto early_definitions::named_candidates(const ir_declaration& declaration, bool head) const
    -> std::vector<candidate_group> {
    auto groups = std::vector<candidate_group>{};
    const auto position = [](const namespace_member* item) {
        return line_column(item->declaration->span.begin);
    };
    auto seen = std::unordered_set<const namespace_member*>{};
    for (const auto& binding : bindings_.of(declaration.symbol)) {
        if (binding.kind != binding_kind::declaration || binding.target == nullptr ||
            (head && binding.piece != binding_piece::template_head)) {
            continue;
        }
        const auto found = candidate_of_.find(binding.target->symbol);
        if (found == candidate_of_.end() || seen.contains(found->second)) continue;
        auto group = candidate_group{found->second};
        seen.insert(found->second);
        for (const auto* entry : scopes_.declared(binding.target->scope, binding.target->name)) {
            if (const auto other = candidate_of_.find(entry->symbol);
                other != candidate_of_.end() && seen.insert(other->second).second) {
                group.push_back(other->second);
            }
        }
        std::ranges::sort(group, {}, position);
        groups.push_back(std::move(group));
    }
    std::ranges::sort(groups, {}, [&](const candidate_group& group) { return position(group.front()); });
    return groups;
}

auto early_definitions::aliases_type_here(const ir_declaration& alias) const -> bool {
    // Candidates that name each other, back to one being followed, are taken
    // to alias a type declared here.
    const auto step = chain<const ir_declaration*>::step{aliasing_, &alias};
    if (!step.entered()) return true;
    using kind = scope_model::entry_kind;
    for (const auto& binding : bindings_.of(alias.symbol)) {
        if (binding.kind != binding_kind::declaration || binding.target == nullptr) continue;
        const auto& target = *binding.target;
        if (const auto found = candidate_of_.find(target.symbol); found != candidate_of_.end()) {
            const auto& named = *found->second->declaration;
            if (named.kind == declaration_kind::type && aliases_type_here(named)) return true;
        }
        else if (target.kind == kind::type || target.kind == kind::concept_declaration) {
            return true;
        }
    }
    return false;
}

auto early_definitions::decide_early(const ir_declaration& declaration) -> nested_call<bool> {
    if (const auto found = early_.find(&declaration); found != early_.end()) {
        co_return found->second;
    }
    early_[&declaration] = false;
    if (neighbors_.cpp1_between(static_cast<std::uint32_t>(code_begin_ + 1),
                     declaration.span.begin.line, declaration)) {
        co_return false;
    }
    // A UFCS function object, and what names a declaration of a later Cpp1
    // line, are ordered by the dependency graph.
    if (calls_ufcs_object(bindings_, declaration) ||
        neighbors_.names_later_declaration(declaration, candidate_of_.at(declaration.symbol)->path)) {
        co_return false;
    }
    // It names no function, object, concept, using-declaration, namespace
    // alias or declaration of a Cpp1 line, other than a candidate, and, unless it is a type alias,
    // which needs only declared what it does not name a member of, no type;
    // no type declared late, nor one a Cpp1 line specializes.
    using kind = scope_model::entry_kind;
    const auto is_alias_type = declaration.kind == declaration_kind::type;
    auto complete = std::unordered_set<symbol_id>{};
    for (const auto& binding : bindings_.of(declaration.symbol)) {
        if (binding.kind == binding_kind::cpp1 && !binding.target->included) co_return false;
        if (const auto* via = binding.name->found;
            via != nullptr && (via->kind == kind::using_name ||
                               (via->kind == kind::namespace_node && !via->target.empty()))) {
            co_return false;
        }
        if (binding.kind != binding_kind::declaration || binding.target == nullptr) continue;
        const auto& target = *binding.target;
        if (candidate_of_.contains(target.symbol)) {
            if (binding.need == binding_need::complete) complete.insert(target.symbol);
            continue;
        }
        switch (target.kind) {
        case kind::function:
        case kind::object:
        case kind::concept_declaration:
            co_return false;
        case kind::type:
            if (types_declared_late_.contains(target.symbol) || binding.cpp1_line != 0 ||
                !is_alias_type || binding.need == binding_need::complete) {
                co_return false;
            }
            break;
        default:
            break;
        }
    }
    // It names each candidate, or one of its others, defined early, and not
    // one that needs complete an alias of a type declared here.
    for (const auto& group : named_candidates(declaration, false)) {
        if (std::ranges::any_of(group, [&](const namespace_member* item) {
                return complete.contains(item->declaration->symbol);
            }) &&
            std::ranges::any_of(group, [&](const namespace_member* item) {
                return item->declaration->kind == declaration_kind::type &&
                    aliases_type_here(*item->declaration);
            })) {
            co_return false;
        }
        auto any = false;
        for (auto item = group.begin(); item != group.end() && !any; ++item) {
            any = co_await decide_early(*(*item)->declaration);
        }
        if (!any) co_return false;
    }
    co_return early_[&declaration] = true;
}

auto early_definitions::define(const namespace_member& root) -> std::vector<emitted> {
    auto result = std::vector<emitted>{};
    auto texts = std::map<const namespace_member*, line_text>{};
    visit_needs_first(&root,
        [&](const namespace_member* item) {
            const auto& declaration = *item->declaration;
            if (moved_.contains(&declaration) || !run_nested(decide_early(declaration))) return false;
            moved_.insert(&declaration);
            early_objects_.insert(&declaration);
            return true;
        },
        [&](const namespace_member* item) {
            const auto& declaration = *item->declaration;
            auto text = forms_.definition(declaration);
            auto needs = std::vector<const namespace_member*>{};
            for (const auto& group : named_candidates(declaration, false)) {
                needs.insert(needs.end(), group.begin(), group.end());
            }
            texts.emplace(item, std::move(text));
            return std::optional{std::move(needs)};
        },
        [&](const namespace_member* item) {
            result.push_back({item, std::move(texts.extract(item).mapped())});
        });
    return result;
}

auto early_definitions::define_named_by(const ir_declaration& declaration) -> std::vector<emitted> {
    auto result = std::vector<emitted>{};
    for (const auto& group : named_candidates(declaration, !is_concept(declaration))) {
        for (const auto* item : group) {
            for (auto& value : define(*item)) result.push_back(std::move(value));
        }
    }
    return result;
}

auto early_definitions::type_aliases() const -> std::vector<const namespace_member*> {
    auto aliases = std::vector<const namespace_member*>{};
    for (const auto& [name, item] : candidates_) {
        if (item.declaration->kind == declaration_kind::type) aliases.push_back(&item);
    }
    std::ranges::sort(aliases, {}, [&](const namespace_member* item) {
        return line_column(item->declaration->span.begin);
    });
    return aliases;
}

auto early_definitions::decide_late_heads() -> void {
    // A concept that names a type alias or constant not defined early, calls
    // a UFCS function object or names a declaration of a later Cpp1 line,
    // which the dependency graph orders, or such a concept, is defined in
    // source order after it.
    auto late = std::vector<const ir_declaration*>{};
    for (const auto& [concept_declaration, path] : concepts_) {
        if (heads_.is_late_concept(*concept_declaration)) continue;
        if (calls_ufcs_object(bindings_, *concept_declaration) ||
            neighbors_.names_later_declaration(*concept_declaration, path) ||
            names_late_candidate(named_candidates(*concept_declaration, false))) {
            late.push_back(concept_declaration);
        }
    }
    heads_.add_late_concepts(late);
    // A type whose template head, `requires` clause or template parameter
    // defaults name such an alias or constant is declared with its definition.
    ir_detail::visit_declarations(declarations_, [&](const ir_declaration& declaration) {
        if (!is_type(declaration)) return;
        if (names_late_candidate(named_candidates(declaration, true))) {
            heads_.add_head_named_late(declaration);
        }
    });
}

auto early_definitions::concepts_in_order() const -> std::vector<emitted> {
    auto result = std::vector<emitted>{};
    auto emitted_concepts = std::set<const ir_declaration*>{};
    auto texts = std::map<std::size_t, line_text>{};
    for (std::size_t index = 0; index < concepts_.size(); ++index) {
        if (heads_.is_late_concept(*concepts_[index].declaration)) continue;
        visit_needs_first(index,
            [&](std::size_t each) { return emitted_concepts.insert(concepts_[each].declaration).second; },
            [&](std::size_t each) {
                const auto& concept_declaration = *concepts_[each].declaration;
                auto text = render_declaration(concept_declaration, options_);
                auto needs = std::vector<std::size_t>{};
                for (const auto& binding : bindings_.of(concept_declaration.symbol)) {
                    if (binding.kind != binding_kind::declaration || binding.target == nullptr) continue;
                    if (const auto found = concept_of_.find(binding.target->symbol);
                        found != concept_of_.end() && std::ranges::find(needs, found->second) == needs.end()) {
                        needs.push_back(found->second);
                    }
                }
                texts.emplace(each, std::move(text));
                return std::optional{std::move(needs)};
            },
            [&](std::size_t each) {
                result.push_back({&concepts_[each], std::move(texts.extract(each).mapped())});
            });
    }
    return result;
}

auto early_definitions::names_late_candidate(const std::vector<candidate_group>& groups) const -> bool {
    return std::ranges::any_of(groups, [&](const candidate_group& group) {
        return std::ranges::none_of(group, [&](const namespace_member* item) {
            return early_objects_.contains(item->declaration);
        });
    });
}

}
