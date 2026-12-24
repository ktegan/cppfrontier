#include "declaration_bindings.hpp"

#include <cppfrontier/pipeline.hpp>
#include <cppfrontier/type.hpp>

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <unordered_set>

#include "cpp1_expression_renderer.hpp"
#include "generated_members.hpp"
#include "ir_walk.hpp"

namespace cppfrontier {

namespace {

using position_key = std::pair<std::uint32_t, std::uint32_t>;

auto key(source_position value) -> position_key { return {value.line, value.column}; }

// How a use within a declaration's text reads what it names.
enum class use_context : std::uint8_t {
    held,         // a type held whole: an object's, a value parameter's or a result type
    indirect,     // a type behind a pointer or in a function type, or a concept constraint
    constant,     // a constant expression: a template argument, a `requires` clause, a
                  // constant's value or a constexpr function's body
    evaluated,    // run-time code
    unevaluated,  // `decltype`
    requirement,  // a requires-expression, checked where its constraint is satisfied
    requirement_argument,  // a template argument in a requirement, a constant there
    alias,        // an alias's or using-declaration's value, which names what it aliases
};

// A part of a declaration's text, [begin, end), and how it uses names; or,
// for an owner, the whole text of a declaration whose names it binds.
struct context_range final {
    position_key begin;
    position_key end;
    std::size_t owner = 0;
    binding_piece piece = binding_piece::body;
    use_context context = use_context::evaluated;
    bool is_owner = false;
    // Its names are held whole by an object of the type (`declaration_binding::held`).
    bool holds = false;
    // For a part of a template argument held whole where the template holds
    // it, the condition on that (`binding_builder::argument_condition`).
    std::size_t condition = static_cast<std::size_t>(-1);
    // Its names are held only through a template that may not hold them
    // (`declaration_binding::held_softly`).
    bool softly = false;
};

auto is_local(const scope_model::entry& value) -> bool {
    using kind = scope_model::entry_kind;
    return value.kind == kind::parameter || value.kind == kind::statement_parameter ||
        value.kind == kind::template_parameter || value.declaring_statement != nullptr ||
        value.declared_parameter != nullptr || value.is_expression_binding;
}

// Whether `type` names a template neither of the standard library nor a
// Cpp1 reference, which may hold its arguments whole or not.
auto may_hold_arguments(const type_id& type) -> bool {
    if (type.components.empty() || type.components.front().identifier == "std") return false;
    return type.components.size() != 1 || (type.components.front().identifier != "cpp1_ref" &&
                                            type.components.front().identifier != "cpp1_rvalue_ref");
}

// Whether an object of `type` holds its template argument `index` whole:
// each of a standard template that holds its arguments, the function
// objects of a standard container, from the first that the container holds
// (its hasher or comparator), and each of a template that may hold them.
auto holds_arguments(const type_id& type, std::size_t index) -> bool {
    static constexpr auto holders = std::array<std::string_view, 7>{
        "optional", "variant", "expected", "pair", "tuple", "array", "type_identity_t"};
    static constexpr auto function_objects = std::array<std::pair<std::string_view, std::size_t>, 9>{{
        {"map", 2}, {"multimap", 2}, {"set", 1}, {"multiset", 1}, {"unordered_map", 2},
        {"unordered_multimap", 2}, {"unordered_set", 1}, {"unordered_multiset", 1},
        {"priority_queue", 2}}};
    if (may_hold_arguments(type)) return true;
    if (type.components.size() != 2 || type.components.front().identifier != "std") return false;
    const auto& name = type.components.back().identifier;
    if (std::ranges::find(holders, name) != holders.end()) return true;
    const auto found = std::ranges::find(function_objects, name, &std::pair<std::string_view, std::size_t>::first);
    return found != function_objects.end() && index >= found->second;
}

// The token ranges of the unevaluated operands in `text`, and their
// contexts: of `decltype`, of `sizeof` and `alignof` when `sizes` (a type
// held whole), each after its operator and `(`, and the requires-expressions,
// each followed by the template arguments in it.
struct operand_range final {
    std::size_t first = 0;
    std::size_t last = 0;
    use_context context = use_context::unevaluated;
};

auto operator_operands(const expression_text& text, bool sizes) -> std::vector<operand_range> {
    auto result = std::vector<operand_range>{};
    const auto arguments = [&](const auto& self, const expression& node) -> void {
        if (node.kind == expression_kind::name) {
            for (const auto& child : node.children) {
                result.push_back({child.first, child.last, use_context::requirement_argument});
            }
            return;
        }
        for (const auto& child : node.children) self(self, child);
    };
    const auto visit = [&](const auto& self, const expression& node) -> void {
        if (node.kind == expression_kind::requires_expression) {
            result.push_back({node.first, node.last, use_context::requirement});
            arguments(arguments, node);
            return;
        }
        if (node.kind == expression_kind::call && node.children.size() == 2 &&
            node.children.front().kind == expression_kind::name &&
            node.children.front().last == node.children.front().first + 1) {
            const auto& word = text.tokens[node.children.front().first].text;
            if (word == "decltype" || (sizes && (word == "sizeof" || word == "alignof"))) {
                result.push_back({node.children.back().first, node.children.back().last,
                                  word == "decltype" ? use_context::unevaluated : use_context::held});
                return;
            }
        }
        for (const auto& child : node.children) self(self, child);
    };
    visit(visit, text.root);
    return result;
}

// Tokens [first, last) of `text` as text, each token in `skipped` as `0`.
auto token_text(const expression_text& text, std::size_t first, std::size_t last,
                std::span<const operand_range> skipped = {}) -> std::string {
    auto result = std::string{};
    for (auto index = first; index < last; ++index) {
        const auto& token = text.tokens[index];
        if (index != first) result += token.leading;
        const auto inside = std::ranges::any_of(skipped, [&](const auto& range) {
            return index >= range.first && index < range.last;
        });
        result += inside ? "0" : token.spelling.empty() ? token.text : token.spelling;
    }
    return result;
}

class binding_builder final {
public:
    binding_builder(const ir_program& program, const scope_model& scopes,
                    bool checked_arithmetic)
        : cpp1_{program.cpp1}, scopes_{scopes}, checked_arithmetic_{checked_arithmetic} {
        for (const auto& line : cpp1_.lines) {
            if (line.opaque) {
                first_opaque_ = line.number;
                break;
            }
        }
        // A special member a written type gets without one written, as its
        // default constructor, has the type's span and names nothing; a
        // member a metafunction generated may have its type's span too.
        auto implicit = std::unordered_set<const ir_declaration*>{};
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
            if (is_function_expression_name(value.name)) function_expressions_.emplace(value.name, value.span);
            for (const auto& member : value.members) {
                if (key(member.span.begin) == key(value.span.begin) &&
                    key(member.span.end) == key(value.span.end)) {
                    implicit.insert(&member);
                }
            }
        });
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
            if (value.symbol != invalid_symbol) declarations_.emplace(value.symbol, &value);
        });
        // A declaration whose text has no source position, as one a
        // metafunction generated, and those nested in it, are bound by
        // lookup inside it.
        const auto visit = [&](const auto& self, const std::vector<ir_declaration>& list,
                               bool located, const ir_declaration* parent) -> void {
            for (const auto& value : list) {
                const auto inner = located || value.is_generated ||
                    value.span.begin.column >= generated_column;
                self(self, value.members, inner, &value);
                if (value.symbol != invalid_symbol && (inner || !implicit.contains(&value)) &&
                    !is_function_expression_name(value.name)) {
                    // A metafunction may also replace a declaration's value, as `@trait`
                    // makes its type a concept.
                    if (inner || (!value.body.empty() && !value.body.position_of(0))) {
                        add_located_owner(value, parent);
                    }
                    else add_owner(value);
                }
            }
        };
        visit(visit, program.declarations, false, nullptr);
    }

    // The texts of the declarations bound by lookup, each looked up at its point.
    [[nodiscard]] auto texts() const -> const std::vector<located_text>& { return texts_; }

    // The bindings of `names` and of `located`, the names of `texts()`, each
    // text's ending at its entry of `ends`, grouped by owner, with each
    // owner's range; and those of the owners' uses of themselves so too.
    auto bind(const std::vector<name_resolution>& names, const std::vector<name_resolution>& located,
              const std::vector<std::size_t>& ends, std::deque<name_resolution>& macro_words,
              std::vector<declaration_binding>& bindings, binding_ranges& ranges,
              std::vector<declaration_binding>& self_uses, binding_ranges& self_ranges) -> void {
        std::ranges::sort(ranges_, [](const context_range& left, const context_range& right) {
            if (left.begin != right.begin) return left.begin < right.begin;
            if (left.end != right.end) return right.end < left.end;
            return left.is_owner && !right.is_owner;
        });
        // A fundamental type's name, as `int`, and `_` name no declaration,
        // nor does a function expression's, which its enclosing declaration's
        // text holds.
        const auto names_any = [](const name_resolution& value) {
            return value.target != nullptr ||
                (value.name != "_" && !is_function_expression_name(value.name) &&
                 !is_fundamental_type_name(value.name));
        };
        auto order = std::vector<const name_resolution*>{};
        order.reserve(names.size() + function_expressions_.size());
        for (const auto& value : names) {
            if (names_any(value)) order.push_back(&value);
        }
        // Each function expression where it begins, to find the piece that holds it.
        auto expressions = std::vector<name_resolution>{};
        expressions.reserve(function_expressions_.size());
        for (const auto& [name, span] : function_expressions_) {
            order.push_back(&expressions.emplace_back(name_resolution{span, std::string{name}}));
        }
        // The positions of qualifiers that name a template parameter.
        for (const auto* list : {&names, &located}) {
            for (const auto& value : *list) {
                if (value.use == name_use::qualifier && value.target != nullptr &&
                    value.target->kind == scope_model::entry_kind::template_parameter) {
                    dependent_.insert(key(value.span.begin));
                }
            }
        }
        std::ranges::stable_sort(order, [](const auto* left, const auto* right) {
            return key(left->span.begin) < key(right->span.begin);
        });
        auto owned = std::vector<std::tuple<std::size_t, declaration_binding, std::size_t>>{};
        auto owned_self = std::vector<std::tuple<std::size_t, declaration_binding, std::size_t>>{};
        // A macro's name names the words of its definition, through the
        // macros it names, each looked up where the macro is named.
        const auto add = [&](std::size_t owner, const name_resolution& value, const context_range& part,
                             scope_point point) {
            // The implementations of a trait are found by its archetype
            // (`piece_graph::index_implementations`), not by their common name.
            if (value.name == "__cpp2_implements") return;
            owned.emplace_back(owner, bind_one(value, part, point), part.condition);
            if (value.target != nullptr || !cpp1_.macros.contains(value.name)) return;
            auto seen = std::set<std::string_view>{value.name};
            for (auto pending = std::vector<std::string_view>{value.name}; !pending.empty();) {
                const auto macro = cpp1_.macros.find(pending.back());
                pending.pop_back();
                if (macro == cpp1_.macros.end()) continue;
                for (const auto& word : macro->second.words) {
                    if (!seen.insert(word).second) continue;
                    pending.push_back(word);
                    const auto* found = scopes_.lookup(word, point);
                    const auto& named = macro_words.emplace_back(name_resolution{
                        value.span, word, found, found != nullptr ? scopes_.resolve(*found) : nullptr,
                        name_use::name, name_origin::macro});
                    if (cpp1_.macros.contains(word) || !names_any(named) ||
                        (named.target != nullptr && named.target->symbol == owners_[owner]->symbol)) {
                        continue;
                    }
                    owned.emplace_back(owner, bind_one(named, part, point), part.condition);
                }
            }
        };
        auto open = std::vector<const context_range*>{};
        auto next = ranges_.begin();
        for (const auto* value : order) {
            const auto at = key(value->span.begin);
            while (!open.empty() && open.back()->end <= at) open.pop_back();
            for (; next != ranges_.end() && next->begin <= at; ++next) {
                if (next->end <= at) continue;
                while (!open.empty() && open.back()->end <= next->begin) open.pop_back();
                open.push_back(&*next);
            }
            // The innermost owner, and its innermost part.
            const context_range* part = nullptr;
            const context_range* owner = nullptr;
            for (auto current = open.rbegin(); current != open.rend(); ++current) {
                if (!(*current)->is_owner) {
                    if (part == nullptr) part = *current;
                    continue;
                }
                owner = *current;
                break;
            }
            if (owner == nullptr) continue;
            if (part != nullptr && part->owner != owner->owner) part = nullptr;
            const auto& used = part != nullptr ? *part : *owner;
            const auto& declaration = *owners_[owner->owner];
            if (value->target == nullptr && is_function_expression_name(value->name)) continue;
            // A declaration's uses of itself, as its own name, are no bindings.
            if (value->target != nullptr && value->target->symbol == declaration.symbol) {
                if (at != key(declaration.span.begin)) {
                    owned_self.emplace_back(owner->owner, bind_one(*value, used, scopes_.at(value->span.begin)),
                                            used.condition);
                }
                continue;
            }
            add(owner->owner, *value, used, scopes_.at(value->span.begin));
        }
        for (std::size_t text = 0, first = 0; text < ends.size(); first = ends[text++]) {
            const auto& part = text_parts_[text];
            for (auto index = first; index < ends[text]; ++index) {
                const auto& value = located[index];
                if (!names_any(value)) continue;
                if (value.target != nullptr && value.target->symbol == owners_[part.owner]->symbol) {
                    owned_self.emplace_back(part.owner, bind_one(value, part, texts_[text].point),
                                            part.condition);
                    continue;
                }
                add(part.owner, value, part, texts_[text].point);
            }
        }
        auto conditions = std::vector<std::size_t>{};
        group(owned, bindings, ranges, conditions);
        decide_holding(bindings, conditions, ranges);
        group(owned_self, self_uses, self_ranges, conditions);
    }

private:
    // `owned` (owner, binding, condition) grouped by owner into `bindings`,
    // with each owner's range and each binding's condition.
    auto group(std::vector<std::tuple<std::size_t, declaration_binding, std::size_t>>& owned,
               std::vector<declaration_binding>& bindings, binding_ranges& ranges,
               std::vector<std::size_t>& conditions) const -> void {
        std::ranges::stable_sort(owned, [](const auto& left, const auto& right) {
            return std::get<0>(left) < std::get<0>(right);
        });
        bindings.reserve(owned.size());
        conditions.clear();
        conditions.reserve(owned.size());
        for (auto& [owner, value, condition] : owned) {
            const auto symbol = owners_[owner]->symbol;
            auto [range, added] = ranges.try_emplace(symbol, bindings.size(), bindings.size());
            ++range->second.second;
            bindings.push_back(value);
            conditions.push_back(condition);
        }
    }

    // Decides the conditions on the names of template arguments, by which
    // templates of the program hold which parameters whole: a parameter that
    // an object member's type (or a `this` base) or the template's own alias
    // value holds whole, or that qualifies a name in them or in a member
    // function's signature or a member type alias's value. A name in an
    // argument its template does not hold is not held, and a type it names
    // is needed only declared. A template that holds itself through its
    // arguments holds what it holds otherwise.
    auto decide_holding(std::vector<declaration_binding>& bindings,
                        const std::vector<std::size_t>& conditions,
                        const binding_ranges& ranges) -> void {
        if (conditions_.empty()) return;
        constexpr auto none = static_cast<std::size_t>(-1);
        // For each template and parameter, whether it holds it; false while
        // it is being decided.
        auto decided = std::map<std::pair<symbol_id, std::size_t>, bool>{};
        const auto of = [&](symbol_id symbol) {
            const auto found = ranges.find(symbol);
            return found == ranges.end() ? std::pair<std::size_t, std::size_t>{0, 0} : found->second;
        };
        const auto holds = [&](const auto& self, std::size_t condition) -> bool {
            for (; condition != none; condition = conditions_[condition].outer) {
                const auto& [holder, argument, outer] = conditions_[condition];
                const auto& value = *declarations_.at(holder);
                const auto index = std::min(argument, value.template_parameters.size() - 1);
                const auto [found, added] = decided.try_emplace({holder, index}, false);
                if (!added) {
                    if (!found->second) return false;
                    continue;
                }
                // A template parameter's entry spans its declaration; an alias
                // template's parameters have none, so its value names them unbound.
                const auto& parameter = value.template_parameters[index].name;
                const auto names_parameter = [&](std::size_t binding) {
                    const auto* target = bindings[binding].target;
                    if (target == nullptr) {
                        return !value.alias.empty() && bindings[binding].name->name == parameter;
                    }
                    return target->kind == scope_model::entry_kind::template_parameter &&
                        target->name == parameter && key(target->span.begin) == key(value.span.begin);
                };
                // Whether the declaration `owner` holds the parameter whole in
                // `piece`, or, with `qualifiers`, qualifies a name by it.
                const auto holds_in = [&](const ir_declaration& owner, binding_piece piece,
                                          bool whole) {
                    const auto [first, last] = of(owner.symbol);
                    for (auto binding = first; binding < last; ++binding) {
                        if (bindings[binding].piece != piece || !names_parameter(binding)) continue;
                        if (bindings[binding].name->use == name_use::qualifier) return true;
                        if (whole && bindings[binding].held && self(self, conditions[binding])) return true;
                    }
                    return false;
                };
                auto result = !value.alias.empty() && holds_in(value, binding_piece::value, true);
                for (const auto& member : value.members) {
                    if (result) break;
                    if (member.kind == declaration_kind::object && !member.is_lazy) {
                        result = holds_in(member, binding_piece::type, true);
                    }
                    else if (member.kind == declaration_kind::type && !member.alias.empty()) {
                        result = holds_in(member, binding_piece::value, false);
                    }
                    else if (member.kind == declaration_kind::function) {
                        result = holds_in(member, binding_piece::signature, false);
                    }
                }
                decided[{holder, index}] = result;
                if (!result) return false;
            }
            return true;
        };
        for (std::size_t binding = 0; binding < bindings.size(); ++binding) {
            auto& value = bindings[binding];
            if (conditions[binding] == none || !value.held || holds(holds, conditions[binding])) continue;
            value.held = false;
            if (value.need == binding_need::complete && value.name->use != name_use::qualifier &&
                value.target != nullptr && value.target->kind == scope_model::entry_kind::type) {
                value.need = binding_need::declared;
            }
        }
    }

    const cpp1_model& cpp1_;
    const scope_model& scopes_;
    bool checked_arithmetic_;
    // The first `#include`, import or other Cpp1 line that may declare any name.
    std::uint32_t first_opaque_ = 0;
    std::unordered_map<symbol_id, const ir_declaration*> declarations_;
    std::unordered_map<std::string_view, source_span> function_expressions_;
    std::vector<const ir_declaration*> owners_;
    std::vector<context_range> ranges_;
    std::set<position_key> dependent_;
    // The texts of the declarations bound by lookup, each with its owner and
    // how it uses names, at distinct positions on line 0, which no source
    // token has.
    std::vector<located_text> texts_;
    std::vector<context_range> text_parts_;
    std::uint32_t next_column_ = 1;
    // A template argument's names are held whole where the program's type
    // template `holder` holds its parameter `index` (the last for each
    // argument of a trailing pack) and the argument it is in, `outer`, is held.
    struct argument_condition final {
        symbol_id holder = invalid_symbol;
        std::size_t index = 0;
        std::size_t outer = static_cast<std::size_t>(-1);
    };
    std::vector<argument_condition> conditions_;
    // The condition of the argument being added.
    std::size_t condition_ = static_cast<std::size_t>(-1);
    // Whether the argument being added is held only through a template that
    // may not hold it.
    bool softly_ = false;

    auto add_range(position_key begin, position_key end, binding_piece piece, use_context context,
                   bool holds = false) -> void {
        if (begin < end) {
            ranges_.push_back({begin, end, owners_.size() - 1, piece, context, false,
                               holds || context == use_context::held, condition_, softly_});
        }
    }

    auto add_expression(const parsed_expression& value, binding_piece piece, use_context context)
        -> void {
        const auto& tokens = value.tree().tokens;
        if (tokens.empty()) return;
        const auto begin = value.position_of(0);
        const auto last = value.position_of(tokens.size() - 1);
        if (!begin || !last) return;
        // It holds its last token, as a string literal with interpolations,
        // and the text of the function expressions it names.
        auto end = position_key{last->line, last->column + static_cast<std::uint32_t>(
            std::max<std::size_t>(tokens.back().text.size(), 1))};
        for (const auto& token : tokens) {
            if (!is_function_expression_name(token.text)) continue;
            const auto found = function_expressions_.find(token.text);
            if (found != function_expressions_.end()) end = std::max(end, key(found->second.end));
        }
        add_range(key(*begin), end, piece, context);
        add_pointer_arguments(value, piece);
        add_operands(value, piece);
    }

    // The unevaluated operands of an expression, as `operator_operands` says.
    auto add_operands(const parsed_expression& value, binding_piece piece) -> void {
        const auto& tokens = value.tree().tokens;
        for (const auto [first, last, used] : operator_operands(value.tree(), false)) {
            const auto from = value.position_of(first);
            const auto to = value.position_of(last - 1);
            if (from && to) {
                add_range(key(*from), position_key{to->line, to->column +
                              static_cast<std::uint32_t>(tokens[last - 1].text.size())},
                          piece, used);
            }
        }
    }

    // Those of a function's statements.
    auto add_statement_operands(const function_body& body, binding_piece piece) -> void {
        ir_detail::visit_statements(body.statements, [&](const statement& item) {
            std::visit([&](const auto& form) {
                using form_type = std::remove_cvref_t<decltype(form)>;
                if constexpr (std::is_same_v<form_type, statement::expression_form>) {
                    add_operands(form.text, piece);
                }
                else if constexpr (std::is_same_v<form_type, statement::declaration_form>) {
                    if (form.declaration) add_operands(form.declaration->initializer, piece);
                    else add_operands(form.text, piece);
                }
                else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
                    add_operands(form.initializer, piece);
                }
                else if constexpr (std::is_same_v<form_type, statement::block_form>) {
                    for (const auto& parameter : form.parameters) add_operands(parameter.initializer, piece);
                }
                else if constexpr (std::is_same_v<form_type, statement::if_form>) {
                    add_operands(form.condition, piece);
                }
                else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
                    add_operands(form.condition, piece);
                    add_operands(form.next, piece);
                }
                else if constexpr (std::is_same_v<form_type, statement::contract_form>) {
                    add_operands(form.condition, piece);
                }
            }, item.form);
        });
    }

    // A pointer template argument, as `*A` in `unchecked_cast<*A>(p)`, needs
    // its type only declared.
    auto add_pointer_arguments(const parsed_expression& value, binding_piece piece) -> void {
        const auto& tokens = value.tree().tokens;
        const auto visit = [&](const auto& self, const expression& node) -> void {
            for (const auto& child : node.children) {
                if (node.kind == expression_kind::name && child.first < child.last &&
                    tokens[child.first].text == "*") {
                    const auto from = value.position_of(child.first);
                    const auto to = value.position_of(child.last - 1);
                    if (from && to) {
                        add_range(key(*from), position_key{to->line, to->column +
                                      static_cast<std::uint32_t>(tokens[child.last - 1].text.size())},
                                  piece, use_context::indirect);
                    }
                }
                self(self, child);
            }
        };
        visit(visit, value.tree().root);
    }

    // The type template of the program that `component` of `type` names at
    // `point`, whose holding of its arguments the bindings decide; none if
    // it names none.
    auto program_template(const type_id& type, const type_name_component& component,
                          scope_point point) const -> symbol_id {
        if (!point.valid()) return invalid_symbol;
        auto name = std::string{type.is_global ? "::" : ""};
        for (const auto& part : type.components) {
            if (&part != &type.components.front()) name += "::";
            name += part.identifier;
            if (&part == &component) break;
        }
        const auto* found = scopes_.lookup(name, point);
        if (found != nullptr) found = scopes_.resolve(*found);
        if (found == nullptr || found->kind != scope_model::entry_kind::type) return invalid_symbol;
        const auto declaration = declarations_.find(found->symbol);
        return declaration != declarations_.end() &&
                !declaration->second->template_parameters.empty()
            ? found->symbol : invalid_symbol;
    }

    // Adds argument `index` of `component` of `type`, a name, at `point`,
    // with `add` (`add_type` or `add_located_type`): held whole where
    // `type` is and the template holds it, which for a template of the
    // program is decided once the bindings are built.
    auto add_argument(const type_id& type, const type_name_component& component, std::size_t index,
                      bool held, scope_point point, const auto& add) -> void {
        const auto holder = held ? program_template(type, component, point) : invalid_symbol;
        if (holder == invalid_symbol) {
            const auto outer = std::exchange(softly_, softly_ || (held && may_hold_arguments(type)));
            add(component.arguments[index], held && holds_arguments(type, index));
            softly_ = outer;
            return;
        }
        conditions_.push_back({holder, index, condition_});
        const auto outer = std::exchange(condition_, conditions_.size() - 1);
        add(component.arguments[index], true);
        condition_ = outer;
    }

    // `whole` is the context of the names held whole: `held`, or for a type
    // alias's value, `alias`.
    auto add_type(const type_id& type, binding_piece piece, bool held,
                  use_context whole = use_context::held) -> void {
        if (type.empty()) return;
        const auto begin = key(type.span.begin);
        const auto end = key(type.span.end);
        switch (type.kind) {
        case type_kind::name:
            add_range(begin, end, piece, held ? whole : use_context::indirect, held);
            for (const auto& component : type.components) {
                for (std::size_t index = 0; index < component.arguments.size(); ++index) {
                    add_argument(type, component, index, held, scopes_.at(type.span.begin),
                                 [&](const type_id& argument, bool holds) {
                                     add_type(argument, piece, holds, whole);
                                 });
                }
            }
            return;
        case type_kind::cpp1:
            add_range(begin, end, piece, held ? whole : use_context::indirect, held);
            return;
        // An alias's value keeps its own context there.
        case type_kind::decltype_of:
            if (whole == use_context::held) add_range(begin, end, piece, use_context::unevaluated);
            return;
        case type_kind::expression:
            if (whole == use_context::held) add_range(begin, end, piece, use_context::constant);
            return;
        case type_kind::pointer:
        case type_kind::reference:
        case type_kind::function:
        case type_kind::deduced:
            for (const auto& child : type.children) add_type(child, piece, false, whole);
            return;
        default:
            for (const auto& child : type.children) add_type(child, piece, held, whole);
        }
    }

    // The piece and context of the text of `value` outside its other parts.
    static auto owner_part(const ir_declaration& value) -> std::pair<binding_piece, use_context> {
        switch (value.kind) {
        case declaration_kind::function:
            return {binding_piece::body,
                    value.is_constexpr ? use_context::constant : use_context::evaluated};
        case declaration_kind::object:
            return {binding_piece::value,
                    !value.alias.empty() ? use_context::constant : use_context::evaluated};
        case declaration_kind::type:
            if (!value.alias.empty()) return {binding_piece::value, use_context::alias};
            return {binding_piece::body, use_context::evaluated};
        case declaration_kind::concept_declaration:
            return {binding_piece::value, use_context::constant};
        case declaration_kind::namespace_node:
        case declaration_kind::using_declaration:
            return {binding_piece::value, use_context::alias};
        }
        return {binding_piece::body, use_context::evaluated};
    }

    // Adds `text` of the last owner, looked up at `point`.
    auto add_text(std::string_view text, scope_point point, binding_piece piece,
                  use_context context) -> void {
        if (text.empty() || !point.valid()) return;
        const auto lines = static_cast<std::uint32_t>(std::ranges::count(text, '\n'));
        auto tokens = tokenize(source_text{std::string{text}}, 1, lines + 2);
        auto line_starts = std::vector<std::uint32_t>{0};
        for (std::uint32_t at = 0; at < text.size(); ++at) {
            if (text[at] == '\n') line_starts.push_back(at + 1);
        }
        for (auto& value : tokens) {
            for (auto* at : {&value.span.begin, &value.span.end}) {
                const auto line = std::min<std::size_t>(at->line - 1, line_starts.size() - 1);
                *at = {0, next_column_ + line_starts[line] + at->column - 1};
            }
        }
        next_column_ += static_cast<std::uint32_t>(text.size()) + 2;
        texts_.push_back({std::move(tokens), point});
        text_parts_.push_back({{}, {}, owners_.size() - 1, piece, context, false,
                               context == use_context::held, condition_, softly_});
    }

    // Adds an expression of the last owner, its operands as
    // `operator_operands` says.
    auto add_located_expression(const expression_text& value, scope_point point, binding_piece piece,
                                use_context context) -> void {
        if (value.tokens.empty()) return;
        const auto sizes = context == use_context::constant;
        const auto operands = operator_operands(value, sizes);
        for (const auto [first, last, used] : operands) {
            if (used == use_context::held) {
                add_located_type(parse_type(value.tokens, first, last), point, piece, true);
                continue;
            }
            // Without the operands inside it.
            auto inner = std::vector<operand_range>{};
            for (const auto& other : operands) {
                if (other.first >= first && other.last <= last && other.last - other.first < last - first) {
                    inner.push_back(other);
                }
            }
            add_text(token_text(value, first, last, inner), point, piece, used);
        }
        add_text(token_text(value, 0, value.tokens.size(), operands), point, piece, context);
    }

    // Adds a type of the last owner, as `add_type` does.
    auto add_located_type(const type_id& type, scope_point point, binding_piece piece, bool held)
        -> void {
        switch (type.kind) {
        case type_kind::none:
            return;
        case type_kind::name: {
            // The name, with `_` for each template argument.
            auto name = std::string{type.is_global ? "::" : ""};
            for (const auto& component : type.components) {
                if (&component != &type.components.front()) name += "::";
                name += component.identifier;
                if (!component.has_arguments) continue;
                name += '<';
                for (std::size_t index = 0; index < component.arguments.size(); ++index) {
                    name += index == 0 ? "_" : ", _";
                }
                name += '>';
            }
            add_text(name, point, piece, held ? use_context::held : use_context::indirect);
            for (const auto& component : type.components) {
                for (std::size_t index = 0; index < component.arguments.size(); ++index) {
                    add_argument(type, component, index, held, point,
                                 [&](const type_id& argument, bool whole) {
                                     add_located_type(argument, point, piece, whole);
                                 });
                }
            }
            return;
        }
        case type_kind::cpp1:
            add_text(type.text, point, piece, held ? use_context::held : use_context::indirect);
            return;
        case type_kind::decltype_of:
            add_text(type.text, point, piece, use_context::unevaluated);
            return;
        case type_kind::expression:
            add_located_expression(parse_expression_text(type.text, type.grammar), point, piece,
                                   use_context::constant);
            return;
        case type_kind::pointer:
        case type_kind::reference:
        case type_kind::function:
        case type_kind::deduced:
            for (const auto& child : type.children) add_located_type(child, point, piece, false);
            return;
        default:
            for (const auto& child : type.children) add_located_type(child, point, piece, held);
        }
    }

    // A declaration whose text has no source position: its texts, as
    // `add_owner` divides them, looked up inside it, and those of its
    // statements where each is.
    auto add_located_owner(const ir_declaration& value, const ir_declaration* parent) -> void {
        owners_.push_back(&value);
        const auto [piece, context] = owner_part(value);
        const auto inside = scopes_.inside(value.symbol);
        auto at = inside.valid() ? inside : scopes_.outside(value.symbol);
        // A base `this: B` has no entry of its own; it is looked up in its type.
        if (!at.valid() && parent != nullptr) at = scopes_.inside(parent->symbol);
        const auto text = [&](const parsed_expression& expression, scope_point point,
                              binding_piece part, use_context used) {
            add_located_expression(expression.tree(), point, part, used);
        };
        for (const auto& parameter : value.template_parameters) {
            add_located_type(parameter.type, at, binding_piece::template_head, true);
            add_located_type(parameter.default_type, at, binding_piece::template_head, false);
            add_located_type(parameter.constraint, at, binding_piece::template_head, false);
            text(parameter.default_value, at, binding_piece::template_head, use_context::constant);
        }
        text(value.requires_clause, at, binding_piece::template_head, use_context::constant);
        for (const auto& type : value.held_types) add_located_type(type, at, binding_piece::body, true);
        text(value.body, at, piece, context);
        // A value written in the source, as an `@enum`'s enumerator's, binds
        // its source tokens.
        if (value.body.empty() && value.alias.begin() && value.alias.begin()->column < generated_column) {
            ranges_.push_back({key(*value.alias.begin()), key(value.span.end), owners_.size() - 1,
                               piece, context, true});
        }
        else if (value.body.empty()) add_text(value.alias.source(), at, piece, context);
        if (value.kind == declaration_kind::using_declaration) {
            add_text(value.using_name, at, piece, context);
        }
        add_text(value.cpp1_body, at, piece, context);
        for (const auto& initializer : value.member_initializers) {
            add_located_expression(parse_expression_text(initializer.value, value.body.tree().grammar), at, piece, context);
        }
        for (const auto& initializer : value.that_assignments) {
            add_located_expression(parse_expression_text(initializer.value, value.body.tree().grammar), at, piece, context);
        }
        if (value.kind == declaration_kind::object) {
            add_located_type(value.type, at, binding_piece::type, true);
            return;
        }
        if (value.kind != declaration_kind::function) return;
        for (const auto& parameter : value.parameters) {
            add_located_type(parameter.type, at, binding_piece::signature,
                             parameter.passing != passing_style::inout &&
                                 parameter.passing != passing_style::out);
            text(parameter.default_value, at, binding_piece::signature, use_context::evaluated);
        }
        for (const auto& named : value.named_returns) {
            add_located_type(named.value.type, at, binding_piece::signature, true);
            text(named.initializer, at, binding_piece::body, use_context::evaluated);
        }
        add_located_type(value.type, at, binding_piece::signature, true);
        const auto contract = [&](const contract_clause& clause, scope_point point) {
            for (const auto& flag : clause.flags) text(flag, point, piece, context);
            text(clause.condition, point, piece, context);
            text(clause.message, point, piece, context);
        };
        for (const auto& clause : value.contracts) {
            contract(clause, at);
            for (const auto& capture : clause.captures) text(capture.expression, at, piece, context);
        }
        if (!value.function_statements) return;
        const auto type = [&](const type_id& written, scope_point point) {
            if (!written.empty()) add_text(written.text, point, piece, context);
        };
        ir_detail::visit_statements(value.function_statements->statements, [&](const statement& item) {
            auto point = scopes_.at(item);
            if (!point.valid()) point = at;
            std::visit([&](const auto& form) {
                using form_type = std::remove_cvref_t<decltype(form)>;
                if constexpr (std::is_same_v<form_type, statement::expression_form>) {
                    text(form.text, point, piece, context);
                }
                else if constexpr (std::is_same_v<form_type, statement::declaration_form>) {
                    if (!form.declaration) {
                        text(form.text, point, piece, context);
                        return;
                    }
                    const auto& data = *form.declaration;
                    type(data.type, point);
                    text(data.initializer, point, piece, context);
                    add_text(data.alias, point, piece, context);
                    for (const auto& parameter : data.template_parameters) {
                        type(parameter.type, point);
                        type(parameter.default_type, point);
                        type(parameter.constraint, point);
                        text(parameter.default_value, point, piece, context);
                    }
                }
                else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
                    text(form.initializer, point, piece, context);
                }
                else if constexpr (std::is_same_v<form_type, statement::using_form>) {
                    add_text(form.name, point, piece, context);
                }
                else if constexpr (std::is_same_v<form_type, statement::block_form>) {
                    for (const auto& parameter : form.parameters) {
                        const auto inner = scopes_.at(parameter);
                        type(parameter.value.type, inner.valid() ? inner : point);
                        text(parameter.initializer, inner.valid() ? inner : point, piece, context);
                    }
                    for (const auto& handler : form.handlers) type(handler.caught.type, point);
                }
                else if constexpr (std::is_same_v<form_type, statement::if_form>) {
                    text(form.condition, point, piece, context);
                }
                else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
                    text(form.condition, point, piece, context);
                    text(form.next, point, piece, context);
                    if (form.range_parameter) type(form.range_parameter->type, point);
                }
                else if constexpr (std::is_same_v<form_type, statement::contract_form>) {
                    contract(form, point);
                }
            }, item.form);
        });
    }

    auto add_owner(const ir_declaration& value) -> void {
        owners_.push_back(&value);
        const auto [piece, context] = owner_part(value);
        ranges_.push_back({key(value.span.begin), key(value.span.end), owners_.size() - 1, piece,
                           context, true});
        add_pointer_arguments(value.body, piece);
        add_operands(value.body, piece);
        if (value.function_statements) add_statement_operands(*value.function_statements, piece);
        // The `decltype` operands of a type alias, as that of `decltype(T().x)`,
        // and the types it holds whole.
        if (value.kind == declaration_kind::type && !value.alias.empty() && value.alias.begin()) {
            add_operands(value.alias, piece);
            add_type(parse_type(value.alias.source(), {*value.alias.begin(), value.span.end}), piece, true,
                     use_context::alias);
        }
        for (const auto& parameter : value.template_parameters) {
            add_type(parameter.type, binding_piece::template_head, true);
            add_type(parameter.default_type, binding_piece::template_head, false);
            add_type(parameter.constraint, binding_piece::template_head, false);
            add_expression(parameter.default_value, binding_piece::template_head,
                           use_context::constant);
        }
        add_expression(value.requires_clause, binding_piece::template_head, use_context::constant);
        for (const auto& type : value.held_types) add_type(type, binding_piece::body, true);
        if (value.kind == declaration_kind::object) {
            add_type(value.type, binding_piece::type, true);
            return;
        }
        if (value.kind != declaration_kind::function) return;
        for (const auto& parameter : value.parameters) {
            add_type(parameter.type, binding_piece::signature,
                     parameter.passing != passing_style::inout &&
                         parameter.passing != passing_style::out);
            add_expression(parameter.default_value, binding_piece::signature,
                           use_context::evaluated);
        }
        for (const auto& named : value.named_returns) {
            add_type(named.value.type, binding_piece::signature, true);
            add_expression(named.initializer, binding_piece::body, use_context::evaluated);
        }
        add_type(value.type, binding_piece::signature, true);
    }

    auto need_of(const name_resolution& name, const scope_model::entry& target,
                 const context_range& part) const -> binding_need {
        using kind = scope_model::entry_kind;
        const auto in_type = part.context == use_context::held ||
            part.context == use_context::indirect;
        // A type alias's value evaluates the functions and objects it names
        // outside `decltype`, in template arguments.
        const auto* owner = owners_[part.owner];
        const auto constant = part.context == use_context::constant || in_type ||
            part.context == use_context::requirement_argument ||
            (part.context == use_context::alias && owner->kind == declaration_kind::type);
        switch (target.kind) {
        case kind::type:
            if (name.use == name_use::qualifier) return binding_need::complete;
            return part.context == use_context::indirect || part.context == use_context::alias ||
                    part.context == use_context::requirement ||
                    part.context == use_context::requirement_argument
                ? binding_need::declared : binding_need::complete;
        case kind::function: {
            if (constant) return binding_need::defined;
            const auto found = declarations_.find(target.symbol);
            return found != declarations_.end() && deduces_result_type(*found->second)
                ? binding_need::defined : binding_need::declared;
        }
        case kind::object: {
            if (constant) return binding_need::defined;
            // An object of a namespace read in the initializer of another.
            const auto at_namespace_scope = owner->scope == declaration_scope::file ||
                owner->scope == declaration_scope::namespace_scope;
            return owner->kind == declaration_kind::object && at_namespace_scope &&
                    part.piece == binding_piece::value && !is_local(target)
                ? binding_need::defined : binding_need::declared;
        }
        default:
            return binding_need::declared;
        }
    }

    // The first declaration of a Cpp1 line that `name` names at `point`.
    auto first_cpp1(std::string_view name, scope_point point) const -> const scope_model::entry* {
        const auto declared = scopes_.lookup_cpp1(name, point);
        if (declared.empty()) return nullptr;
        return *std::ranges::min_element(declared, {}, [](const auto* value) {
            return value->cpp1->line;
        });
    }
    auto first_cpp1_line(std::string_view name, scope_point point) const -> std::uint32_t {
        const auto* first = first_cpp1(name, point);
        return first != nullptr ? first->cpp1->line : 0;
    }

    // Whether a UFCS call in `part` at `point` may call a function object
    // (`declaration_binding::function_object`).
    auto calls_function_objects(const context_range& part, scope_point point) const -> bool {
        const auto& owner = *owners_[part.owner];
        if (part.piece == binding_piece::value && owner.kind == declaration_kind::object &&
            owner.scope == declaration_scope::type_scope && owner.alias.empty() && !owner.is_lazy) {
            return false;
        }
        return part.piece != binding_piece::body ||
            scopes_.in_function_expression_outside_function(point);
    }

    auto bind_one(const name_resolution& name, const context_range& part, scope_point point) const
        -> declaration_binding {
        auto result = declaration_binding{&name, name.target, part.piece};
        result.held = part.holds;
        result.held_softly = part.holds && part.softly;
        result.function_object = name.function_object &&
            !is_cpp2_support_name(name.name, checked_arithmetic_) && calls_function_objects(part, point);
        // A declaration of an included header is a Cpp1 declaration of its `#include` line.
        if (name.target != nullptr && name.target->cpp1 != nullptr) {
            result.kind = binding_kind::cpp1;
            result.need = need_of(name, *name.target, part);
            result.cpp1_line = name.target->cpp1->line;
            return result;
        }
        if (name.target != nullptr) {
            result.kind = is_local(*name.target) ? binding_kind::local : binding_kind::declaration;
            result.need = need_of(name, *name.target, part);
            if (name.target->kind == scope_model::entry_kind::type) result.cpp1_line = first_cpp1_line(name.name, point);
            return result;
        }
        // A call of a function object looks its function up as a name does.
        if (name.use != name_use::name && name.use != name_use::qualifier && !result.function_object) {
            return result;
        }
        if (dependent_.contains(key(name.span.begin))) {
            result.kind = binding_kind::dependent;
            return result;
        }
        if (const auto* first = first_cpp1(name.name, point)) {
            result.kind = binding_kind::cpp1;
            result.target = first;
            result.need = need_of(name, *first, part);
            result.cpp1_line = first->cpp1->line;
            return result;
        }
        // A Cpp1 line that holds the name's first part, or any opaque line,
        // may declare it.
        auto leading = std::string_view{name.name};
        if (leading.starts_with("::")) leading.remove_prefix(2);
        leading = leading.substr(0, leading.find("::"));
        const auto word = cpp1_.words.find(leading);
        auto line = word != cpp1_.words.end() && !word->second.empty() ? word->second.front() : 0;
        if (first_opaque_ != 0 && (line == 0 || first_opaque_ < line)) line = first_opaque_;
        if (line != 0) {
            result.kind = binding_kind::maybe_cpp1;
            result.cpp1_line = line;
        }
        return result;
    }
};

}

name_table::name_table(const ir_program& program, const scope_model& scopes,
                       const token_list& tokens, const source_text* source)
    : scopes_{&scopes}, names_{resolve_names(program, scopes, tokens, source)} {
    by_position_.reserve(names_.size());
    for (const auto& value : names_) by_position_.push_back(&value);
    // A capture's names before the same names read in an interpolation.
    std::ranges::stable_sort(by_position_, [](const auto* left, const auto* right) {
        const auto rank = [](const name_resolution* value) {
            return value->origin == name_origin::interpolation;
        };
        return std::pair{key(left->span.begin), rank(left)} <
            std::pair{key(right->span.begin), rank(right)};
    });
}

auto name_table::at(source_position position, bool qualifier) const -> const name_resolution* {
    auto found = std::ranges::lower_bound(by_position_, key(position), {},
                                          [](const auto* value) { return key(value->span.begin); });
    for (; found != by_position_.end() && key((*found)->span.begin) == key(position); ++found) {
        if (((*found)->use == name_use::qualifier) == qualifier) return *found;
    }
    return nullptr;
}

auto name_table::at(const expression_text& text, std::size_t index, bool qualifier) const
    -> const name_resolution* {
    const auto position = text.position_of(index);
    if (!position) return nullptr;
    // The name there that is the token's: a capture `_0` and the name `x` of
    // its expression `x$` begin at one position. A text whose position is not
    // where it is written, as one a metafunction generates, finds another
    // name there.
    const auto& name = text.tokens[index].text;
    auto found = std::ranges::lower_bound(by_position_, key(*position), {},
                                          [](const auto* value) { return key(value->span.begin); });
    for (; found != by_position_.end() && key((*found)->span.begin) == key(*position); ++found) {
        const auto& value = **found;
        if ((value.use == name_use::qualifier) != qualifier) continue;
        if (value.name == name ||
            (qualifier ? value.name.ends_with("::" + name) : value.name.starts_with(name + "::"))) {
            return &value;
        }
    }
    return nullptr;
}

auto name_table::references() const -> std::vector<symbol_reference> {
    auto references = std::vector<symbol_reference>{};
    for (const auto& value : names_) {
        // A namespace alias names itself, as a type alias does; a
        // using-declaration names its target.
        const auto* named = value.found != nullptr &&
                value.found->kind == scope_model::entry_kind::namespace_node &&
                !value.found->target.empty() && value.found->symbol != invalid_symbol
            ? value.found : value.target;
        if (named != nullptr && named->symbol != invalid_symbol &&
            value.use != name_use::maybe_ufcs) {
            references.push_back({named->symbol, value.span});
        }
    }
    return references;
}

declaration_bindings::declaration_bindings(
    const name_table& names, const ir_program& program, const scope_model& scopes,
    bool checked_arithmetic) {
    auto builder = binding_builder{program, scopes, checked_arithmetic};
    auto ends = std::vector<std::size_t>{};
    located_ = resolve_names_at(program, scopes, builder.texts(), ends);
    builder.bind(names.all(), located_, ends, macro_words_, bindings_, ranges_, self_uses_, self_ranges_);
    index_object_calls();
}

declaration_bindings::declaration_bindings(const ir_program& program, const scope_model& scopes,
                                           const token_list& tokens, const source_text& source)
    : own_names_{std::make_shared<const name_table>(program, scopes, tokens, &source)} {
    auto builder = binding_builder{program, scopes, false};
    auto ends = std::vector<std::size_t>{};
    located_ = resolve_names_at(program, scopes, builder.texts(), ends);
    builder.bind(own_names_->all(), located_, ends, macro_words_, bindings_, ranges_, self_uses_,
                 self_ranges_);
    index_object_calls();
}

auto declaration_bindings::index_object_calls() -> void {
    for (const auto& value : bindings_) {
        if (value.function_object) object_calls_.insert(value.name);
    }
}

namespace {

auto bindings_in(const std::vector<declaration_binding>& bindings, const binding_ranges& ranges,
                 symbol_id declaration) -> std::span<const declaration_binding> {
    const auto found = ranges.find(declaration);
    if (found == ranges.end()) return {};
    return std::span{bindings}.subspan(found->second.first, found->second.second - found->second.first);
}

}

auto declaration_bindings::of(symbol_id declaration) const
    -> std::span<const declaration_binding> {
    return bindings_in(bindings_, ranges_, declaration);
}

auto declaration_bindings::uses_of_itself(symbol_id declaration) const
    -> std::span<const declaration_binding> {
    return bindings_in(self_uses_, self_ranges_, declaration);
}

namespace {

// The name a declaration declares: for a using-declaration `using a::b;`, `b`.
auto unit_name(const ir_declaration& value) -> std::string_view {
    if (value.kind != declaration_kind::using_declaration) return value.name;
    const auto& name = value.using_name;
    const auto separator = name.rfind("::");
    return separator == std::string::npos ? std::string_view{name}
                                          : std::string_view{name}.substr(separator + 2);
}

}

auto has_unevaluated_operand(const type_id& type) -> bool {
    if (type.kind == type_kind::decltype_of) return true;
    if (type.kind == type_kind::expression &&
        !operator_operands(parse_expression_text(type.text, type.grammar), true).empty()) {
        return true;
    }
    for (const auto& component : type.components) {
        if (std::ranges::any_of(component.arguments, has_unevaluated_operand)) return true;
    }
    return std::ranges::any_of(type.children, has_unevaluated_operand);
}

auto compare_bindings(const declaration_bindings& bindings, const ir_program& program,
                      const scope_model& scopes, const std::vector<scanned_names>& scans)
    -> std::vector<std::string> {
    // The declarations the scans look for: those of namespaces, and types.
    auto units = std::map<std::string, std::vector<const ir_declaration*>, std::less<>>{};
    auto unit_symbols = std::unordered_map<symbol_id, const ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
        if (is_function_expression_name(value.name) || value.symbol == invalid_symbol) return;
        if (value.scope == declaration_scope::file ||
            value.scope == declaration_scope::namespace_scope ||
            value.kind == declaration_kind::type) {
            // A using-directive `using N::_;` names nothing.
            if (unit_name(value) == "_") return;
            units[std::string{unit_name(value)}].push_back(&value);
            unit_symbols.emplace(value.symbol, &value);
        }
    });
    const auto unit_of = [&](const scope_model::entry* entry) -> const ir_declaration* {
        if (entry == nullptr) return nullptr;
        const auto found = unit_symbols.find(entry->symbol);
        return found == unit_symbols.end() ? nullptr : found->second;
    };
    const auto parts_of = [](std::string_view name) {
        auto parts = std::vector<std::string_view>{};
        if (name.starts_with("::")) name.remove_prefix(2);
        for (std::size_t begin = 0; begin <= name.size();) {
            const auto end = std::min(name.find("::", begin), name.size());
            parts.push_back(name.substr(begin, end - begin));
            begin = end + 2;
        }
        return parts;
    };
    auto result = std::vector<std::string>{};
    for (const auto& scan : scans) {
        const auto& declaration = *scan.declaration;
        // The bindings the scan covers, and the names of nested declarations.
        auto covered = std::vector<const declaration_binding*>{};
        auto nested_names = std::set<std::string, std::less<>>{};
        auto nested = std::set<const ir_declaration*>{};
        auto generated = !declaration.generated_members.empty();
        const auto collect = [&](const auto& self, const ir_declaration& value) -> void {
            for (const auto& binding : bindings.of(value.symbol)) covered.push_back(&binding);
            for (const auto& member : value.members) {
                nested_names.insert(member.name);
                nested.insert(&member);
                generated = generated || member.is_generated || !member.generated_members.empty();
                self(self, member);
            }
        };
        collect(collect, declaration);
        // The units each binding names, by name.
        auto bound = std::map<std::string_view, std::set<const ir_declaration*>>{};
        for (const auto* binding : covered) {
            if (binding->kind != binding_kind::declaration) continue;
            for (const auto* entry : {binding->name->found, binding->target}) {
                if (const auto* unit = unit_of(entry); unit != nullptr && unit != &declaration &&
                                                       unit_name(*unit) != declaration.name) {
                    bound[unit_name(*unit)].insert(unit);
                }
            }
        }
        const auto report = [&](std::string_view direction, std::string_view name,
                                const std::set<std::string>& classes) {
            auto line = std::to_string(declaration.span.begin.line) + ": " + scan.scan + ": " +
                declaration.name + ": " + std::string{direction} + " '" + std::string{name} + "':";
            for (const auto& value : classes) line += " " + value;
            result.push_back(std::move(line));
        };
        for (const auto& name : scan.names) {
            if (!units.contains(name) || name == declaration.name) continue;
            const auto found = bound.find(name);
            if (found != bound.end()) {
                // The text scan takes the name for each unit of that name;
                // the bindings, for those of the scopes it names.
                auto scopes_named = std::set<std::size_t>{};
                auto scopes_all = std::set<std::size_t>{};
                for (const auto* unit : found->second) {
                    if (const auto inside = scopes.outside(unit->symbol); inside.valid()) {
                        scopes_named.insert(inside.scope);
                    }
                }
                for (const auto* unit : units.at(name)) {
                    if (unit == &declaration) continue;
                    if (const auto inside = scopes.outside(unit->symbol); inside.valid()) {
                        scopes_all.insert(inside.scope);
                    }
                }
                if (scopes_named.size() < scopes_all.size()) {
                    report("same-named", name, {"other-scope-declaration"});
                }
                continue;
            }
            // What the tokens spelling the name bind to instead.
            auto classes = std::set<std::string>{};
            for (const auto* binding : covered) {
                const auto parts = parts_of(binding->name->name);
                if (std::ranges::find(parts, name) == parts.end()) continue;
                const auto use = binding->name->use;
                if (parts.back() != name && use != name_use::qualifier) continue;
                switch (binding->kind) {
                case binding_kind::local: classes.insert("local"); break;
                case binding_kind::declaration:
                    classes.insert(unit_of(binding->target) != nullptr ? "other-unit" : "member");
                    break;
                case binding_kind::dependent: classes.insert("dependent"); break;
                case binding_kind::cpp1:
                case binding_kind::maybe_cpp1:
                case binding_kind::unresolved:
                    // The last part of a name another namespace qualifies, as `std::plus`.
                    if (parts.size() > 1 && parts.back() == name) {
                        classes.insert("qualified-elsewhere");
                    }
                    else if (use == name_use::member) {
                        classes.insert("unknown-member");
                    }
                    else {
                        classes.insert(binding->kind == binding_kind::unresolved ? "unresolved"
                                                                                 : "cpp1");
                    }
                }
            }
            if (classes.empty()) {
                if (nested_names.contains(name)) classes.insert("nested-declaration-name");
                else if (generated) classes.insert("generated");
                else classes.insert(scan.scan == "names_in" ? "rendered-only" : "no-token");
            }
            report("text-only", name, classes);
        }
        for (const auto& [name, targets] : bound) {
            if (scan.names.contains(std::string{name})) continue;
            auto classes = std::set<std::string>{};
            const auto own = [&](const ir_declaration* unit) { return nested.contains(unit); };
            if (std::ranges::all_of(targets, own)) {
                // The text leaves out the declaration's own members.
                report("binding-only", name, {"own-member"});
                continue;
            }
            for (const auto* binding : covered) {
                if (binding->kind != binding_kind::declaration ||
                    (!targets.contains(unit_of(binding->target)) &&
                     !targets.contains(unit_of(binding->name->found)))) {
                    continue;
                }
                const auto parts = parts_of(binding->name->name);
                auto kind = std::string{};
                if (binding->name->use == name_use::ufcs) kind = "ufcs";
                else if (binding->name->use == name_use::member) kind = "member-access";
                else if (binding->name->use == name_use::capture) kind = "capture";
                else if (binding->name->origin == name_origin::interpolation) {
                    kind = "interpolation";
                }
                else if (binding->name->origin == name_origin::capture) kind = "capture-expression";
                else if (std::ranges::find(parts, "__identifier__" + std::string{name}) !=
                         parts.end()) {
                    kind = "escaped-name";
                }
                else if (name.starts_with("operator")) kind = "operator";
                else if (std::ranges::find(parts, name) == parts.end()) kind = "through-alias";
                else kind = "text-miss";
                if (binding->piece == binding_piece::template_head) kind += "@template-head";
                classes.insert(kind);
            }
            report("binding-only", name, classes);
        }
    }
    return result;
}

}
