// The safety checks of language rules: argument markers, initialization order,
// captures, namespace names, deduced lists, references and object names.

#include "../diagnostic_codes.hpp"
#include "../interpolation.hpp"
#include "../cpp1_text.hpp"
#include "../name_kinds.hpp"
#include "../name_spelling.hpp"
#include "../parser_context.hpp"
#include "../passing_words.hpp"
#include "../source_nodes.hpp"
#include "language_rules.hpp"
#include "dangling.hpp"
#include "program_texts.hpp"
#include "typed_detail.hpp"

namespace cppfrontier::safety_detail {

namespace {

// The codes that this file reports in several places.
constexpr auto capture_own_name_code = "capture-own-name";
constexpr auto capture_write_code = "capture-write";
constexpr auto own_initializer_code = "own-initializer";
constexpr auto this_outside_member_code = "this-outside-member";
constexpr auto uncaptured_name_code = "uncaptured-name";
constexpr auto uninitialized_reference_code = "uninitialized-reference";

// Whether `node` is a name or a postfix chain from one, which an `out`
// argument is.
auto may_name_object(const expression& node) -> bool {
    using enum expression_kind;
    return node.kind == name || node.kind == call || node.kind == subscript ||
        node.kind == member || node.kind == postfix;
}

}  // namespace

// A `forward` argument forwards a `forward` parameter, so it begins with the
// name of one, as in `forward x` or `forward x.member` (functions.md). An
// `out` argument is the object the callee initializes, a name or a postfix
// chain from one, as in `out x` or `out v[i]`, since `out` takes its address.
// An `inout` argument, `this` too, is an object the caller sees changed, not
// a temporary, unless it is the `this` of a virtual function, which Cpp1
// calls on one. A call of an undeclared function named as a marker,
// `move (x).m`, is a misplaced marker. `move`, `copy` and `forward` mark an
// object, not the value of an operator, as `move x + y` would.
auto check_marked_arguments(const ir_program& program, const known_types& types,
                             std::vector<diagnostic>& diagnostics) -> void {
    const auto& scopes = types.scopes();
    visit_texts(program, scopes, [&](const parsed_expression& text, source_span span,
                                     scope_point point) {
        const auto& tree = text.tree();
        // Whether `node` makes a temporary: a construction `T(...)` or
        // `:T = ...`, or a call of functions of this translation unit that
        // each return a value, not a reference.
        const auto temporary = [&](const expression& node) {
            if (node.kind == expression_kind::typed_value) return true;
            if (node.kind != expression_kind::call || tree.tokens[node.op].text != "(") {
                return false;
            }
            const auto candidates = types.callees(tree, node, point);
            if (candidates.constructs) return true;
            return !candidates.functions.empty() && !candidates.unseen_function &&
                !candidates.cpp1_named && !candidates.invokes &&
                std::ranges::all_of(candidates.functions, [&](const ir_declaration* function) {
                    const auto form = return_form_of(*function);
                    return form == return_form::deduced_value ||
                        (form == return_form::declared && function->type.text != "void" &&
                         !is_reference_type(function->type, scopes,
                                            scopes.inside(function->symbol)));
                });
        };
        // Argument 0 is the object of `x.f()`.
        const auto check_inout_arguments = [&](const expression& call) {
            const auto& callee = call.children.front();
            const auto member = callee.kind == expression_kind::member &&
                tree.tokens[callee.op].text == "." && callee.children.size() == 2;
            const auto argument = [&](std::size_t index) -> const expression& {
                const auto& item = index == 0 ? callee.children.front() : call.children[index];
                return ungrouped(tree.tokens, item.kind == expression_kind::argument &&
                    !item.children.empty() ? item.children.front() : item);
            };
            auto temporaries = std::vector<std::size_t>{};
            for (auto index = std::size_t{member ? 0u : 1u}; index < call.children.size(); ++index) {
                if (temporary(argument(index))) temporaries.push_back(index);
            }
            if (temporaries.empty()) return;
            const auto candidates = types.callees(tree, call, point);
            if (candidates.unseen_function || candidates.cpp1_named || candidates.constructs ||
                candidates.invokes) {
                return;
            }
            for (const auto index : temporaries) {
                const auto inout = [](const parameter& found) {
                    return found.passing == passing_style::inout &&
                        (found.name != "this" || found.this_specifier == virtual_specifier::none);
                };
                if (!candidates.all_bind(index, inout)) continue;
                const auto& value = argument(index);
                const auto* parameter =
                    candidates.parameter_for(*candidates.functions.front(), index);
                diagnostics.push_back({"inout-temporary", diagnostic_severity::error,
                    {token_span(text, value.first, span).begin,
                     token_span(text, value.last - 1, span).end},
                    "this argument is a temporary, which 'inout " + parameter->name + "' "
                    "cannot take, since the changes to it would be lost - store it in a "
                    "local first"});
            }
        };
        // `chain_last` ends the postfix chain that `node` begins.
        const auto walk = [&](const auto& self, const expression& node,
                              std::size_t chain_last) -> void {
            using enum expression_kind;
            const auto postfix_chain = node.kind == call || node.kind == subscript ||
                node.kind == member || node.kind == postfix;
            if (!postfix_chain) chain_last = node.last;
            if (node.kind == call && is_single_name(node.children.front())) {
                const auto& word = tree.tokens[node.children.front().first].text;
                if ((is_one_of(word, argument_passing_words) || word == passing_word(passing_style::inout)) &&
                    !program.cpp1.holds(word) && scopes.lookup(word, point) == nullptr) {
                    auto written = word + " ";
                    for (auto token = node.op + 1; token < chain_last; ++token) {
                        if (token + 1 != node.last) written += tree.tokens[token].text;
                    }
                    diagnostics.push_back({argument_passing_code, diagnostic_severity::error,
                        {token_span(text, node.first, span).begin,
                         token_span(text, node.op, span).end},
                        "'" + word + " (' is a call of a function named '" + word + "'; a "
                        "passing marker is followed by a name: write '" + written + "'"});
                }
            }
            if (node.kind == call && tree.tokens[node.op].text == "(") {
                check_inout_arguments(node);
            }
            if (node.kind == expression_kind::argument &&
                tree.tokens[node.op].text == "forward") {
                const auto first = node.children.front().first;
                const auto& name = tree.tokens[first];
                const auto* entry = name.kind == expression_token_kind::identifier
                    ? scopes.lookup(name.text, point) : nullptr;
                if (entry == nullptr || entry->declared_parameter == nullptr ||
                    entry->declared_parameter->passing != passing_style::forward) {
                    diagnostics.push_back({"forward-argument", diagnostic_severity::error,
                        token_span(text, first, span), "'" + name.text + "' is not a "
                        "'forward' parameter; a 'forward' argument begins with the name of one"});
                }
            }
            if (node.kind == expression_kind::argument && tree.tokens[node.op].text == "out") {
                const auto& operand = node.children.front();
                if (!may_name_object(operand)) {
                    diagnostics.push_back({out_argument_code, diagnostic_severity::error,
                        {token_span(text, node.op, span).begin,
                         token_span(text, operand.last - 1, span).end},
                        "an 'out' argument names the object the call initializes, as "
                        "'f(out x)' or 'f(out v[i])', not the value of an operator"});
                }
            }
            if (node.kind == expression_kind::argument && is_one_of(tree.tokens[node.op].text, value_passing_words) &&
                !may_name_object(node.children.front()) && node.children.front().kind != is_as) {
                const auto& word = tree.tokens[node.op].text;
                const auto& operand = node.children.front();
                const auto* first = &operand;
                while (!first->children.empty() && !may_name_object(*first)) first = &first->children.front();
                diagnostics.push_back({argument_passing_code, diagnostic_severity::error,
                    {token_span(text, node.op, span).begin, token_span(text, operand.last - 1, span).end},
                    "'" + word + "' marks the whole value '" + typed_detail::spelled(tree, operand) + "', which is not an object - "
                    "to " + word + " '" + typed_detail::spelled(tree, *first) + "', write '(" + word + " " + typed_detail::spelled(tree, *first) +
                    ")'"});
            }
            for (auto index = std::size_t{0}; index < node.children.size(); ++index) {
                self(self, node.children[index],
                     postfix_chain && index == 0 ? chain_last : node.children[index].last);
            }
        };
        walk(walk, tree.root, tree.root.last);
    });
}

// A name that a pattern binds is a const reference, and a capture `x$` a const
// copy: neither is assigned, incremented, moved from or passed `out`. Clang reports a write of a part of
// its value, `n.x = 1`, or by a call.
auto check_read_only_writes(const ir_program& program, const scope_model& scopes,
                               std::vector<diagnostic>& diagnostics) -> void {
    visit_texts(program, scopes, [&](const parsed_expression& text, source_span span, scope_point point) {
        const auto& tree = text.tree();
        const auto walk = [&](const auto& self, const expression& node) -> void {
            const auto& op = tree.tokens[node.op].text;
            const auto writes = node.kind == expression_kind::assignment ||
                (node.kind == expression_kind::postfix && (op == "++" || op == "--")) ||
                (node.kind == expression_kind::argument && (op == "move" || op == "out"));
            if (writes) {
                const auto* target = &node.children.front();
                while (target->kind == expression_kind::group && target->children.size() == 1) {
                    target = &target->children.front();
                }
                const auto name = is_single_name(*target) ? std::string_view{tree.tokens[target->first].text}
                                                          : std::string_view{};
                const auto* entry = name.empty() ? nullptr : text_binding(tree, target->first, name, scopes);
                if (entry == nullptr && !name.empty()) entry = scopes.lookup(name, point);
                if (entry != nullptr && is_pattern_name(*entry)) {
                    const auto quoted = "'" + std::string{name} + "'";
                    diagnostics.push_back({"pattern-name-write", diagnostic_severity::error,
                        token_span(text, target->first, span),
                        quoted + " is read-only: it names a part of the value it was bound to - " +
                            (op == "move" ? "move that value itself, as 'move x as T', or write 'copy " +
                                                std::string{name} + "'"
                                          : "change that value itself, or a copy of " + quoted)});
                }
                // The token of a capture stands for `x$`.
                const auto* rewritten = name.empty() ? nullptr : tree.rewritten_at(target->first);
                if (rewritten != nullptr && rewritten->written.ends_with('$')) {
                    diagnostics.push_back({capture_write_code, diagnostic_severity::error,
                        token_span(text, target->first, span),
                        op == "move" ? "'" + rewritten->written + "' is a read-only copy, which cannot be moved from - "
                                           "take it as a 'move' parameter, or write 'copy " + rewritten->written + "'"
                                     : read_only_capture(rewritten->written)});
                }
            }
            for (const auto& child : node.children) self(self, child);
        };
        walk(walk, tree.root);
    });
}

// `n++` and `n--` change `n` and are not values, as Cpp1's `n++` and `++n`
// give different ones: each is a statement, an item of a `next` clause or
// another expression whose value is discarded.
auto check_increment_values(const ir_program& program, const scope_model& scopes,
                            std::vector<diagnostic>& diagnostics) -> void {
    const auto check = [&](const parsed_expression& parsed, source_span span, bool discarded) {
        const auto walk = [&](const auto& self, const expression_text& text, const expression& node,
                              bool unused) -> void {
            using enum expression_kind;
            const auto& tokens = text.tokens;
            if (node.kind == literal) {
                for (auto index = node.first; index < node.last; ++index) {
                    if (tokens[index].kind != expression_token_kind::string) continue;
                    for (const auto& nested : interpolated_texts(text, index)) self(self, nested, nested.root, false);
                }
            }
            const auto changes = node.kind == postfix && (tokens[node.op].text == "++" || tokens[node.op].text == "--");
            if (changes && !unused) {
                const auto operand = typed_detail::written(text, node.children.front());
                const auto change = operand + tokens[node.op].text;
                diagnostics.push_back({"increment-value", diagnostic_severity::error,
                    {typed_detail::token_at(text, node.first, span).begin,
                     typed_detail::token_at(text, node.last - 1, span).end},
                    "'" + change + "' is not a value - write '" + change + ";' as a statement and use '" + operand +
                        "' after it for the new value, or before it for the old one"});
            }
            const auto unused_items = unused &&
                (changes || node.kind == sequence || node.kind == group || (node.kind == fold && folds_comma(tokens, node)));
            for (auto index = std::size_t{0}; index < node.children.size(); ++index) {
                if (!compile_time_child(text, node, index)) self(self, text, node.children[index], unused_items);
            }
        };
        walk(walk, parsed.tree(), parsed.tree().root, discarded);
    };
    visit_texts(program, scopes, [&](const parsed_expression& text, source_span span, scope_point, bool discarded) {
        check(text, span, discarded);
    });
    for (const auto& function : program.function_expressions) {
        for (const auto& capture : function.captures) check(capture.expression, {}, false);
    }
}

namespace {

// Whether the operand of `text` in tokens [first, after), possibly in
// parentheses, has its address taken, `x&` or `(x)&`, rather than being an
// operand of a binary `&`, and the address is not dereferenced, as in `x&*`,
// which reads it.
auto address_taken(const expression_text& text, std::size_t first, std::size_t after) -> bool {
    const auto postfix = [&](const expression* node, std::string_view op) {
        return node != nullptr && node->kind == expression_kind::postfix &&
            text.tokens[node->op].text == op;
    };
    // `parent` is the innermost enclosing node that is not a group.
    const auto find = [&](const auto& self, const expression& node,
                          const expression* parent) -> bool {
        if (postfix(&node, "&")) {
            const auto* operand = &node.children.front();
            while (operand->kind == expression_kind::group && operand->children.size() == 1) {
                operand = &operand->children.front();
            }
            if (operand->first == first && operand->last == after) return !postfix(parent, "*");
        }
        const auto* inner = node.kind == expression_kind::group ? parent : &node;
        return std::any_of(node.children.begin(), node.children.end(), [&](const expression& child) {
            return child.first <= first && after <= child.last && self(self, child, inner);
        });
    };
    return find(find, text.root, nullptr);
}

// The member access `this.m` in `text`, `this` possibly in parentheses, whose
// `this` or name `m` is at `token`, else nullptr.
auto this_member(const expression_text& text, std::size_t token) -> const expression* {
    const auto find = [&](const auto& self, const expression& node) -> const expression* {
        if (node.kind == expression_kind::member) {
            const auto* object = &node.children.front();
            while (object->kind == expression_kind::group && object->children.size() == 1) {
                object = &object->children.front();
            }
            if (object->last == object->first + 1 && text.tokens[object->first].text == "this" &&
                (object->first == token || node.children.back().first == token)) {
                return &node;
            }
        }
        for (const auto& child : node.children) {
            if (child.first <= token && token < child.last) {
                if (const auto* found = self(self, child)) return found;
            }
        }
        return nullptr;
    };
    return find(find, text.root);
}

}  // namespace

// A constructor initializes its bases and data members in declaration order,
// a member with a default initializer included, after checking its
// preconditions, or, those that name the object, after the bases. A read of a data member that is not yet initialized, as `y`
// or `this.y`, or of a data member of a base declared here that is not yet
// initialized, in a precondition, a leading `member = value;` or
// `Base = value;` statement or a default initializer is
// `use-before-initialization`, and so, in such a statement or initializer,
// are `this` whole, `this&` anywhere but as a member's whole value, and a
// call of a member function.
auto check_member_reads(const ir_program& program, const scope_model& scopes,
                        std::vector<diagnostic>& diagnostics) -> void {
    auto analyzed = std::set<const function_body*>{};
    auto lambdas = std::unordered_map<std::string_view, const ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (is_function_expression_name(declaration.name)) {
            lambdas.emplace(declaration.name, &declaration);
        }
    });
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& type) {
        if (type.kind != declaration_kind::type) return;
        // The data members, and with the bases, in declaration order.
        auto objects = std::vector<const ir_declaration*>{};
        auto bases = std::vector<const ir_declaration*>{};
        // The first data member of each name and of each symbol.
        auto members_by_name = std::unordered_map<std::string_view, const ir_declaration*>{};
        auto members_by_symbol = std::unordered_map<symbol_id, const ir_declaration*>{};
        for (const auto& member : type.members) {
            if (member.kind == declaration_kind::object && member.alias.empty() &&
                !member.is_lazy) {
                objects.push_back(&member);
                if (member.name == "this") {
                    bases.push_back(&member);
                    continue;
                }
                members_by_name.try_emplace(member.name, &member);
                members_by_symbol.try_emplace(member.symbol, &member);
            }
        }
        // The base that `object` declares holds the data member `entry`; a
        // base is named where its type is declared.
        const auto holds = [&](const ir_declaration& object, const scope_model::entry& entry,
                               scope_point point) {
            const auto* owner = scopes.enclosing_type(point);
            return object.name == "this" && entry.kind == scope_model::entry_kind::object &&
                owner != nullptr &&
                scopes.base_member(object.type, entry.name, owner->point()) ==
                    &entry;
        };
        auto initialized = std::set<const ir_declaration*>{};
        auto reported = std::set<const ir_declaration*>{};
        // The reads in `text` after its token `from`, and in the bodies of the
        // function expressions there, which capture `this` to name a member.
        // Where a member is not yet initialized, which is so in an initializer,
        // `this` whole and a call of a member function, either of which may
        // read it, are too.
        auto check = std::function<void(const parsed_expression&, std::size_t, scope_point,
                                        source_span, bool)>{};
        check = [&](const parsed_expression& text, std::size_t from, scope_point point,
                    source_span span, bool in_initializer) {
            if (text.empty()) return;
            const auto& tokens = text.tree().tokens;
            for (auto index = from; index < tokens.size(); ++index) {
                const auto found = lambdas.find(tokens[index].text);
                if (found == lambdas.end()) continue;
                auto bodies = std::set<const function_body*>{};
                visit_declaration_texts(*found->second, scopes,
                    [&](const parsed_expression& inner, source_span at, scope_point where) {
                        check(inner, 0, where, at, in_initializer);
                    }, bodies);
            }
            for_each_mention(text.tree(), scopes, [&](const mention& value) {
                const auto token = value.path.front();
                if (value.compile_time || token < from) return;
                const auto& inner = value.text->tokens;
                const auto through_this = value.name() == "this";
                // The member `this.m` or `(this).m` a `this` names, and its name.
                const auto* member = through_this ? this_member(*value.text, value.token)
                                                  : nullptr;
                const auto* member_name = member != nullptr
                    ? &inner[member->children.back().first].text : nullptr;
                // `this` whole, or its address anywhere but as all of a
                // member's value, `p = this&`, which stores it.
                const auto address = through_this && member == nullptr &&
                    address_taken(*value.text, value.token, value.token + 1);
                const auto stored = address && value.text == &text.tree() &&
                    std::all_of(tokens.begin() + static_cast<std::ptrdiff_t>(from), tokens.end(),
                        [](const auto& token) {
                            return token.text == "this" || token.text == "&" || token.text == "(" ||
                                token.text == ")" || token.text == ";";
                        });
                if (in_initializer && through_this && member == nullptr && !stored) {
                    diagnostics.push_back({use_before_initialization_code,
                        diagnostic_severity::error, mention_span(text, value, span),
                        std::string{address ? "'this&' escapes" : "'this' is used"} +
                        " before every member was initialized, so a member it reads may not be "
                        "(members are initialized in the order they are declared)"});
                    return;
                }
                if (in_initializer && (value.function_name || value.callee_of != nullptr)) {
                    const auto* owner = scopes.enclosing_type(point);
                    const auto* called = named_at(scopes, value.name(), point);
                    if (owner != nullptr && called != nullptr &&
                        called->kind == scope_model::entry_kind::function && called->has_this &&
                        (value.callee_of != nullptr ||
                         this_member(*value.text, value.token) != nullptr)) {
                        if (called->scope == owner->inner) {
                            diagnostics.push_back({use_before_initialization_code,
                                diagnostic_severity::error, mention_span(text, value, span),
                                "member function " + value.name() + " is called before every "
                                "member was initialized, so a member it reads may not be "
                                "(members are initialized in the order they are declared)"});
                            return;
                        }
                        // A base's member function reads that base.
                        for (const auto* base : bases) {
                            const auto* found =
                                scopes.base_member(base->type, called->name, owner->point());
                            if (initialized.contains(base) || found == nullptr ||
                                found->scope != called->scope) {
                                continue;
                            }
                            if (!reported.insert(base).second) return;
                            diagnostics.push_back({use_before_initialization_code,
                                diagnostic_severity::error, mention_span(text, value, span),
                                "member function " + value.name() + " of base '" +
                                base->type.text + "' is called before the base was "
                                "initialized (bases and members are initialized in the order "
                                "they are declared)"});
                            return;
                        }
                    }
                }
                if (value.function_name) return;
                const auto* entry = through_this ? nullptr
                                                 : named_at(scopes, value.name(), point);
                const auto* read = [&]() -> const ir_declaration* {
                    if (through_this) {
                        if (member_name == nullptr) return nullptr;
                        const auto found = members_by_name.find(*member_name);
                        return found == members_by_name.end() ? nullptr : found->second;
                    }
                    if (entry == nullptr) return nullptr;
                    const auto found = members_by_symbol.find(entry->symbol);
                    return found == members_by_symbol.end() ? nullptr : found->second;
                }();
                // Taking a member's address, `b&` or `this.b&`, does not read it.
                if (read != nullptr &&
                    (member != nullptr ? address_taken(*value.text, member->first, member->last)
                                       : address_taken(*value.text, value.token, value.token + 1))) {
                    return;
                }
                if (read != nullptr) {
                    if (initialized.contains(read) || !reported.insert(read).second) return;
                    diagnostics.push_back({use_before_initialization_code,
                        diagnostic_severity::error, mention_span(text, value, span),
                        "member " + read->name + " is used before it was initialized "
                        "(members are initialized in the order they are declared)"});
                    return;
                }
                if (member_name != nullptr) entry = named_at(scopes, *member_name, point);
                if (entry == nullptr) return;
                for (const auto* base : bases) {
                    if (initialized.contains(base) || !holds(*base, *entry, point)) continue;
                    if (!reported.insert(base).second) return;
                    diagnostics.push_back({use_before_initialization_code,
                        diagnostic_severity::error, mention_span(text, value, span),
                        "member " + entry->name + " of base '" + base->type.text + "'" +
                        " is used before the base was initialized (bases and members are "
                        "initialized in the order they are declared)"});
                    return;
                }
            }, &program.function_expressions);
        };
        // A default initializer runs after the members declared before it; a
        // read of its own member is `own-initializer`.
        for (const auto* member : objects) {
            // A base's initializer cannot read the base's own members.
            if (member->name != "this") initialized.insert(member);
            if (!member->function_statements) {
                // A base is no declaration of its own.
                const auto point = scopes.inside(member->symbol);
                check(member->body, 0, point.valid() ? point : scopes.inside(type.symbol),
                      member->span, true);
            }
            initialized.insert(member);
        }
        for (const auto& function : type.members) {
            if (!is_constructor(function)) continue;
            initialized.clear();
            reported.clear();
            if (!function.is_generated) {
                // A precondition that names the object is checked after the bases.
                if (precondition_names_object(function, scopes, scopes.inside(function.symbol))) {
                    initialized.insert(bases.begin(), bases.end());
                }
                for (const auto& contract : function.contracts) {
                    if (contract.is_post || contract.is_unevaluated()) continue;
                    const auto point = scopes.inside(function.symbol);
                    for (const auto& flag : contract.flags) {
                        check(flag, 0, point, function.span, false);
                    }
                    check(contract.group_expression(), 0, point, function.span, false);
                    check(contract.condition, 0, point, function.span, false);
                    check(contract.message, 0, point, function.span, false);
                }
                initialized.clear();
            }
            if (function.initializer_statements == 0 ||
                !analyzed.insert(function.function_statements.get()).second) {
                continue;
            }
            // The first initializer of each member or base, by name.
            auto initializers = std::unordered_map<std::string_view,
                                                   const ir_declaration::member_initializer*>{};
            auto base_initializers = initializers;
            for (const auto& value : function.member_initializers) {
                initializers.try_emplace(value.member, &value);
                if (value.is_base) base_initializers.try_emplace(value.member, &value);
            }
            const auto first = [](const auto& map, std::string_view name)
                -> const ir_declaration::member_initializer* {
                const auto found = map.find(name);
                return found == map.end() ? nullptr : found->second;
            };
            const auto sources = initializer_sources{function};
            for (const auto* member : objects) {
                const auto* initializer = member->name == "this"
                    ? first(base_initializers, member->type.text)
                    : first(initializers, member->name);
                if (member->name != "this" && !member->base_helper.empty()) {
                    // The earlier of the initializers of the member and of its helper base.
                    const auto* helper = first(initializers, member->base_helper);
                    if (initializer == nullptr ||
                        (helper != nullptr && helper < initializer)) {
                        initializer = helper;
                    }
                }
                const auto* source = initializer == nullptr ? nullptr
                                                            : sources.find(*initializer);
                if (source != nullptr) {
                    const auto& text = source->as<statement::expression_form>().text;
                    const auto& tokens = text.tree().tokens;
                    const auto assigned = static_cast<std::size_t>(
                        std::find_if(tokens.begin(), tokens.end(),
                            [](const auto& token) { return token.text == "="; }) -
                        tokens.begin());
                    check(text, assigned + 1, scopes.at(*source), source->span, true);
                }
                initialized.insert(member);
            }
        }
    });
}

// A written assignment, `operator=: (inout this, ...)`, sets each member that
// no leading statement sets from `that` or its default initializer, before the
// next leading statement or the rest of the body. A later mention of one, as
// `m` or `this.m`, which would find the old value gone, is
// `member-already-set`, once for each member. A whole `this`, a call of a
// member function and a base's member, which may read one too, are not.
auto check_implicitly_set_members(const ir_program& program, const scope_model& scopes,
                                  std::vector<diagnostic>& diagnostics) -> void {
    struct set_member final {
        const ir_declaration::member_initializer* initializer;
        const ir_declaration* member;
        // Where the first statement after it is set begins.
        source_position from;
    };
    auto lambdas = std::unordered_map<std::string_view, const ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (is_function_expression_name(declaration.name)) lambdas.emplace(declaration.name, &declaration);
    });
    const auto before = [](source_position left, source_position right) {
        return std::pair{left.line, left.column} < std::pair{right.line, right.column};
    };
    const auto check_function = [&](const ir_declaration& type, const ir_declaration& function) {
        const auto& statements = function.function_statements->statements;
        auto from = function.initializer_statements < statements.size()
            ? std::optional{statements[function.initializer_statements]->span.begin} : std::nullopt;
        const auto sources = initializer_sources{function};
        auto set = std::vector<set_member>{};
        for (const auto& initializer : function.that_assignments | std::views::reverse) {
            if (const auto* source = sources.find(initializer)) from = source->span.begin;
            else if (from && !initializer.is_base && !initializer.member.empty()) {
                const auto member = std::ranges::find_if(type.members, [&](const ir_declaration& value) {
                    return value.kind == declaration_kind::object && value.name == initializer.member;
                });
                if (member != type.members.end() && !member->is_generated && member->generated_by.empty()) {
                    set.push_back({&initializer, &*member, *from});
                }
            }
        }
        if (set.empty()) return;
        // `at` is the statement of the function that `text` is in.
        auto check = std::function<void(const parsed_expression&, source_span, scope_point, source_position)>{};
        check = [&](const parsed_expression& text, source_span span, scope_point point, source_position at) {
            for (const auto& token : text.tree().tokens) {
                const auto found = lambdas.find(token.text);
                if (found == lambdas.end()) continue;
                auto bodies = std::set<const function_body*>{};
                visit_declaration_texts(*found->second, scopes,
                    [&](const parsed_expression& inner, source_span inner_span, scope_point where) {
                        check(inner, inner_span, where, at);
                    }, bodies);
            }
            for_each_mention(text.tree(), scopes, [&](const mention& value) {
                if (value.compile_time || value.function_name) return;
                const auto* access = value.name() == "this" ? this_member(*value.text, value.token) : nullptr;
                const auto* named = access == nullptr ? named_at(scopes, value.name(), point) : nullptr;
                const auto found = std::ranges::find_if(set, [&](const set_member& earlier) {
                    return !before(at, earlier.from) &&
                        (access != nullptr
                             ? value.text->tokens[access->children.back().first].text == earlier.member->name
                             : named != nullptr && named->symbol == earlier.member->symbol);
                });
                if (found == set.end()) return;
                const auto& name = found->member->name;
                const auto from_that = that_parameter(function) != nullptr;
                diagnostics.push_back({"member-already-set", diagnostic_severity::error,
                    mention_span(text, value, span),
                    "'" + name + "' was already set to " + (from_that ? "" : "its default ") + "'" +
                        found->initializer->value + "' before this statement, since the body does not begin with '" +
                        name + " = ...' - begin it with that, in declaration order, or with '" + name +
                        " = _;' to keep the old value"});
                set.erase(found);
            }, &program.function_expressions);
        };
        auto bodies = std::set<const function_body*>{};
        visit_declaration_texts(function, scopes,
            [&](const parsed_expression& text, source_span span, scope_point point) {
                check(text, span, point, span.begin);
            }, bodies);
    };
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& type) {
        if (type.kind != declaration_kind::type) return;
        for (const auto& function : type.members) {
            if (is_assignment(function) && !function.is_generated && function.function_statements) {
                check_function(type, function);
            }
        }
    });
}

// Namespace-scope objects are initialized in the order they are declared, so
// an initializer that reads one declared later, other than its address
// `x&` or in a function expression's body, is `use-before-initialization`.
auto check_namespace_object_reads(const ir_program& program, const scope_model& scopes,
                                  std::vector<diagnostic>& diagnostics) -> void {
    auto objects = std::vector<const ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind == declaration_kind::object &&
            (declaration.scope == declaration_scope::file ||
             declaration.scope == declaration_scope::namespace_scope) &&
            declaration.alias.empty() && !declaration.is_lazy && !declaration.is_generated &&
            declaration.template_parameters.empty()) {
            objects.push_back(&declaration);
        }
    });
    // The position of the last object that declares each symbol.
    auto last_of = std::unordered_map<symbol_id, std::size_t>{};
    for (auto index = std::size_t{0}; index < objects.size(); ++index) {
        last_of[objects[index]->symbol] = index;
    }
    for (auto reader = objects.begin(); reader != objects.end(); ++reader) {
        const auto& text = (*reader)->body;
        if (text.empty()) continue;
        const auto point = scopes.inside((*reader)->symbol);
        if (!point.valid()) continue;
        auto reported = false;
        // A read of `name`, at `at()`, in tokens [first, after) of `in`.
        const auto read = [&](const expression_text& in, const auto& at, std::size_t first,
                              std::size_t after, const std::string& name) {
            if (reported || address_taken(in, first, after)) return;
            const auto* entry = scopes.lookup(name, point);
            if (entry == nullptr) return;
            entry = scopes.resolve(*entry);
            const auto last = last_of.find(entry->symbol);
            if (last == last_of.end() ||
                last->second <= static_cast<std::size_t>(reader - objects.begin())) {
                return;
            }
            reported = true;
            diagnostics.push_back({use_before_initialization_code, diagnostic_severity::error, at(),
                "'" + name + "' is used before it was initialized (namespace-scope "
                "objects are initialized in the order they are declared)"});
        };
        for_each_mention(text.tree(), scopes, [&](const mention& value) {
            if (value.compile_time || value.function_name) return;
            read(*value.text, [&] { return mention_span(text, value, (*reader)->span); },
                 value.token, value.token + 1, value.name());
        }, &program.function_expressions);
        // A qualified name, `N::x`, is no mention, also in a capture. `located`
        // is the text that holds `in`'s tokens, or, with a `path` as a
        // mention's, the interpolation in it that does.
        const auto qualified = [&](const auto& self, const parsed_expression* located,
                                   const std::vector<std::size_t>& path, const expression_text& in,
                                   const expression& node, source_span at) -> void {
            const auto span_of = [&](std::size_t token) {
                if (path.empty()) return token_span(*located, token, at);
                auto inner = path;
                inner.push_back(token);
                return interpolated_span(*located, inner).value_or(at);
            };
            if (node.kind == expression_kind::name) {
                const auto name = name_spelling(in, node);
                if (name.find("::") != name.npos) {
                    read(in, [&] { return span_of(node.first); }, node.first, node.last, name);
                }
                else if (const auto* found = is_function_expression_name(name)
                             ? find_function_expression(program.function_expressions, name)
                             : nullptr) {
                    for (const auto& capture : found->captures) {
                        self(self, &capture.expression, {}, capture.expression.tree(),
                             capture.expression.tree().root, at);
                    }
                }
                return;
            }
            if (node.kind == expression_kind::literal) {
                for (auto index = node.first; index < node.last; ++index) {
                    if (in.tokens[index].kind != expression_token_kind::string) continue;
                    const auto nested = interpolated_expressions(in.tokens[index].text);
                    // A nested literal is located only where it is reported.
                    const auto literal = path.empty() ? span_of(index) : at;
                    for (auto ordinal = std::size_t{0}; ordinal < nested.size(); ++ordinal) {
                        const auto parsed = parse_expression_text(nested[ordinal], in.grammar);
                        auto inner = path;
                        inner.insert(inner.end(), {index, ordinal});
                        self(self, located, inner, parsed, parsed.root, literal);
                    }
                }
                return;
            }
            const auto children = node.kind == expression_kind::member ? std::size_t{1}
                                                                        : node.children.size();
            for (auto index = std::size_t{0}; index < children; ++index) {
                if (!compile_time_child(in, node, index)) {
                    self(self, located, path, in, node.children[index], at);
                }
            }
        };
        qualified(qualified, &text, {}, text.tree(), text.tree().root, (*reader)->span);
    }
}

// A using-declaration names no namespace, and a using-directive and a
// namespace alias name only a namespace, where the name is declared in Cpp2.
auto check_namespace_names(const ir_program& program, const scope_model& scopes,
                           std::vector<diagnostic>& diagnostics) -> void {
    const auto check = [&](const std::string& name, bool alias, source_span span) {
        const auto directive = name.ends_with(wildcard_suffix);
        const auto target = std::string{without_suffix(name, wildcard_suffix)};
        const auto point = scopes.at(span.begin);
        // A using-directive's or namespace alias's name finds only a
        // namespace, so no other declaration hides one.
        const auto* entry = alias || directive ? scopes.lookup_namespace(target, point) : nullptr;
        if (entry == nullptr) entry = scopes.lookup(target, point);
        if (entry == nullptr) return;
        // Namespace aliases that name each other.
        auto seen = std::vector<const scope_model::entry*>{};
        for (const auto* next = entry; next != nullptr && !next->target.empty() &&
             next->kind == scope_model::entry_kind::namespace_node;
             next = scopes.alias_target(*next)) {
            if (std::find(seen.begin(), seen.end(), next) != seen.end()) {
                diagnostics.push_back({alias ? invalid_namespace_alias_code : invalid_using_declaration_code,
                    diagnostic_severity::error, span, "'" + target + "' is a namespace alias that "
                    "names itself through namespace aliases, so it names no namespace"});
                return;
            }
            seen.push_back(next);
        }
        entry = scopes.resolve(*entry);
        const auto is_namespace = entry->kind == scope_model::entry_kind::namespace_node;
        if (alias || directive) {
            if (is_namespace) return;
            diagnostics.push_back({alias ? invalid_namespace_alias_code : invalid_using_declaration_code,
                diagnostic_severity::error, span, std::string{alias ? "a namespace alias"
                : "a using-directive"} + " names a namespace, and '" + target + "' is not one"});
        }
        else if (is_namespace) {
            diagnostics.push_back({invalid_using_declaration_code, diagnostic_severity::error, span,
                "'" + target + "' is a namespace, which a using-declaration cannot name - write "
                "'using " + target + "::_;' for its names"});
        }
    };
    // Its kind, through a using-declaration, or 0.
    const auto kind_of = [&](const scope_model::entry& value) {
        const auto* resolved = value.kind == scope_model::entry_kind::using_name
            ? scopes.lookup(value.target, value.point()) : &value;
        if (resolved != nullptr) resolved = scopes.resolve(*resolved);
        if (resolved == nullptr) return 0u;
        return resolved->kind == scope_model::entry_kind::type ? name_kinds::type
            : resolved->kind == scope_model::entry_kind::function ? name_kinds::function
            : resolved->kind == scope_model::entry_kind::object ? name_kinds::object : 0u;
    };
    // A using-declaration in a namespace or type, of a type where that scope
    // also declares a function or object of its name, or of one of those where
    // it declares a type, directly or by an earlier using-declaration, hides
    // the type as two such declarations do, unless the name's kind is unknown.
    const auto check_hiding = [&](const ir_declaration& declaration) {
        const auto point = scopes.outside(declaration.symbol);
        const auto name = std::string{detail::simple_name(declaration.using_name)};
        if (scopes.kind_unknown(point.scope, name)) return;
        const auto entries = scopes.declared(point.scope, name);
        const auto self = std::find_if(entries.begin(), entries.end(), [&](const auto* value) {
            return value->kind == scope_model::entry_kind::using_name &&
                value->span.begin.line == declaration.span.begin.line &&
                value->span.begin.column == declaration.span.begin.column;
        });
        if (self == entries.end()) return;
        const auto kind = kind_of(**self);
        if (kind == 0) return;
        for (const auto* other : entries) {
            if (other == *self || (other->kind == scope_model::entry_kind::using_name &&
                                   scopes.index_of(*other) > scopes.index_of(**self))) {
                continue;
            }
            const auto both = kind | kind_of(*other);
            if (name_kinds::hides_type(both)) {
                diagnostics.push_back(name_kinds::hidden_type(declaration.span, name, both));
                return;
            }
        }
    };
    // A member template of a dependent base lowers to an alias template,
    // `template<typename... U> using Inner = ...`, which takes only types.
    const auto check_member_template = [&](const ir_declaration& declaration) {
        const auto point = scopes.outside(declaration.symbol);
        if (declaration.scope != declaration_scope::type_scope ||
            declaration.using_name.find('<') == std::string::npos || !scopes.in_template(point)) {
            return;
        }
        const auto* found = scopes.lookup(declaration.using_name, point);
        if (found != nullptr) found = scopes.resolve(*found);
        if (found != nullptr && found->kind == scope_model::entry_kind::type &&
            found->is_template && scopes.has_value_template_parameter(*found)) {
            diagnostics.push_back({invalid_using_declaration_code, diagnostic_severity::error,
                declaration.span, "'" + declaration.using_name + "' is a member template of a "
                "dependent base with a value template parameter, which a using-declaration "
                "cannot name - declare an alias template of it instead"});
        }
    };
    const auto check_declaration = [&](const ir_declaration& declaration) {
        if (declaration.kind == declaration_kind::using_declaration) {
            check(declaration.using_name, false, declaration.span);
            if (!declaration.using_name.ends_with(wildcard_suffix)) check_hiding(declaration);
            check_member_template(declaration);
        }
        else if (declaration.kind == declaration_kind::namespace_node &&
                 !declaration.alias.empty()) {
            check(declaration.alias.source(), true, declaration.span);
        }
    };
    ir_detail::visit_declarations(program.declarations, check_declaration,
        [&](const statement& value) {
            if (const auto* form = std::get_if<statement::using_form>(&value.form)) {
                check(form->name, false, value.span);
            }
            else if (const auto* local = std::get_if<statement::declaration_form>(&value.form);
                     local != nullptr && local->declaration &&
                     local->declaration->kind == declaration_kind::namespace_node &&
                     !local->declaration->alias.empty()) {
                check(local->declaration->alias, true, value.span);
            }
        });
}

namespace {

// Whether `text` holds a call of the name at token `callee`, also in parentheses.
auto calls_name(const expression_text& text, const expression& node, std::size_t callee) -> bool {
    if (node.kind == expression_kind::call && text.tokens[node.op].text == "(") {
        const auto& called = ungrouped(text.tokens, node.children.front());
        if (is_single_name(called) && called.first == callee) return true;
    }
    return std::ranges::any_of(node.children, [&](const expression& child) {
        return child.first <= callee && callee < child.last && calls_name(text, child, callee);
    });
}

}  // namespace

// Rejects an object, object alias, local or statement parameter whose
// initializer uses its own name: the mention finds the declaration being
// initialized. Its address `x&`, also captured as `x&$`, is no use, unless
// it is dereferenced, `x&*`, also by a function expression called there
// whose body dereferences the capture, `:() -> int = x&$* + 1;()`.
auto check_own_initializers(const ir_program& program, const scope_model& scopes,
                            std::vector<diagnostic>& diagnostics) -> void {
    auto lambdas = std::unordered_map<std::string_view, const ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (is_function_expression_name(declaration.name)) {
            lambdas.emplace(declaration.name, &declaration);
        }
    });
    // Whether the capture `value`, in a function expression of `initializer`,
    // is dereferenced by that function expression's body, called there.
    const auto dereferenced = [&](const parsed_expression& initializer, const mention& value) {
        const auto& tree = initializer.tree();
        if (value.capture == nullptr || value.path.size() != 2 ||
            !calls_name(tree, tree.root, value.path.front())) {
            return false;
        }
        const auto& name = tree.tokens[value.path.front()].text;
        const auto* function = find_function_expression(program.function_expressions, name);
        const auto lambda = lambdas.find(name);
        if (function == nullptr || lambda == lambdas.end()) return false;
        const auto capture = std::ranges::find_if(function->captures,
            [&](const auto& item) { return &item == value.capture; });
        if (capture == function->captures.end()) return false;
        const auto dereferences = [&](const auto& self, const expression_text& text,
                                      const expression& node) -> bool {
            if (node.kind == expression_kind::postfix && text.tokens[node.op].text == "*") {
                const auto& operand = ungrouped(text.tokens, node.children.front());
                if (is_single_name(operand) && text.tokens[operand.first].text == capture->name) {
                    return true;
                }
            }
            return std::ranges::any_of(node.children, [&](const expression& child) {
                return self(self, text, child);
            });
        };
        auto found = false;
        auto bodies = std::set<const function_body*>{};
        visit_declaration_texts(*lambda->second, scopes,
            [&](const parsed_expression& text, source_span, scope_point) {
                found = found || (!text.empty() &&
                                  dereferences(dereferences, text.tree(), text.tree().root));
            }, bodies);
        return found;
    };
    const auto deduced_type = [](const type_id& type) { return type.core().is_wildcard(); };
    // With a deduced type, no mention is of use: its type is the initializer's.
    const auto check = [&](const parsed_expression& initializer, const scope_model::entry* entry,
                           scope_point point, source_span span, bool deduced) {
        if (entry == nullptr || initializer.empty()) return;
        auto reported = false;
        for_each_mention(initializer.tree(), scopes, [&](const mention& value) {
            if (reported || (value.compile_time && !deduced) || value.function_name ||
                scopes.lookup(value.name(), point) != entry ||
                (!deduced && address_taken(*value.text, value.token, value.token + 1) &&
                 !dereferenced(initializer, value))) {
                return;
            }
            reported = true;
            diagnostics.push_back({own_initializer_code, diagnostic_severity::error,
                mention_span(initializer, value, span),
                "'" + value.name() + "' cannot be used in its own initializer"});
        }, &program.function_expressions);
        // A qualified name, as `N::g` or `::g`, outside a compile-time context,
        // also in a string interpolation, which `path` leads to as a mention's does.
        auto path = std::vector<std::size_t>{};
        const auto qualified = [&](const auto& self, const expression_text& text,
                                   const expression& node, bool compile_time) -> void {
            if (reported) return;
            if (node.kind == expression_kind::name) {
                const auto name = name_spelling(text, node);
                if ((deduced || !compile_time) && name.find("::") != std::string::npos &&
                    scopes.lookup(name, point) == entry &&
                    (deduced || !address_taken(text, node.first, node.last))) {
                    reported = true;
                    path.push_back(node.first);
                    diagnostics.push_back({own_initializer_code, diagnostic_severity::error,
                        interpolated_span(initializer, path)
                            .value_or(token_span(initializer, path.front(), span)),
                        "'" + name + "' cannot be used in its own initializer"});
                }
                return;
            }
            if (node.kind == expression_kind::literal) {
                for (auto index = node.first; index < node.last; ++index) {
                    if (text.tokens[index].kind != expression_token_kind::string) continue;
                    const auto nested = interpolated_texts(text, index);
                    for (auto ordinal = std::size_t{0}; ordinal < nested.size(); ++ordinal) {
                        path.insert(path.end(), {index, ordinal});
                        self(self, nested[ordinal], nested[ordinal].root, compile_time);
                        if (reported) return;
                        path.resize(path.size() - 2);
                    }
                }
            }
            for (auto index = std::size_t{0}; index < node.children.size(); ++index) {
                if (node.kind == expression_kind::member && index == 1) continue;
                self(self, text, node.children[index],
                     compile_time || compile_time_child(text, node, index));
            }
        };
        qualified(qualified, initializer.tree(), initializer.tree().root, false);
    };
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind != declaration_kind::object || declaration.is_generated ||
            declaration.function_statements) {
            return;
        }
        const auto point = scopes.inside(declaration.symbol);
        const auto* entry = point.valid() ? scopes.lookup(declaration.name, point) : nullptr;
        check(declaration.alias.empty() ? declaration.body : declaration.alias,
              entry, point, declaration.span, deduced_type(declaration.type));
    }, [&](const statement& value) {
        if (const auto* form = std::get_if<statement::declaration_form>(&value.form);
            form != nullptr && form->declaration &&
            form->declaration->kind == declaration_kind::object) {
            check(form->declaration->initializer, scopes.declared_by(value), scopes.at(value),
                  value.span, deduced_type(form->declaration->type));
        }
        if (const auto* block = std::get_if<statement::block_form>(&value.form)) {
            for (const auto& parameter : block->parameters) {
                check(parameter.initializer, scopes.declared_as(parameter.value),
                      scopes.at(parameter), value.span, deduced_type(parameter.value.type));
            }
        }
    });
}

namespace {

// Reports a capture whose expression is no value: a member function of a type
// declared here, `x.f$()` or `f$()` in a member function, or a type, namespace
// or concept declared here. `at` is where the capture is evaluated.
auto check_capture_value(const parsed_expression& captured, scope_point at, source_span span,
                         const scope_model& scopes, const known_types& types,
                         std::vector<diagnostic>& diagnostics) -> bool {
    const auto& tree = captured.tree();
    if (tree.root.children.size() == 1 &&
        tree.root.children.front().kind == expression_kind::member) {
        const auto& member = tree.root.children.front();
        const auto object = types.type_of(tree, member.children[0], at);
        const auto* type = object ? types.declared_type(*object) : nullptr;
        const auto* found = type != nullptr && is_single_name(member.children[1])
            ? scopes.member(*type, tree.tokens[member.children[1].first].text) : nullptr;
        if (found != nullptr && found->kind == scope_model::entry_kind::function) {
            const auto& written = captured.source();
            // The object before the member access `.` or `..`.
            auto access = written.rfind('.');
            while (access > 0 && written[access - 1] == '.') --access;
            auto object_text = written.substr(0, access);
            while (!object_text.empty() && object_text.back() == ' ') object_text.pop_back();
            const auto op = written.substr(access, written.rfind('.') + 1 - access);
            diagnostics.push_back({invalid_capture_code, diagnostic_severity::error,
                token_span(captured, member.first, span),
                "'" + written + "' is a member function, which a '$' capture cannot "
                "copy - capture the object, '" + object_text + "$" + op + found->name +
                "()', or the result of the call, '" + written + "()$'"});
            return true;
        }
    }
    if (tree.root.children.size() == 1 && is_single_name(tree.root.children.front())) {
        const auto& name = tree.tokens[tree.root.children.front().first].text;
        const auto* found = scopes.lookup(name, at);
        if (found != nullptr) found = scopes.resolve(*found);
        if (found != nullptr && found->kind == scope_model::entry_kind::function &&
            scopes.enclosing_type(found->point()) != nullptr &&
            scopes.overload_has_this(*found)) {
            diagnostics.push_back({invalid_capture_code, diagnostic_severity::error,
                token_span(captured, 0, span),
                "'" + name + "' is a member function, which a '$' capture cannot copy - "
                "call it, '" + name + "()', or capture the result of the call, '" +
                name + "()$'"});
            return true;
        }
        using enum scope_model::entry_kind;
        if (found != nullptr &&
            (found->kind == type || found->kind == namespace_node ||
             found->kind == concept_declaration)) {
            diagnostics.push_back({invalid_capture_code, diagnostic_severity::error,
                token_span(captured, 0, span),
                "'" + name + "' is not a value, which a '$' capture copies - use '" +
                name + "' without '$'"});
            return true;
        }
    }
    return false;
}

}  // namespace

// Rejects a function expression, or an inspect expression or for-comprehension,
// which lowers to a lambda, in a template parameter's type of a type or function, or in a
// parameter's or return type of a templated function: each Cpp1 declaration
// of the template would hold its own lambda, so they would declare different
// templates.
auto check_template_signature_lambdas(const ir_program& program, const scope_model& scopes,
                                      std::vector<diagnostic>& diagnostics) -> void {
    const auto lambda_in = [](const type_id& type) -> std::string_view {
        const auto& text = type.text;
        for (auto begin = std::size_t{0}; begin < text.size();) {
            const auto word = [&](std::size_t at) {
                return at < text.size() && (std::isalnum(static_cast<unsigned char>(text[at])) ||
                                            text[at] == '_');
            };
            if (!word(begin)) { ++begin; continue; }
            auto end = begin;
            while (word(end)) ++end;
            const auto name = std::string_view{text}.substr(begin, end - begin);
            if (is_function_expression_name(name)) return "a function expression";
            if (name == "inspect") return "an inspect expression";
            if (name == "for") return "a for-comprehension";
            begin = end;
        }
        return {};
    };
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        const auto function = declaration.kind == declaration_kind::function;
        if ((!function && declaration.kind != declaration_kind::type) ||
            declaration.is_generated || is_function_expression_name(declaration.name)) {
            return;
        }
        auto types = std::vector<const type_id*>{};
        for (const auto& parameter : declaration.template_parameters) {
            types.push_back(&parameter.type);
        }
        if (function && scopes.in_template(scopes.inside(declaration.symbol))) {
            for (const auto& parameter : declaration.parameters) types.push_back(&parameter.type);
            if (declaration.named_returns.empty()) types.push_back(&declaration.type);
        }
        for (const auto* type : types) {
            const auto lambda = lambda_in(*type);
            if (lambda.empty()) continue;
            diagnostics.push_back({"template-signature-function-expression",
                diagnostic_severity::error, type->span.begin.line != 0 ? type->span
                                                                         : declaration.span,
                "a template parameter's type, or a templated function's parameter or "
                "return type, cannot contain " + std::string{lambda} + ", since each "
                "declaration of the template would have its own lambda - name a constexpr "
                "function instead"});
            return;
        }
    });
}

// An argument that every candidate of its call, and at least one, takes
// `out`, while no unseen function may be called, or that a call through a
// pointer of a known function type takes `out`, is written `out x`, and the
// receiver of a UFCS call `x.f()` cannot be one.
auto check_unmarked_out_arguments(const ir_program& program, const known_types& types,
                                  std::vector<diagnostic>& diagnostics) -> void {
    const auto out = [](const parameter& found) {
        return found.passing == passing_style::out && found.name != "this";
    };
    const auto& scopes = types.scopes();
    // The one function `g` whose address `g&`, or `g<T>&` of a template,
    // initializes the local of deduced type that `callee` names, or null.
    const auto addressed_function = [&](const expression_text& tree, const expression& callee,
                                        scope_point point) -> const ir_declaration* {
        const auto* local = is_single_name(callee)
            ? scopes.lookup(tree.tokens[callee.first].text, point) : nullptr;
        const auto* declaring = local != nullptr && local->kind == scope_model::entry_kind::object
            ? local->declaring_statement : nullptr;
        const auto* form = declaring != nullptr
            ? std::get_if<statement::declaration_form>(&declaring->form) : nullptr;
        if (form == nullptr || !form->declaration || !form->declaration->type.is_wildcard() ||
            form->declaration->initializer.empty()) {
            return nullptr;
        }
        const auto& initializer = form->declaration->initializer.tree();
        const auto* whole = whole_expression(initializer);
        if (whole == nullptr || whole->kind != expression_kind::postfix ||
            initializer.tokens[whole->op].text != "&" || whole->children.size() != 1) {
            return nullptr;
        }
        // `g&` or, for a function template, `g<T>&`.
        const auto& operand = whole->children.front();
        const auto specialized = operand.kind == expression_kind::name &&
            operand.last > operand.first + 1 && initializer.tokens[operand.first + 1].text == "<";
        if (!is_single_name(operand) && !specialized) return nullptr;
        const auto* named = scopes.lookup(initializer.tokens[operand.first].text,
                                          scopes.at(*declaring));
        if (named == nullptr || named->kind != scope_model::entry_kind::function ||
            named->has_this) {
            return nullptr;
        }
        const auto functions = types.overloads(named);
        return functions.size() == 1 &&
                functions.front()->template_parameters.empty() != specialized
            ? functions.front() : nullptr;
    };
    // Whether the callee of `call` is a pointer of a known function type, or
    // a local that `g&` initializes, whose parameter for argument `argument`
    // is `out`.
    const auto pointer_takes_out = [&](const expression_text& tree, const expression& call,
                                       std::size_t argument, scope_point point) {
        if (const auto* function = addressed_function(tree, call.children.front(), point)) {
            const auto& parameters = function->parameters;
            if (argument > parameters.size() ||
                std::ranges::any_of(parameters.begin(), parameters.begin() + argument,
                                    [](const parameter& found) { return found.is_variadic; })) {
                return false;
            }
            return parameters[argument - 1].passing == passing_style::out;
        }
        const auto callee = types.type_of(tree, call.children.front(), point);
        if (!callee) return false;
        const auto function = unaliased(callee->type, scopes, callee->point);
        const auto& signature = function.core();
        if (!signature.is_function() || argument > signature.parameters.size()) return false;
        for (auto index = std::size_t{0}; index < argument; ++index) {
            if (signature.parameters[index].is_variadic) return false;
        }
        return signature.parameters[argument - 1].passing == passing_style::out;
    };
    // The name of the `out` parameter that argument `argument` of `call`
    // binds, which a pointer's may lack, or nothing.
    const auto out_parameter = [&](const expression_text& tree, const expression& call,
                                   std::size_t argument, scope_point point) -> std::optional<std::string> {
        const auto candidates = types.callees(tree, call, point);
        if (candidates.functions.empty()) {
            return argument > 0 && pointer_takes_out(tree, call, argument, point)
                ? std::optional{std::string{}} : std::nullopt;
        }
        if (candidates.unseen_function || !candidates.all_bind(argument, out)) return std::nullopt;
        return candidates.parameter_for(*candidates.functions.front(), argument)->name;
    };
    visit_texts(program, scopes, [&](const parsed_expression& parsed, source_span span, scope_point point) {
        typed_detail::visit_nodes(parsed.tree(), parsed.tree().root,
                                  [&](const expression_text& text, const expression& node) {
            if (node.kind != expression_kind::call || text.tokens[node.op].text != "(") return;
            const auto report = [&](const expression& argument, std::size_t index) {
                const auto& operand = ungrouped(text.tokens, argument);
                // `f(out (x))`, a marker followed by no name, is `argument-passing`.
                const auto marked = operand.kind == expression_kind::call &&
                    is_single_name(operand.children.front()) &&
                    is_passing_word(text.tokens[operand.children.front().first].text);
                const auto parameter = marked ? std::nullopt : out_parameter(text, node, index, point);
                if (!parameter) return;
                const auto passed = typed_detail::written(text, operand);
                if (const auto* rewritten = is_single_name(operand) ? text.rewritten_at(operand.first) : nullptr;
                    rewritten != nullptr && rewritten->written.ends_with('$')) {
                    diagnostics.push_back({capture_write_code, diagnostic_severity::error,
                        typed_detail::token_at(text, operand.first, span), read_only_capture(rewritten->written)});
                    return;
                }
                const auto takes = "the 'out' parameter" +
                    (parameter->empty() ? std::string{} : " '" + *parameter + "'");
                const auto fix = [&] {
                    if (index > 0) return "'out " + passed + "'";
                    return "the call as '" +
                        typed_detail::written(text, node.children.front().children.back()) + "(out " +
                        passed + (node.children.size() > 1 ? ", ...)'" : ")'");
                };
                diagnostics.push_back({unmarked_out_argument_code, diagnostic_severity::error,
                    {typed_detail::token_at(text, argument.first, span).begin,
                     typed_detail::token_at(text, argument.last - 1, span).end},
                    may_name_object(operand)
                        ? "'" + passed + "' is passed to " + takes + ", which sets it - write " + fix()
                        : "'" + passed + "' is not an object, which " + takes +
                              " sets - pass one, as 'out x'"});
            };
            const auto& callee = node.children.front();
            if (callee.kind == expression_kind::member && callee.children.size() == 2 &&
                text.tokens[callee.op].text == ".") {
                report(callee.children.front(), 0);
            }
            for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
                if (node.children[index].kind != expression_kind::argument) report(node.children[index], index);
            }
        });
    });
}

// Whether `found`, which a name in a function expression finds, is a member
// that needs the object of the member function that the expression is in.
auto names_outer_member(const scope_model::entry& found, const scope_model& scopes) -> bool {
    const auto* owner = scopes.enclosing_type(found.point());
    return owner != nullptr && scopes.declared_in(found, *owner) &&
        (found.kind == scope_model::entry_kind::function
             ? scopes.overload_has_this(found)
             : found.kind == scope_model::entry_kind::object && !found.is_static_or_alias);
}

// A name in a function expression, outside an unevaluated operand, that
// finds a member of the object around it, which is written `this.x` or
// `x$`, or a parameter or local of a function outside it, other than one under
// initialization there, which the function expression cannot name without
// capturing it: `y` in `:() = y + 1`, or the function `f` that such a local
// holds in a UFCS call `x.f()` on an object that visibly has no member `f`.
auto check_uncaptured_names(const ir_program& program, const scope_model& scopes,
                            const name_table& names, std::vector<diagnostic>& diagnostics)
    -> void {
    auto checked = std::set<const function_body*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (!is_function_expression_name(declaration.name)) return;
        auto reported = std::set<const scope_model::entry*>{};
        visit_declaration_texts(declaration, scopes,
            [&](const parsed_expression& text, source_span span, scope_point) {
                for_each_mention(text.tree(), scopes, [&](const mention& value) {
                    if (value.compile_time) return;
                    const auto at = mention_span(text, value, span).begin;
                    // The keyword `that`, which the name table does not
                    // bind, names the parameter.
                    const auto* bound = names.at(at);
                    const auto* found = value.name() == "that" && !value.function_name
                        ? scopes.lookup("that", scopes.at(at))
                        : bound == nullptr || bound->name != value.name() ||
                                bound->use != (value.function_name ? name_use::ufcs
                                                                   : name_use::name) ||
                                (value.function_name && bound->target != nullptr &&
                                 visibly_not_callable(*bound->target))
                        ? nullptr : bound->found;
                    // check_object_names_in reports one in a data member's initializer.
                    if (found != nullptr && !value.function_name &&
                        !scopes.in_function_expression_outside_function(scopes.at(at)) &&
                        names_outer_member(*found, scopes)) {
                        const auto function = found->kind == scope_model::entry_kind::function;
                        diagnostics.push_back({"unqualified-member", diagnostic_severity::error,
                            mention_span(text, value, span),
                            "'" + value.name() + "' is a member of the object that this function "
                            "expression is in - write 'this." + value.name() + (function
                                ? "'" : "' for the object's own, or '" + value.name() +
                                      "$' for a copy")});
                        return;
                    }
                    if (found == nullptr || scopes.under_initialization(*found, scopes.at(at)) ||
                        !scopes.outside_function_expression(*found, scopes.at(at)) ||
                        !reported.insert(found).second) {
                        return;
                    }
                    // The lambda's signature cannot read a capture either.
                    const auto in_signature = &text == &declaration.requires_clause ||
                        std::ranges::any_of(declaration.parameters, [&](const parameter& value) {
                            return &text == &value.default_value;
                        }) ||
                        std::ranges::any_of(declaration.template_parameters,
                            [&](const template_parameter& value) {
                                return &text == &value.default_value;
                            });
                    if (in_signature) {
                        diagnostics.push_back({uncaptured_name_code, diagnostic_severity::error,
                            mention_span(text, value, span),
                            "'" + value.name() + "' is declared outside this function "
                            "expression, whose parameters and 'requires' clause cannot name it "
                            "or a capture of it"});
                        return;
                    }
                    diagnostics.push_back({uncaptured_name_code, diagnostic_severity::error,
                        mention_span(text, value, span),
                        "'" + value.name() + "' is declared outside this function expression, "
                        "which does not capture it" + (value.function_name
                            ? ", so this UFCS call cannot call it - call a capture of it, '" +
                                value.name() + "$(...)'"
                            : value.name() == "that" ? " - capture its members, as 'that.m$'"
                            : " - capture it as '" + value.name() + "$'")});
                });
            }, checked);
    });
}

// A capture `x$` is a data member of its function expression, not a
// constant, so in the function expression's body a template argument, of a
// type or in an expression, and the value of a `==` local cannot read it,
// other than in the operand of `sizeof`, `alignof` or `decltype`.
auto check_constant_captures(const ir_program& program, std::vector<diagnostic>& diagnostics)
    -> void {
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (!is_function_expression_name(declaration.name)) return;
        const auto* lambda = find_function_expression(program.function_expressions,
                                                       declaration.name);
        if (lambda == nullptr || lambda->captures.empty()) return;
        const auto capture_named = [&](std::string_view name) {
            const auto found = std::ranges::find(lambda->captures, name,
                                                 &function_expression::capture::name);
            return found != lambda->captures.end() ? &*found : nullptr;
        };
        auto reported = std::set<std::pair<std::uint32_t, std::uint32_t>>{};
        const auto report = [&](const function_expression::capture& capture, source_span span) {
            if (!reported.emplace(span.begin.line, span.begin.column).second) return;
            diagnostics.push_back({"capture-in-constant-expression", diagnostic_severity::error,
                span, "'" + capture.expression.source() + "$' is a copy that the function "
                "expression holds, not a constant, so a template argument or a '==' value "
                "cannot read it - name a '==' constant without '$'"});
        };
        // The captures `node` of `text` reads where a constant is needed: with
        // `constant`, or in a template argument list.
        const auto walk = [&](const auto& self, const parsed_expression& text, const expression& node,
                              bool constant, source_span fallback) -> void {
            const auto& tokens = text.tree().tokens;
            if (node.kind == expression_kind::call && !node.children.empty() &&
                node.children.front().last == node.children.front().first + 1) {
                const auto& callee = tokens[node.children.front().first].text;
                if (callee == "sizeof" || callee == "alignof" || callee == "decltype") return;
            }
            if (node.kind == expression_kind::name) {
                if (const auto* capture = constant && node.last == node.first + 1
                        ? capture_named(tokens[node.first].text) : nullptr) {
                    const auto* written = text.tree().rewritten_at(node.first);
                    report(*capture, written != nullptr ? written->span
                                                        : token_span(text, node.first, fallback));
                }
                constant = true;
            }
            for (const auto& child : node.children) self(self, text, child, constant, fallback);
        };
        const auto check_text = [&](const parsed_expression& text, bool constant, source_span span) {
            walk(walk, text, text.tree().root, constant, span);
        };
        // A template argument of `type`, or within one, `argument`.
        const auto check_type = [&](const auto& self, const type_id& type, bool argument) -> void {
            if (type.kind == type_kind::decltype_of) return;
            if (type.kind == type_kind::expression) {
                check_text(parsed_expression{type.text, type.grammar}, true, type.span);
                return;
            }
            if (argument && type.kind == type_kind::name && type.components.size() == 1 &&
                !type.components.front().has_arguments) {
                if (const auto* capture = capture_named(type.text)) report(*capture, type.span);
            }
            for (const auto& component : type.components) {
                for (const auto& inner : component.arguments) self(self, inner, true);
            }
            for (const auto& child : type.children) self(self, child, argument);
        };
        if (!declaration.function_statements) {
            if (!declaration.body.empty()) {
                check_text(expression_body_text(declaration.body), false, declaration.span);
            }
            return;
        }
        ir_detail::visit_statements(declaration.function_statements->statements,
            [&](const statement& value) {
                std::visit([&](const auto& form) {
                    using form_type = std::remove_cvref_t<decltype(form)>;
                    if constexpr (std::is_same_v<form_type, statement::declaration_form>) {
                        if (!form.declaration) {
                            check_text(form.text, false, value.span);
                            return;
                        }
                        const auto& data = *form.declaration;
                        check_type(check_type, data.type, false);
                        check_text(data.initializer,
                                   data.kind == declaration_kind::object && data.is_alias, value.span);
                    }
                    else if constexpr (std::is_same_v<form_type, statement::expression_form>) {
                        check_text(form.text, false, value.span);
                    }
                    else if constexpr (std::is_same_v<form_type, statement::if_form>) {
                        check_text(form.condition, false, value.span);
                    }
                    else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
                        check_text(form.condition, false, value.span);
                        check_text(form.next, false, value.span);
                    }
                }, value.form);
            });
    });
}

// Rejects a capture that names a parameter or local of its own function
// expression, or of a function outside an enclosing function expression,
// neither of which is in scope where the capture is evaluated, and a capture
// of a member function, `x.f$()`, or of a type, namespace or concept declared
// here, none of which is a value.
auto check_capture_scopes(const ir_program& program, const scope_model& scopes,
                          const known_types& types, std::vector<diagnostic>& diagnostics)
    -> void {
    const auto key = [](source_position at) { return std::pair{at.line, at.column}; };
    // A function expression written in another's capture, `(:() = x$;)$`, is
    // evaluated where that capture is.
    auto captured_in = std::unordered_map<std::string_view, const ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (!is_function_expression_name(declaration.name)) return;
        const auto* expression = find_function_expression(program.function_expressions,
                                                          declaration.name);
        if (expression == nullptr) return;
        for (const auto& capture : expression->captures) {
            for (const auto& token : capture.expression.tree().tokens) {
                if (is_function_expression_name(token.text)) captured_in[token.text] = &declaration;
            }
        }
    });
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        const auto inside = scopes.inside(declaration.symbol);
        for (const auto& contract : declaration.contracts) {
            for (const auto& capture : contract.captures) {
                check_capture_value(capture.expression, inside, declaration.span, scopes, types,
                                    diagnostics);
            }
        }
        if (!is_function_expression_name(declaration.name)) return;
        // A postcondition capture taken on entry to each call is evaluated in
        // the function expression, where a local outside it is not in scope.
        for (const auto& contract : declaration.contracts) {
            for (const auto& capture : contract.captures) {
                auto reported = false;
                for_each_mention(capture.expression.tree(), scopes, [&](const mention& value) {
                    if (reported || value.function_name || value.compile_time ||
                        std::ranges::any_of(declaration.named_returns,
                            [&](const initialized_parameter& named_return) {
                                return named_return.value.name == value.name();
                            })) {
                        return;
                    }
                    const auto* named = scopes.lookup(value.name(), inside);
                    if (named == nullptr || !scopes.outside_function_expression(*named, inside)) {
                        return;
                    }
                    reported = true;
                    diagnostics.push_back({invalid_capture_code, diagnostic_severity::error,
                        mention_span(capture.expression, value, declaration.span),
                        "'" + value.name() + "' is declared outside this function expression, "
                        "but this postcondition capture names its parameter or return value, "
                        "so it is taken on entry to each call, where '" + value.name() +
                        "' is not in scope - capture '" + value.name() + "' on its own, as '" +
                        value.name() + "$'"});
                });
            }
        }
        const auto* expression = find_function_expression(program.function_expressions,
                                                          declaration.name);
        if (expression == nullptr || expression->captures.empty()) return;
        const auto* written_in = &declaration;
        for (auto found = captured_in.find(declaration.name); found != captured_in.end();
             found = captured_in.find(written_in->name)) {
            written_in = found->second;
        }
        const auto outside = scopes.outside(written_in->symbol);
        // A capture names `this` where the function expression is in a
        // function with `this`, or in a non-static data member's initializer.
        const auto takes_this = [&] {
            if (!scopes.in_function_expression_outside_function(inside)) {
                return scopes.has_this(outside);
            }
            const auto* member = scopes.member_declaring(declaration.span.begin);
            return member != nullptr && !member->is_static_or_alias && !member->is_constant;
        }();
        // The names of each capture that a binding in the body's text hides
        // where the capture's name `_N` is mentioned (`text_binding`): a
        // for-comprehension's, an inspect alternative's or a pattern test's.
        // The texts visited may be temporaries, so the names are copied.
        auto hidden = std::unordered_map<std::string, std::vector<std::string>>{};
        auto checked = std::set<const function_body*>{};
        visit_declaration_texts(declaration, scopes,
            [&](const parsed_expression& text, source_span, scope_point) {
                for_each_mention(text.tree(), scopes, [&](const mention& value) {
                    const auto capture = std::ranges::find(expression->captures, value.name(),
                        &function_expression::capture::name);
                    if (capture == expression->captures.end()) return;
                    for_each_mention(capture->expression.tree(), scopes, [&](const mention& name) {
                        if (text_binding(*value.text, value.token, name.name(), scopes) != nullptr) {
                            hidden[value.name()].push_back(name.name());
                        }
                    });
                });
            }, checked);
        for (const auto& capture : expression->captures) {
            if (check_capture_value(capture.expression, outside, declaration.span, scopes, types,
                                    diagnostics)) {
                continue;
            }
            auto reported = false;
            if (const auto found = hidden.find(capture.name); found != hidden.end()) {
                for_each_mention(capture.expression.tree(), scopes, [&](const mention& value) {
                    if (reported || value.function_name ||
                        std::ranges::find(found->second, value.name()) == found->second.end() ||
                        scopes.lookup(value.name(), outside) != nullptr) {
                        return;
                    }
                    reported = true;
                    diagnostics.push_back({capture_own_name_code, diagnostic_severity::error,
                        mention_span(capture.expression, value, declaration.span),
                        "'" + value.name() + "' is bound in this function expression, but a "
                        "'$' capture is evaluated where the function expression is written - "
                        "use '" + value.name() + "' without '$'"});
                });
            }
            for_each_mention(capture.expression.tree(), scopes, [&](const mention& value) {
                if (reported || value.function_name) return;
                const auto span = mention_span(capture.expression, value, declaration.span);
                if (value.name() == "this" && !takes_this) {
                    reported = true;
                    diagnostics.push_back({this_outside_member_code, diagnostic_severity::error,
                        span, scopes.in_function_expression_outside_function(inside)
                            ? "'this' is not available in a function expression outside a "
                              "member function"
                            : "'this' is only available in a member function, whose first "
                              "parameter is 'this', and its function expressions"});
                    return;
                }
                // Where the capture is evaluated, in another function expression,
                // a local of a function outside that one is not in scope; `this`
                // is, as that function expression captures it.
                if (const auto* named = scopes.lookup(value.name(), outside)) {
                    if (value.compile_time || value.name() == "this" ||
                        !scopes.outside_function_expression(*named, outside)) {
                        return;
                    }
                    reported = true;
                    const auto pack = named->declared_parameter != nullptr &&
                        named->declared_parameter->is_variadic;
                    // `that` cannot be declared again, so the captured
                    // expression is.
                    const auto& written = capture.expression.source();
                    const auto suggestion = pack
                        ? value.name() + "_tuple := std::tuple(" + value.name() + "$...);"
                        : value.name() != "that" ? value.name() + " := " + value.name() + "$;"
                        : "value := " + written + "$;";
                    diagnostics.push_back({invalid_capture_code, diagnostic_severity::error, span,
                        "'" + value.name() + "' is declared in a function outside the function "
                        "expression where this '$' capture is evaluated - capture " +
                        (value.name() == "that" ? "the value" : "it") + " there first, as '" +
                        suggestion + "'"});
                    return;
                }
                const auto* entry = scopes.lookup(value.name(),
                    capture.expression.position_of(0) ? scopes.at(span.begin)
                                                      : scopes.inside(declaration.symbol));
                if (entry == nullptr || key(entry->span.begin) < key(declaration.span.begin) ||
                    key(declaration.span.end) < key(entry->span.end)) {
                    return;
                }
                reported = true;
                diagnostics.push_back({capture_own_name_code, diagnostic_severity::error, span,
                    "'" + value.name() + "' is declared in this function expression, but a "
                    "'$' capture is evaluated where the function expression is written - "
                    "use '" + value.name() + "' without '$'"});
            });
        }
    });
}

// Rejects an object, parameter or statement parameter whose deduced type,
// `_` or `const _`, would be deduced from a list.
auto check_deduced_lists(const ir_program& program, std::vector<diagnostic>& diagnostics)
    -> void {
    const auto deduced = [](const type_id& type) {
        const auto* core = &type;
        while (core->kind == type_kind::constant && !core->children.empty()) {
            core = &core->children.front();
        }
        return core->is_wildcard();
    };
    const auto check = [&](const type_id& type, const parsed_expression& value,
                           std::string_view name, source_span span, bool alias = false) {
        if (!deduced(type) || value.empty() || !is_returned_list(value)) return;
        const auto named = name.empty() ? std::string{"_"} : std::string{name};
        diagnostics.push_back({deduced_list_code, diagnostic_severity::error,
            token_span(value, 0, span),
            "a list '(...)' has no type to deduce the type of '" + named + "' from - declare "
            "its type, as '" + named + ": T " + (alias ? "==" : "=") + " (...)'"});
    };
    ir_detail::visit_declarations(program.declarations,
        [&](const ir_declaration& declaration) {
            if (declaration.is_generated) return;
            if (declaration.kind == declaration_kind::object) {
                if (declaration.alias.empty()) {
                    check(declaration.type, declaration.body, declaration.name,
                          declaration.span);
                }
                else if (deduced(declaration.type)) {
                    check(declaration.type, declaration.alias,
                          declaration.name, declaration.span, true);
                }
            }
            for (const auto& parameter : declaration.parameters) {
                check(parameter.type, parameter.default_value, parameter.name,
                      parameter.name_span);
            }
        },
        [&](const statement& value) {
            if (const auto* form = std::get_if<statement::declaration_form>(&value.form);
                form != nullptr && form->declaration &&
                form->declaration->kind == declaration_kind::object) {
                const auto& data = *form->declaration;
                check(data.type, data.initializer, data.name, value.span, data.is_alias);
            }
            if (const auto* block = std::get_if<statement::block_form>(&value.form)) {
                for (const auto& parameter : block->parameters) {
                    check(parameter.value.type, parameter.initializer, parameter.value.name,
                          parameter.value.name_span);
                }
            }
        });
}

// Rejects a local without an initializer whose type is visibly a reference,
// which must be bound where it is declared, or that is `static`, which is
// initialized once, where its declaration first runs, and an `out` parameter
// whose type is visibly a reference, which its function cannot bind.
auto check_deferred_references(const ir_program& program, const scope_model& scopes,
                               std::vector<diagnostic>& diagnostics) -> void {
    ir_detail::visit_declarations(program.declarations,
        [&](const ir_declaration& declaration) {
            if (declaration.kind != declaration_kind::function) return;
            for (const auto& parameter : declaration.parameters) {
                if (parameter.passing == passing_style::out &&
                    is_reference_type(parameter.type, scopes,
                                      scopes.inside(declaration.symbol))) {
                    diagnostics.push_back({uninitialized_reference_code,
                        diagnostic_severity::error, parameter.type.span,
                        "'out' parameter '" + parameter.name + "' has a reference type, which "
                        "its function cannot bind"});
                }
            }
        },
        [&](const statement& value) {
            const auto* form = std::get_if<statement::declaration_form>(&value.form);
            if (form == nullptr || !form->declaration) return;
            const auto& data = *form->declaration;
            if (data.kind == declaration_kind::object && !data.is_alias &&
                data.initializer.empty() &&
                is_reference_type(data.type, scopes, scopes.at(value))) {
                diagnostics.push_back({uninitialized_reference_code, diagnostic_severity::error,
                    value.span, "'" + data.name + "' has a reference type, so it must be "
                    "initialized where it is declared"});
            }
            else if (data.kind == declaration_kind::object && !data.is_alias &&
                     data.initializer.empty() && data.is_static) {
                diagnostics.push_back({"uninitialized-static", diagnostic_severity::error,
                    value.span, "static local '" + data.name + "' must have an initializer, "
                    "since it is initialized once, the first time its declaration runs"});
            }
        });
}

namespace {

// Checks the names of `tokens` and of each interpolation's expression in them.
auto check_object_names_in(const scope_model& scopes, const token_list& tokens,
                           std::vector<diagnostic>& diagnostics) -> void {
    // Whether the `this` at `index` declares a parameter, as `f: (inout this)`
    // or `f: <T> (this)`, which the parser places.
    const auto declares_parameter = [&](std::size_t index) {
        auto open = index;
        while (open > 0 && tokens[open - 1].kind == token_kind::identifier &&
               !tokens[open - 1].escaped_identifier) {
            --open;
        }
        return open >= 2 && tokens[open - 1].text == "(" &&
            (tokens[open - 2].text == ":" || tokens[open - 2].text == ">");
    };
    for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
        const auto& value = tokens[index];
        if (value.kind == token_kind::string_literal) {
            for (const auto& part : parser_detail::interpolation_tokens(value)) {
                check_object_names_in(scopes, part, diagnostics);
            }
            continue;
        }
        // `N.x` names a member of the namespace `N`, or of `std`, which is `N::x`.
        if (value.kind == token_kind::identifier && !value.escaped_identifier &&
            index + 1 < tokens.size() && tokens[index + 1].text == "." &&
            (index == 0 || (tokens[index - 1].text != "." && tokens[index - 1].text != ".."))) {
            const auto* found = scopes.lookup(value.text, scopes.at(value.span.begin));
            const auto* resolved = found != nullptr ? scopes.resolve(*found) : nullptr;
            using kind = scope_model::entry_kind;
            if (found == nullptr ? value.text == "std"
                                 : found->kind == kind::namespace_node ||
                                       (resolved != nullptr && resolved->kind == kind::namespace_node)) {
                const auto member = index + 2 < tokens.size() &&
                        tokens[index + 2].kind == token_kind::identifier
                    ? tokens[index + 2].text : std::string{};
                diagnostics.push_back({"namespace-member-access", diagnostic_severity::error,
                                       value.span,
                                       "'" + value.text + "' is a namespace - write '" +
                                           value.text + "::" + member + "' to name its member"});
                continue;
            }
        }
        // `s::m` qualifies a name by an object, whose member is `s.m`; in
        // `X<T>::s::m` it is a member of `X<T>`.
        if (const auto scope = value.text.find("::");
            value.kind == token_kind::identifier && scope != 0 && scope != std::string::npos) {
            if (index > 0 && tokens[index - 1].text.ends_with("::")) continue;
            // As in Cpp1, a namespace of that name, `std` included, is found
            // past the object.
            const auto first = std::string_view{value.text}.substr(0, scope);
            const auto point = scopes.at(value.span.begin);
            const auto* found = scopes.lookup(first, point);
            using kind = scope_model::entry_kind;
            if (found != nullptr && first != "std" &&
                scopes.lookup_namespace(first, point) == nullptr &&
                (found->kind == kind::object || found->kind == kind::parameter ||
                 found->kind == kind::statement_parameter)) {
                diagnostics.push_back({"object-scope-member", diagnostic_severity::error,
                                       value.span,
                                       "use '" + std::string{first} +
                                           ".' to refer to an object member"});
            }
            continue;
        }
        // A function expression in a data member's initializer, where the
        // object is constructed, can capture a member, `n$` or `this.n$`,
        // but has no `this` to read one through.
        const auto in_member_initializer = [&](scope_point point) {
            if (!scopes.in_function_expression_outside_function(point)) return false;
            const auto* member = scopes.member_declaring(value.span.begin);
            return member != nullptr && !member->is_static_or_alias && !member->is_constant;
        };
        if (value.kind == token_kind::identifier && !value.escaped_identifier &&
            (index == 0 || (tokens[index - 1].text != "." && tokens[index - 1].text != "..")) &&
            (index + 1 >= tokens.size() || tokens[index + 1].text != "$")) {
            const auto point = scopes.at(value.span.begin);
            const auto* found = in_member_initializer(point) ? scopes.lookup(value.text, point)
                                                             : nullptr;
            const auto* owner = found != nullptr && !found->is_static_or_alias &&
                    found->kind == scope_model::entry_kind::object
                ? scopes.enclosing_type(found->point()) : nullptr;
            if (owner != nullptr && scopes.declared_in(*found, *owner)) {
                diagnostics.push_back({"member-without-this", diagnostic_severity::error,
                    value.span, "'" + value.text + "' is a data member, which a function "
                    "expression outside a member function cannot read - capture it as '" +
                    value.text + "$'"});
            }
            continue;
        }
        // `this: Base` declares a base, which the parser places.
        if (value.text != "this" || declares_parameter(index) ||
            (index + 1 < tokens.size() && tokens[index + 1].text == ":") ||
            (value.kind != token_kind::keyword && !value.escaped_identifier)) {
            continue;
        }
        const auto point = scopes.at(value.span.begin);
        if (scopes.in_function_expression_outside_function(point)) {
            auto message = std::string{
                "'this' is not available in a function expression outside a member function"};
            if (in_member_initializer(point)) {
                const auto member = index + 2 < tokens.size() && tokens[index + 1].text == "." &&
                        tokens[index + 2].kind == token_kind::identifier
                    ? tokens[index + 2].text : std::string{"m"};
                message += " - capture a member as 'this." + member + "$'";
            }
            diagnostics.push_back({this_outside_member_code, diagnostic_severity::error, value.span,
                                   std::move(message)});
            continue;
        }
        if (scopes.has_this(point)) continue;
        diagnostics.push_back({this_outside_member_code, diagnostic_severity::error, value.span,
                               "'this' is only available in a member function, whose first "
                               "parameter is 'this', and its function expressions"});
    }
}

}  // namespace

}  // namespace cppfrontier::safety_detail

namespace cppfrontier {

using namespace safety_detail;

auto check_object_names(const check_input& input, std::vector<diagnostic>& diagnostics) -> void {
    check_object_names_in(input.scopes, input.tokens, diagnostics);
}

}  // namespace cppfrontier
