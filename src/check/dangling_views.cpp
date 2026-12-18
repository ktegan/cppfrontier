// `check_dangling_views`: `dangling-view`, a temporary that a view, pointer
// or reference stored past its full-expression refers into, with the
// functions and types Clang gives each instantiation.

#include "typed_detail.hpp"

#include <limits>
#include <map>

namespace cppfrontier {
namespace {

using typed_detail::token_at;

// An argument of a function whose result is being summarized (`lent`):
// the argument of a parameter, by index, or the object (`object_argument`),
// and whether the result refers into what the argument's object lives in or
// into what its value refers into (`to`).
struct root final {
    std::size_t argument = 0;
    bool to = false;
};

// A temporary object: the expression that makes it, and its type; or, in a
// summarized function, an argument (`argument`).
struct temporary final {
    const expression_text* text = nullptr;
    const expression* node = nullptr;
    type_ref type{};
    std::optional<root> argument;
};
using temporaries = std::vector<temporary>;

constexpr auto object_argument = std::numeric_limits<std::size_t>::max();

// What a value refers into: `in`, the temporaries that an object (a
// glvalue) may live in or that a prvalue is, and `to`, the temporaries that
// its value, a view or pointer, may refer into.
struct referents final {
    temporaries in;
    temporaries to;
};

auto append(temporaries& to, const temporaries& from) -> void { to.insert(to.end(), from.begin(), from.end()); }

// The arguments that a Cpp2 function's result may refer into: what a
// reference result lives in (`in`) and what the result's value refers into
// (`to`).
struct borrows final {
    std::vector<root> in;
    std::vector<root> to;
};

// The standard containers' functions that store an argument as an element
// (or a key or mapped value).
constexpr auto storing_members = std::array<std::string_view, 11>{
    "push_back", "push_front", "push", "insert", "emplace", "emplace_back", "emplace_front",
    "emplace_hint", "try_emplace", "insert_or_assign", "operator[]"};

// The types and functions a program declares, by node.
struct declared final {
    std::set<cpp2_ref> types;
    std::map<cpp2_ref, const ir_declaration*> functions;

    explicit declared(const ir_program& program) {
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
            const auto node = declaration_node(value);
            if (!node) return;
            if (value.kind == declaration_kind::type) types.insert(*node);
            if (value.kind == declaration_kind::function) functions.emplace(*node, &value);
        });
    }
};

class dangling_checker final {
public:
    explicit dangling_checker(const check_input& input)
        : input_{input}, texts_{input}, known_{&texts_.known()}, declared_{&declared_of(input.program)} {}

    auto check() -> std::vector<diagnostic> {
        return texts_.each_declaration(input_.program, [&](const ir_declaration& declaration, bool body,
                                                           std::vector<diagnostic>& found) {
            diagnostics_ = &found;
            reported_.clear();
            check_declaration(declaration, body);
            typed_detail::declaration_texts(input_, declaration, body,
                [&](const parsed_expression& text, source_span span, scope_point) {
                    fallback_ = span;
                    typed_detail::visit_nodes(text.tree(), text.tree().root,
                        [&](const expression_text& tree, const expression& node) { check_insertion(tree, node); });
                });
        });
    }

private:
    const check_input& input_;
    typed_detail::typed_texts texts_;
    std::vector<diagnostic>* diagnostics_ = nullptr;
    std::set<const expression*> reported_;
    source_span fallback_{};
    // The declarations of each program read, this file's and those of the
    // unit's other files whose functions are summarized.
    mutable std::map<const ir_program*, declared> programs_;
    // The facts and declarations of the file whose code is read: this one,
    // or the summarized callee's.
    mutable const facts* known_;
    mutable const declared* declared_;

    // A function whose result is being summarized: its declaration, the
    // callee it is called as, and the locals it has followed.
    struct summarized final {
        const ir_declaration* function = nullptr;
        const callee_info* callee = nullptr;
        std::set<cpp2_ref> followed;
    };
    mutable summarized* summarizing_ = nullptr;
    mutable std::optional<context_id> context_;
    mutable std::map<std::pair<const ir_declaration*, context_id>, borrows> lent_;

    [[nodiscard]] auto declared_of(const ir_program& program) const -> const declared& {
        return programs_.try_emplace(&program, program).first->second;
    }

    // The context the facts are read in: the summarized callee's, or the code's.
    [[nodiscard]] auto context() const -> context_id { return context_ ? *context_ : texts_.context(); }

    // Whether `declaration` is a type declared in Cpp2 in a file of the unit.
    [[nodiscard]] auto cpp2_type(decl_ref declaration) const -> bool {
        const auto found = unit_declaration_of(input_, declaration);
        return found && declared_of(found->program).types.contains(found->node);
    }

    [[nodiscard]] auto known() const -> const facts& { return *known_; }

    // The node whose facts describe `node`: a call's, an operator's at its
    // token, or the expression's.
    [[nodiscard]] static auto primary(const expression_text& text, const expression& node) -> std::optional<cpp2_ref> {
        if ((node.kind == expression_kind::binary || node.kind == expression_kind::assignment) &&
            node.children.size() == 2) {
            const auto at = node.children[0].last;
            return expression_node(text, at, at + 1, node_kind::operator_);
        }
        if ((node.kind == expression_kind::postfix || node.kind == expression_kind::prefix) &&
            node.children.size() == 1) {
            return expression_node(text, node.op, node.op + 1, node_kind::operator_);
        }
        return expression_node(text, node);
    }

    // The nodes that may hold `written`'s facts, the primary first, then
    // those of the parentheses around it, inside out.
    [[nodiscard]] static auto candidates(const expression_text& text, const expression& written)
        -> std::vector<cpp2_ref> {
        auto levels = std::vector<const expression*>{&written};
        while (levels.back()->kind == expression_kind::group && levels.back()->children.size() == 1 &&
               !is_list_group(text.tokens, *levels.back())) {
            levels.push_back(&levels.back()->children.front());
        }
        auto result = std::vector<cpp2_ref>{};
        for (auto level = levels.rbegin(); level != levels.rend(); ++level) {
            const auto& node = **level;
            if (const auto found = primary(text, node)) result.push_back(*found);
            for (const auto kind : {node_kind_of(node), node_kind::expression, node_kind::call}) {
                if (const auto found = expression_node(text, node.first, node.last, kind)) result.push_back(*found);
            }
        }
        return result;
    }

    [[nodiscard]] auto type_of(const expression_text& text, const expression& node) const -> std::optional<type_ref> {
        for (const auto& found : candidates(text, node)) {
            if (const auto type = known().type_of(found, context())) {
                if (known().type(*type).dependent) return std::nullopt;
                return type;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] auto category_of(const expression_text& text, const expression& node) const
        -> std::optional<value_category> {
        for (const auto& found : candidates(text, node)) {
            if (const auto category = known().category(found, context())) return category;
        }
        return std::nullopt;
    }

    [[nodiscard]] auto callee_of(const expression_text& text, const expression& node) const
        -> std::optional<callee_info> {
        const auto found = primary(text, node);
        return found ? known().callee(*found, context()) : std::nullopt;
    }

    [[nodiscard]] auto info(type_ref type) const -> const type_info& { return known().type(type); }

    // The declaration a callee or type names, without template arguments.
    [[nodiscard]] auto name_of(decl_ref declaration) const -> std::string {
        auto name = known().decl(declaration).qualified_name;
        if (const auto open = name.find('<'); open != std::string::npos) {
            const auto close = name.rfind('>');
            name.erase(open, close == std::string::npos ? std::string::npos : close - open + 1);
        }
        return name;
    }

    // Whether the qualified name `qualified` names `name`, possibly with
    // template arguments, as `ns::first<int>` names `first`.
    [[nodiscard]] static auto names(std::string_view qualified, std::string_view name) -> bool {
        const auto ends = [&](std::string_view value) {
            return value.ends_with(name) &&
                (value.size() == name.size() || value.substr(0, value.size() - name.size()).ends_with("::"));
        };
        if (ends(qualified)) return true;
        auto depth = 0;
        for (auto at = qualified.size(); qualified.ends_with('>') && at-- > 0;) {
            if (qualified[at] == '>') ++depth;
            else if (qualified[at] == '<' && --depth == 0) return ends(qualified.substr(0, at));
        }
        return false;
    }

    // Whether `name` is declared in the standard library or in the Cpp2 runtime.
    [[nodiscard]] static auto library(std::string_view name) -> bool {
        return name.starts_with("std::") || name.starts_with("__gnu_cxx::") || name.starts_with("cpp2::");
    }

    // Whether the class `type` names has the name `last`, as `std::any`.
    [[nodiscard]] auto named(type_ref type, std::string_view last) const -> bool {
        const auto& declaration = info(type).declaration;
        if (!declaration) return false;
        const auto name = name_of(*declaration);
        return name.starts_with("std::") && name.ends_with("::" + std::string{last});
    }

    // Whether `node` is a construction `T(args)` or `:T = ...` of a class.
    [[nodiscard]] auto constructs(const expression_text& text, const expression& node,
                                  const std::optional<callee_info>& callee) const -> bool {
        if (node.kind == expression_kind::typed_value) return true;
        if (node.kind != expression_kind::call || text.tokens[node.op].text != "(" || node.children.empty()) return false;
        if (callee) return callee->constructor;
        const auto made = type_of(text, node);
        const auto named_type = type_of(text, node.children.front());
        return made && named_type && info(*made).declaration && info(*named_type).declaration == info(*made).declaration;
    }

    // The operands that a call's result refers into: those its callee marks
    // `[[clang::lifetimebound]]`, and, for a function of the standard library
    // or the Cpp2 runtime whose result is a reference or refers, its object,
    // or for a free function the arguments it binds by reference or that
    // refer, other than a range adaptor's that returns a view. Others may
    // share the pointee of a `std::shared_ptr` that is not `fresh`, so it is
    // not one.
    [[nodiscard]] auto borrowed(const expression_text& text, const expression& node, const callee_info& callee,
                                bool reference) const -> std::vector<const expression*> {
        const auto [object, arguments] = operands(text, node, callee);
        const auto name = name_of(callee.function);
        const auto result = type_of(text, node);
        const auto viewing = reference || (result && info(*result).refers);
        const auto known_set = library(name) && viewing;
        // A member function's result refers into its object, not into its
        // arguments, as `m.find(k)`; a range adaptor's view owns a temporary range.
        const auto known_arguments = known_set && !callee.object && (reference || !name.starts_with("std::ranges::"));
        auto found = std::vector<const expression*>{};
        if (object != nullptr && (callee.object_lifetimebound ||
                                  (known_set && (name.find("shared_ptr") == std::string::npos || fresh(text, *object))))) {
            found.push_back(object);
        }
        for (std::size_t index = 0; index < arguments.size(); ++index) {
            const auto bound = index < callee.lifetimebound.size() && callee.lifetimebound[index];
            const auto by_reference = index < callee.parameters.size() &&
                (callee.parameters[index] != passing::copy ||
                 (index < callee.parameter_types.size() && info(callee.parameter_types[index]).refers));
            if (bound || (known_arguments && by_reference)) found.push_back(arguments[index]);
        }
        return found;
    }

    // The Cpp2 declaration of `callee`, with the facts and declarations of
    // the file that declares it: the file whose code is read, or another
    // file of the unit, as a header.
    struct callee_declaration final {
        const ir_declaration* function = nullptr;
        const facts* known = nullptr;
        const declared* declarations = nullptr;
    };
    [[nodiscard]] auto declaration_of(const callee_info& callee) const -> std::optional<callee_declaration> {
        if (callee.cpp2_declaration) {
            const auto found = declared_->functions.find(*callee.cpp2_declaration);
            if (found == declared_->functions.end()) return std::nullopt;
            return callee_declaration{found->second, known_, declared_};
        }
        if (input_.unit == nullptr) return std::nullopt;
        const auto declared = unit_declaration_of(input_, callee.function);
        if (!declared) return std::nullopt;
        const auto& declarations = declared_of(declared->program);
        const auto found = declarations.functions.find(declared->node);
        if (found == declarations.functions.end()) return std::nullopt;
        return callee_declaration{found->second, &declared->types, &declarations};
    }

    // What the result of `callee`, a function declared in Cpp2 in the unit
    // whose call has the type `result`, may refer into: what its returned
    // values refer into among its object and the arguments of its
    // parameters, in the callee's context; nothing for another function, and
    // while the callee is being summarized or the call's type is not known.
    [[nodiscard]] auto lent(const callee_info& callee, std::optional<type_ref> result) const -> borrows {
        if (!result) return {};
        const auto declaration = declaration_of(callee);
        if (!declaration) return {};
        const auto key = std::pair{declaration->function, callee.context};
        if (const auto found = lent_.find(key); found != lent_.end()) return found->second;
        lent_.emplace(key, borrows{});
        const auto outer_known = std::exchange(known_, declaration->known);
        const auto outer_declared = std::exchange(declared_, declaration->declarations);
        auto found = summarize(*declaration->function, callee, result);
        known_ = outer_known;
        declared_ = outer_declared;
        lent_[key] = found;
        return found;
    }

    [[nodiscard]] auto summarize(const ir_declaration& function, const callee_info& callee,
                                 std::optional<type_ref> type) const -> borrows {
        auto result = borrows{};
        // The callee is the declaration's function, not a function expression
        // in it: their names, objects and parameters agree.
        const auto& parameters = function.parameters;
        const auto member = !parameters.empty() && is_this_parameter(parameters.front());
        const auto own = parameters.size() - (member ? 1 : 0);
        if (!names(known().decl(callee.function).qualified_name, function.name) ||
            member != callee.object.has_value() || own != callee.parameters.size() ||
            std::ranges::any_of(parameters, [](const parameter& value) { return value.is_variadic; })) {
            return result;
        }
        auto state = summarized{&function, &callee, {}};
        const auto outer = std::exchange(summarizing_, &state);
        const auto outer_context = std::exchange(context_, callee.context);
        const auto mark = [](const temporaries& found, std::vector<root>& roots) {
            for (const auto& value : found) {
                const auto same = [&](const root& other) {
                    return other.argument == value.argument->argument && other.to == value.argument->to;
                };
                if (value.argument && std::ranges::none_of(roots, same)) roots.push_back(*value.argument);
            }
        };
        const auto returned = [&](const parsed_expression& text) {
            const auto found = returned_referents(function, text, type);
            mark(found.in, result.in);
            mark(found.to, result.to);
        };
        if (!function.function_statements) {
            if (return_form_of(function) != return_form::implicit_void) returned(expression_body_text(function.body));
        }
        else {
            ir_detail::visit_statements(function.function_statements->statements, [&](const statement& value) {
                if (value.kind != statement_kind::return_statement) return;
                if (const auto* form = std::get_if<statement::expression_form>(&value.form)) returned(form->text);
            });
        }
        summarizing_ = outer;
        context_ = outer_context;
        return result;
    }

    // What the result of `function` refers into when it returns `text`: for
    // a reference result, what the object it names lives in, and what the
    // result's value refers into, as its declared result type, the call's
    // `type`, stores it.
    [[nodiscard]] auto returned_referents(const ir_declaration& function, const parsed_expression& text,
                                          std::optional<type_ref> type) const -> referents {
        const auto* value = typed_detail::whole(text.tree());
        if (value == nullptr) return {};
        const auto& tree = text.tree();
        const auto form = return_form_of(function);
        if (form == return_form::declared) {
            if (!type || !function.named_returns.empty()) return {};
            return {{}, stored(tree, *value, *type, std::nullopt)};
        }
        if (form == return_form::implicit_void) return {};
        auto found = refer(tree, *value);
        const auto returned = type_of(tree, *value);
        if (!returned || !info(*returned).refers) found.to.clear();
        // `-> _` returns a value; `-> forward _` and an expression body's
        // `decltype(auto)` the object a glvalue names.
        const auto category = category_of(tree, *value);
        if (form == return_form::deduced_value || !category || *category == value_category::prvalue) found.in.clear();
        return found;
    }

    // What `this`, written at `node`, refers into in a summarized function:
    // the object.
    [[nodiscard]] static auto object_referents(const expression_text& text, const expression& node) -> referents {
        return {{temporary{&text, &node, {}, root{object_argument, false}}},
                {temporary{&text, &node, {}, root{object_argument, true}}}};
    }

    // What the name `node` refers into in a summarized function: its object
    // for `this` or a data member; for a parameter, its argument, when the
    // parameter is a reference or of a referring type; and for a local, what
    // its initializer does as the local stores it.
    [[nodiscard]] auto named_referents(const expression_text& text, const expression& node) const -> referents {
        auto result = referents{};
        auto& state = *summarizing_;
        const auto argument = [&](std::size_t index, bool to) { return temporary{&text, &node, {}, root{index, to}}; };
        if (node.last == node.first + 1 && text.tokens[node.first].text == "this") return object_referents(text, node);
        const auto name = expression_node(text, node);
        const auto declaration = name ? known().declaration(*name, context()) : std::nullopt;
        if (!declaration) return result;
        const auto& found = known().decl(*declaration);
        const auto type = type_of(text, node);
        const auto refers = type && info(*type).refers;
        // A data member of the function's class.
        if (const auto parent = known().decl(state.callee->function).parent;
            state.callee->object && parent && found.field && found.parent == parent) {
            result.in.push_back(argument(object_argument, false));
            if (refers) result.to.push_back(argument(object_argument, true));
            return result;
        }
        if (!found.cpp2) return result;
        const auto& at = *found.cpp2;
        if (at.kind == node_kind::parameter) {
            auto index = std::size_t{0};
            for (const auto& value : state.function->parameters) {
                if (is_this_parameter(value)) continue;
                if (value.name_span.begin == at.span.begin) break;
                ++index;
            }
            if (index >= state.callee->parameters.size() || index >= state.callee->parameter_types.size()) return result;
            // A parameter that is a reference is its argument's object.
            const auto& declared = info(state.callee->parameter_types[index]);
            if (declared.reference) result.in.push_back(argument(index, false));
            if (refers) result.to.push_back(argument(index, true));
            return result;
        }
        if (at.kind == node_kind::local && refers && state.function->function_statements &&
            state.followed.insert(at).second) {
            ir_detail::visit_statements(state.function->function_statements->statements, [&](const statement& value) {
                if (value.kind != statement_kind::declaration_statement) return;
                const auto& declared = value.as<statement::declaration_form>().declaration;
                const auto local = lowering_detail::source_node(value.span, node_kind::local);
                if (!declared || declared->initializer.empty() || local != at) return;
                const auto stored_type = type_at(local);
                if (!stored_type) return;
                const auto* initializer = typed_detail::whole(declared->initializer.tree());
                if (initializer == nullptr) return;
                append(result.to, stored(declared->initializer.tree(), *initializer, *stored_type, callee_at(local)));
            });
        }
        return result;
    }

    // Whether `node` makes a `std::shared_ptr` that no other shares:
    // `std::make_shared`, `std::allocate_shared` or `shared.new`.
    [[nodiscard]] auto fresh(const expression_text& text, const expression& written) const -> bool {
        const auto& node = ungrouped(text.tokens, written);
        if (node.kind != expression_kind::call) return false;
        const auto callee = callee_of(text, node);
        if (!callee) return false;
        const auto name = name_of(callee->function);
        return name == "std::make_shared" || name == "std::allocate_shared" ||
            (name.starts_with("cpp2::") && name.ends_with("::cpp2_new"));
    }

    // A call's object, if its callee takes one, and the arguments of its
    // parameters in order: `x` of `x.f(a)` is the object of a member
    // function or the first argument of a free one, and so is the left
    // operand of an operator.
    [[nodiscard]] static auto operands(const expression_text& text, const expression& node, const callee_info& callee)
        -> std::pair<const expression*, std::vector<const expression*>> {
        auto arguments = std::vector<const expression*>{};
        const expression* object = nullptr;
        const auto add = [&](const expression& value) {
            if (callee.object && object == nullptr && arguments.empty()) object = &value;
            else arguments.push_back(&value);
        };
        switch (node.kind) {
        case expression_kind::call: {
            if (text.tokens[node.op].text != "(" || node.children.empty()) break;
            const auto& called = node.children.front();
            if (called.kind == expression_kind::member && called.children.size() == 2 &&
                text.tokens[called.op].text == "." && !callee.constructor) {
                add(called.children.front());
            }
            else if (callee.object) object = &called;  // `f()` of a function object or an implicit `this`
            for (std::size_t index = 1; index < node.children.size(); ++index) arguments.push_back(&node.children[index]);
            break;
        }
        case expression_kind::subscript:
        case expression_kind::binary:
        case expression_kind::assignment:
            for (const auto& child : node.children) add(child);
            break;
        case expression_kind::postfix:
        case expression_kind::prefix:
        case expression_kind::is_as:
            if (!node.children.empty()) add(node.children.front());
            break;
        default: break;
        }
        return {object, std::move(arguments)};
    }

    // The values that a construction `T(a, b)`, `:T = (a, b)` or `:T = a`
    // initializes its object from.
    [[nodiscard]] static auto constructed_from(const expression_text& text, const expression& node)
        -> std::vector<const expression*> {
        auto result = std::vector<const expression*>{};
        if (node.kind == expression_kind::typed_value) {
            if (node.children.size() == 2) result.push_back(&node.children.back());
            return result;
        }
        for (std::size_t index = 1; index < node.children.size(); ++index) result.push_back(&node.children[index]);
        if (result.size() == 1) {
            const auto& single = ungrouped(text.tokens, *result.front());
            if (single.kind == expression_kind::group && is_list_group(text.tokens, single)) result.front() = &single;
        }
        return result;
    }

    // `written` as a temporary, spanned without its parentheses.
    [[nodiscard]] auto self(const expression_text& text, const expression& written) const -> temporaries {
        const auto type = type_of(text, written);
        if (!type || info(*type).reference) return {};
        return {temporary{&text, &ungrouped(text.tokens, written), *type, std::nullopt}};
    }

    // What `node` of `text` refers into (`referents`).
    [[nodiscard]] auto refer(const expression_text& text, const expression& written) const -> referents {
        const auto& node = ungrouped(text.tokens, written);
        auto result = referents{};
        const auto category = category_of(text, written);
        if (category == value_category::prvalue) result.in = self(text, written);
        if (node.kind == expression_kind::group) return result;
        if (summarizing_ != nullptr && node.kind == expression_kind::name) return named_referents(text, node);
        if (node.kind == expression_kind::argument && node.children.size() == 1 && text.tokens[node.op].text != "out") {
            const auto inner = refer(text, node.children.front());  // `move x`, `forward x`
            append(result.in, inner.in);
            append(result.to, inner.to);
            return result;
        }
        const auto callee = callee_of(text, node);
        if (constructs(text, node, callee)) {
            const auto made = type_of(text, node);
            if (made && info(*made).refers) append(result.to, constructed(text, node, *made, callee));
            return result;
        }
        if (callee) {
            const auto glvalue = category && *category != value_category::prvalue;
            // A Cpp2 callee's result refers into its arguments as its returns do.
            const auto lent = this->lent(*callee, type_of(text, node));
            if (!lent.in.empty() || !lent.to.empty()) {
                const auto [object, arguments] = operands(text, node, *callee);
                // What a parameter's value refers into is what its argument
                // stores in it, as a `std::string` that converts to a view,
                // also one a reference parameter binds.
                const auto add = [&](const std::vector<root>& roots, temporaries& into) {
                    for (const auto& value : roots) {
                        const auto* operand = value.argument == object_argument ? object
                            : value.argument < arguments.size() ? arguments[value.argument] : nullptr;
                        if (operand == nullptr) continue;
                        const auto& parameter = callee->parameter_types;
                        if (value.to && value.argument < parameter.size() && !info(parameter[value.argument]).reference) {
                            append(into, stored(text, *operand, parameter[value.argument], std::nullopt));
                            continue;
                        }
                        // `f()` of a member function is of `this`, the
                        // object of a summarized function or else no temporary.
                        const auto type = type_of(text, *operand);
                        const auto implicit = node.kind == expression_kind::call && operand == &node.children.front() &&
                            operand->kind == expression_kind::name && !(type && info(*type).declaration);
                        if (implicit && summarizing_ == nullptr) continue;
                        const auto found = implicit ? object_referents(text, *operand) : refer(text, *operand);
                        const auto converted = value.to && value.argument != object_argument && type &&
                            info(*type).holds && !info(*type).refers;
                        append(into, value.to && !converted ? found.to : found.in);
                    }
                };
                if (glvalue) add(lent.in, result.in);
                add(lent.to, result.to);
            }
            for (const auto* operand : borrowed(text, node, *callee, glvalue)) {
                const auto found = refer(text, *operand);
                const auto type = type_of(text, *operand);
                // A reference into an object that is not a view, or a view or
                // pointer into one that holds data; else into what a view refers to.
                const auto holds = type && info(*type).holds;
                if (glvalue) {
                    append(result.in, holds || (type && !info(*type).refers) ? found.in : found.to);
                    append(result.to, found.to);
                }
                else {
                    append(result.to, holds ? found.in : found.to);
                }
            }
            return result;
        }
        if (node.kind == expression_kind::member && node.children.size() == 2 &&
            text.tokens[node.op].text == ".") {
            // A data member lives in its object.
            const auto object = refer(text, node.children.front());
            append(result.in, object.in);
            const auto type = type_of(text, node);
            if (type && info(*type).refers) append(result.to, object.to);
            return result;
        }
        if (node.kind == expression_kind::postfix && node.children.size() == 1) {
            const auto& op = text.tokens[node.op].text;
            if (op == "&") append(result.to, refer(text, node.children.front()).in);
            else if (op == "*") append(result.in, refer(text, node.children.front()).to);
        }
        return result;
    }

    // The temporary that a construction of `made` from `node` refers into.
    [[nodiscard]] auto constructed(const expression_text& text, const expression& node, type_ref made,
                                   const std::optional<callee_info>& callee) const -> temporaries {
        const auto values = constructed_from(text, node);
        if (values.size() == 1 && values.front()->kind == expression_kind::group) {
            return stored(text, *values.front(), made, callee);
        }
        const auto& elements = info(made).elements;
        auto result = temporaries{};
        for (std::size_t index = 0; index < values.size(); ++index) {
            append(result, !callee && index < elements.size() && values.size() <= elements.size()
                ? stored(text, *values[index], elements[index], std::nullopt)
                : argument_stored(text, *values[index], made, callee, index));
        }
        return result;
    }

    // The temporaries that would dangle once `node` of `text` is stored in an
    // object of type `target`, which `constructor`, if known, initializes:
    // what a view or pointer value refers into, or the temporary that a
    // reference or a view of its type would refer into. A list `(a, b)`
    // stores each value in an element of an aggregate, a `std::pair` or a
    // `std::tuple`, or passes them to a constructor.
    [[nodiscard]] auto stored(const expression_text& text, const expression& written, type_ref target,
                              const std::optional<callee_info>& constructor) const -> temporaries {
        const auto& node = ungrouped(text.tokens, written);
        if (node.kind == expression_kind::group && is_list_group(text.tokens, node)) {
            const auto& elements = info(target).elements;
            auto result = temporaries{};
            for (std::size_t index = 0; index < node.children.size(); ++index) {
                append(result, !constructor && index < elements.size() && node.children.size() <= elements.size()
                    ? stored(text, node.children[index], elements[index], std::nullopt)
                    : argument_stored(text, node.children[index], target, constructor, index));
            }
            return result;
        }
        return argument_stored(text, node, target, constructor, 0);
    }

    // `stored` for one value or constructor argument `index`.
    [[nodiscard]] auto argument_stored(const expression_text& text, const expression& written, type_ref target,
                                       const std::optional<callee_info>& constructor, std::size_t index) const
        -> temporaries {
        const auto& node = ungrouped(text.tokens, written);
        if (node.kind == expression_kind::group && is_list_group(text.tokens, node)) {
            return stored(text, node, target, std::nullopt);
        }
        const auto& kind = info(target);
        const auto found = refer(text, written);
        const auto category = category_of(text, written);
        if (kind.reference) {
            // A prvalue's lifetime is extended.
            return category && *category != value_category::prvalue ? found.in : temporaries{};
        }
        if (!kind.refers) return named(target, "any") ? found.to : temporaries{};
        if (!found.to.empty()) return found.to;
        const auto type = type_of(text, written);
        if (found.in.empty() || !type || !info(*type).holds || known().same(target, *type)) return {};
        if (std::ranges::any_of(kind.arguments, [&](type_ref argument) { return known().same(argument, *type); })) {
            return {};  // `std::variant<std::string, std::string_view>` takes the string
        }
        // A standard class such as `std::optional<std::string_view>` views
        // what a string or container holds, but copies a value of a type
        // among its own arguments, as `std::expected<T, E>` copies the `E`
        // of a `std::unexpected<E>`. A standard class template other than a
        // `gsl::Owner` holds the data of its arguments' types.
        if (kind.holds && kind.declaration && library(name_of(*kind.declaration))) {
            const auto& made = info(*type);
            auto held = std::vector<type_ref>{};
            if (made.owner || made.arguments.empty()) held.push_back(*type);
            else std::ranges::copy_if(made.arguments, std::back_inserter(held),
                                      [&](type_ref argument) { return info(argument).holds; });
            const auto copied = [&](type_ref value) {
                return std::ranges::any_of(kind.arguments, [&](type_ref argument) { return known().same(argument, value); });
            };
            if (std::ranges::all_of(held, copied)) return {};
        }
        // A Cpp2 type's constructor views its argument only where its
        // parameter says so; a Cpp1 class's that refers is taken to.
        if (constructor && constructor->constructor && kind.declaration && cpp2_type(*kind.declaration)) {
            const auto bound = index < constructor->lifetimebound.size() && constructor->lifetimebound[index];
            return bound ? found.in : temporaries{};
        }
        return found.in;
    }

    auto report(const temporaries& values) -> void {
        for (const auto& value : values) report(value);
    }
    auto report(const temporary& value) -> void {
        if (value.argument || !reported_.insert(value.node).second) return;
        const auto& text = *value.text;
        const auto span = source_span{token_at(text, value.node->first, fallback_).begin,
                                      token_at(text, value.node->last - 1, fallback_).end};
        diagnostics_->push_back({"dangling-view", diagnostic_severity::error, span,
            "this expression makes a temporary " + info(value.type).cpp2 +
                ", which this view or pointer would outlive - store it in a local first"});
    }

    auto check_stored(const parsed_expression& text, type_ref target, const std::optional<callee_info>& constructor)
        -> void {
        const auto* value = typed_detail::whole(text.tree());
        if (value == nullptr) return;
        report(stored(text.tree(), *value, target, constructor));
    }

    [[nodiscard]] auto type_at(const std::optional<cpp2_ref>& node) const -> std::optional<type_ref> {
        if (!node) return std::nullopt;
        const auto type = known().type_of(*node, context());
        if (!type || info(*type).dependent) return std::nullopt;
        return type;
    }

    [[nodiscard]] auto callee_at(const std::optional<cpp2_ref>& node) const -> std::optional<callee_info> {
        return node ? known().callee(*node, context()) : std::nullopt;
    }

    // A returned value, which a declared result type stores and a deduced
    // one copies. A `-> forward` result is the forwarding checks'.
    auto check_return(const ir_declaration& function, const parsed_expression& text) -> void {
        const auto form = return_form_of(function);
        if (form == return_form::declared && function.type.written()) {
            if (const auto type = type_at(cpp2_ref{0, function.type.span, node_kind::type})) {
                check_stored(text, *type, std::nullopt);
            }
            return;
        }
        if (form != return_form::deduced_value && form != return_form::implicit_deduced) return;
        const auto* value = typed_detail::whole(text.tree());
        if (value == nullptr) return;
        const auto type = type_of(text.tree(), *value);
        if (!type || !info(*type).refers || info(*type).reference) return;
        report(refer(text.tree(), *value).to);
    }

    auto check_declaration(const ir_declaration& declaration, bool body) -> void {
        if (declaration.is_generated) return;
        if (declaration.kind == declaration_kind::object && !declaration.body.empty() && declaration.alias.empty()) {
            const auto node = declaration_node(declaration);
            auto type = type_at(node);
            if (!type) type = type_at(lowering_detail::name_node(declaration.span.begin, declaration.name));
            fallback_ = declaration.span;
            if (type) check_stored(declaration.body, *type, callee_at(node));
            return;
        }
        if (declaration.kind != declaration_kind::function || !body) return;
        if (!declaration.function_statements) {
            fallback_ = declaration.span;
            if (return_form_of(declaration) != return_form::implicit_void) {
                check_return(declaration, expression_body_text(declaration.body));
            }
            return;
        }
        ir_detail::visit_statements(declaration.function_statements->statements, [&](const statement& value) {
            fallback_ = value.span;
            if (value.kind == statement_kind::block) {
                // Another statement parameter holds the temporary it binds into.
                for (const auto& parameter : value.as<statement::block_form>().parameters) {
                    if (parameter.initializer.empty() || parameter.value.passing != passing_style::copy) continue;
                    const auto type = type_at(lowering_detail::name_node(parameter.value.name_span.begin,
                                                                         parameter.value.name));
                    if (type) check_stored(parameter.initializer, *type, std::nullopt);
                }
                return;
            }
            if (value.kind == statement_kind::declaration_statement) {
                const auto& declared = value.as<statement::declaration_form>().declaration;
                if (!declared || declared->kind != declaration_kind::object || declared->is_alias ||
                    declared->initializer.empty()) {
                    return;
                }
                const auto local = lowering_detail::source_node(value.span, node_kind::local);
                if (const auto type = type_at(local)) check_stored(declared->initializer, *type, callee_at(local));
                return;
            }
            const auto* form = std::get_if<statement::expression_form>(&value.form);
            if (form == nullptr) return;
            if (value.kind == statement_kind::return_statement) {
                check_return(declaration, form->text);
                return;
            }
            check_assignment(form->text);
        });
    }

    // `x = value` stores the value in `x`.
    auto check_assignment(const parsed_expression& text) -> void {
        const auto& tree = text.tree();
        const auto* whole = typed_detail::whole(tree);
        if (whole == nullptr) return;
        const auto& node = ungrouped(tree.tokens, *whole);
        if (node.kind != expression_kind::assignment || node.children.size() != 2 ||
            tree.tokens[node.op].text != "=") {
            return;
        }
        const auto target = type_of(tree, node.children.front());
        if (!target) return;
        report(stored(tree, node.children.back(), *target, std::nullopt));
    }

    // A standard container's function that stores an argument, as
    // `v.push_back(x)`, `m[k]` or `m.emplace(k, x)`, in a container whose
    // elements refer.
    auto check_insertion(const expression_text& text, const expression& node) -> void {
        if (node.kind != expression_kind::call && node.kind != expression_kind::subscript) return;
        const auto callee = callee_of(text, node);
        if (!callee || !callee->object) return;
        const auto name = name_of(callee->function);
        const auto last = std::string_view{name}.substr(name.rfind("::") + 2);
        if (!name.starts_with("std::") || std::ranges::find(storing_members, last) == storing_members.end()) return;
        const auto [object, arguments] = operands(text, node, *callee);
        if (object == nullptr || arguments.empty()) return;
        const auto container = type_of(text, *object);
        if (!container || !info(*container).refers || info(*container).arguments.empty()) return;
        const auto& elements = info(*container).arguments;
        const auto declaration = info(*container).declaration;
        const auto container_name = declaration ? name_of(*declaration) : std::string{};
        const auto keyed = container_name.ends_with("map");
        if (last == "operator[]" && !keyed) return;
        auto values = std::vector<std::pair<const expression*, type_ref>>{};
        if (keyed) {
            // A key, then a mapped value, after the position of `emplace_hint`.
            const auto first = last == "emplace_hint" ? std::size_t{1} : std::size_t{0};
            if (last == "insert" || last == "emplace" || last == "try_emplace" || last == "insert_or_assign" ||
                last == "emplace_hint" || last == "operator[]") {
                if (first < arguments.size()) values.emplace_back(arguments[first], elements[0]);
                if (first + 1 < arguments.size() && elements.size() > 1 && last != "insert") {
                    values.emplace_back(arguments[first + 1], elements[1]);
                }
            }
        }
        else if (last == "emplace_back" || last == "emplace_front" ||
                 (last == "emplace" && container_name.find("set") == std::string::npos)) {
            // The arguments construct an element, after `emplace`'s position.
            const auto first = last == "emplace" && !container_name.ends_with("queue") &&
                    !container_name.ends_with("stack") ? std::size_t{1} : std::size_t{0};
            const auto& parts = info(elements[0]).elements;
            for (auto index = first; index < arguments.size(); ++index) {
                const auto at = index - first;
                values.emplace_back(arguments[index],
                                    arguments.size() - first > 1 && at < parts.size() ? parts[at] : elements[0]);
            }
        }
        else {
            values.emplace_back(arguments.back(), elements[0]);
        }
        for (const auto& [value, type] : values) {
            report(stored(text, *value, type, std::nullopt));
        }
    }
};

}  // namespace

auto check_dangling_views(const check_input& input, std::vector<diagnostic>& diagnostics) -> void {
    if (input.types == nullptr) return;
    auto found = dangling_checker{input}.check();
    diagnostics.insert(diagnostics.end(), std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
}

}  // namespace cppfrontier
