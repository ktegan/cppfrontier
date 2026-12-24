#include "cpp1_neighbors.hpp"

#include <algorithm>
#include <cctype>
#include <limits>

#include "ir_walk.hpp"
#include "source_nodes.hpp"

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
        auto name = detail::simple_name(binding.name->name);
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

auto cpp1_neighbors::binds_cpp1(const ir_declaration& declaration,
                                std::optional<binding_piece> piece) const -> bool {
    const auto line = declaration.span.begin.line;
    return std::ranges::any_of(bindings_.of(declaration.symbol), [&](const declaration_binding& binding) {
        if ((piece && binding.piece != *piece) || binding.name->use == name_use::member ||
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

}
