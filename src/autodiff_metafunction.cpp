#include "autodiff_metafunction.hpp"
#include "chain.hpp"

#include <cppfrontier/pipeline.hpp>

#include <algorithm>
#include <cctype>
#include <list>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_map>

#include "cpp1_text.hpp"
#include "generated_members.hpp"
#include "ir_walk.hpp"

// A port of upstream's `@autodiff` (reflect.h2). Function bodies are walked
// through their statement and expression trees; the derivatives are generated
// as Cpp2 text, as upstream generates them, and parsed into IR members.
namespace cppfrontier {

namespace {

auto replace_all(std::string text, std::string_view from, std::string_view to) -> std::string {
    for (auto at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
    }
    return text;
}

// `text` with each identifier that `words` maps replaced by its value, or by
// `replacement` when that is set.
auto replace_words(std::string_view text,
                   const std::unordered_map<std::string, std::string>& words,
                   std::optional<std::string_view> replacement = std::nullopt) -> std::string {
    const auto is_word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
    };
    auto result = std::string{};
    for (std::size_t at = 0; at < text.size();) {
        if (!is_word(text[at])) {
            result += text[at++];
            continue;
        }
        auto end = at;
        while (end < text.size() && is_word(text[end])) ++end;
        const auto word = std::string{text.substr(at, end - at)};
        // `__identifier__x` is the name `x`.
        constexpr auto escape = std::string_view{"__identifier__"};
        const auto found = words.find(word.starts_with(escape) && word.size() > escape.size()
            ? word.substr(escape.size()) : word);
        result += found == words.end() ? word
            : replacement ? std::string{*replacement} : found->second;
        at = end;
    }
    return result;
}

auto join(const std::vector<std::string>& values) -> std::string {
    auto result = std::string{};
    for (const auto& value : values) result += (result.empty() ? "" : ", ") + value;
    return result;
}

// The floating-point types, which have derivatives.
auto floating_types() -> const std::unordered_map<std::string, std::string>& {
    static const auto types = std::unordered_map<std::string, std::string>{
        {"double", {}}, {"float", {}}, {"longdouble", {}}};
    return types;
}

auto passing_name(passing_style value) -> std::string {
    switch (value) {
    case passing_style::in: return "in";
    case passing_style::in_ref: return "in_ref";
    case passing_style::copy: return "copy";
    case passing_style::inout: return "inout";
    case passing_style::out: return "out";
    case passing_style::move: return "move";
    case passing_style::forward: return "forward";
    }
    return "in";
}

// Upstream spells a deduced type `_`.
auto type_or_wildcard(std::string_view type) -> std::string {
    return type.empty() || type == "auto" ? "_" : std::string{type};
}

auto type_or_wildcard(const type_id& type) -> std::string {
    return type_or_wildcard(type.text);
}

struct autodiff_options final {
    std::string fwd_suffix = "_d";
    std::string rws_suffix = "_b";
    int order = 1;
    bool reverse = false;
    std::string error;
};

// The `@autodiff<"suffix=_d2", "order=2", "reverse">` arguments.
auto parse_autodiff_options(const std::vector<std::string>& arguments) -> autodiff_options {
    auto result = autodiff_options{};
    for (const auto& quoted : arguments) {
        if (quoted.size() < 2 || quoted.front() != '"' || quoted.back() != '"') {
            result.error = "AD: Unknown argument: " + quoted;
            return result;
        }
        const auto argument = std::string_view{quoted}.substr(1, quoted.size() - 2);
        if (argument == "suffix=" || argument == "rws_suffix=") {
            result.error = "AD: Empty suffix: \"" + std::string{argument} + "\"";
            return result;
        }
        if ((argument.starts_with("suffix=") || argument.starts_with("rws_suffix=")) &&
            !std::ranges::all_of(argument.substr(argument.find('=') + 1), [](char value) {
                return std::isalnum(static_cast<unsigned char>(value)) != 0 || value == '_';
            })) {
            result.error = "AD: A suffix ends the names of derivatives, so it has only letters, "
                "digits and '_': \"" + std::string{argument} + "\"";
            return result;
        }
        if (argument.starts_with("suffix=")) {
            result.fwd_suffix = argument.substr(7);
        }
        else if (argument.starts_with("rws_suffix=")) {
            result.rws_suffix = argument.substr(11);
        }
        else if (argument.starts_with("order=")) {
            const auto value = argument.substr(6);
            auto order = 0;
            for (const auto digit : value) {
                if (digit < '0' || digit > '9' || order > 1000) {
                    order = -1;
                    break;
                }
                order = order * 10 + (digit - '0');
            }
            if (value.empty() || order <= 0) {
                result.error = "AD: Could not parse derivative order: " + std::string{value};
                return result;
            }
            result.order = order;
        }
        else if (argument == "reverse") {
            result.reverse = true;
        }
        else {
            result.error = "AD: Unknown argument: \"" + std::string{argument} + "\"";
            return result;
        }
    }
    if (result.reverse && result.order != 1) {
        result.error = "AD: Alpha limitation: reverse mode with \"order=" +
            std::to_string(result.order) + "\"";
    }
    return result;
}

// The distinct `@autodiff` arguments of the uses of the metaclass on `declaration`.
auto autodiff_arguments(const ir_declaration& declaration)
    -> std::vector<std::vector<std::string>> {
    auto result = std::vector<std::vector<std::string>>{};
    for (std::size_t index = 0; index < declaration.metaclasses.size(); ++index) {
        if (declaration.metaclasses[index] != "autodiff") continue;
        auto arguments = index < declaration.metaclass_arguments.size()
            ? declaration.metaclass_arguments[index] : std::vector<std::string>{};
        // A repeated use is reported by reflection and differentiates nothing again.
        if (std::find(result.begin(), result.end(), arguments) == result.end()) {
            result.push_back(std::move(arguments));
        }
    }
    return result;
}

// A subexpression of a parsed expression.
struct node final {
    const expression_text* tree = nullptr;
    const expression* value = nullptr;

    [[nodiscard]] auto kind() const -> expression_kind { return value->kind; }
    [[nodiscard]] auto size() const -> std::size_t { return value->children.size(); }
    [[nodiscard]] auto child(std::size_t index) const -> node {
        return {tree, &value->children[index]};
    }
    [[nodiscard]] auto token(std::size_t index) const -> const std::string& {
        return tree->tokens[index].text;
    }
    // The operator before child `index` of a binary chain.
    [[nodiscard]] auto op_before(std::size_t index) const -> const std::string& {
        return token(value->children[index - 1].last);
    }
    [[nodiscard]] auto to_string() const -> std::string {
        auto result = std::string{};
        for (auto index = value->first; index < value->last; ++index) {
            if (index != value->first) result += tree->tokens[index].leading;
            result += tree->tokens[index].text;
        }
        return result;
    }
    [[nodiscard]] auto is_identifier() const -> bool {
        return kind() == expression_kind::name && value->last == value->first + 1;
    }
    [[nodiscard]] auto mentions(const std::string& name) const -> bool {
        for (auto index = value->first; index < value->last; ++index) {
            if (tree->tokens[index].text == name) return true;
        }
        return false;
    }
};

// A postfix expression as upstream models it: a primary and `.name`, `(args)`,
// or other operator terms.
struct postfix_term final {
    std::string op;
    // The member name for `.`; the call for `(`, whose arguments follow its callee.
    node value;
};

struct postfix_form final {
    node primary;
    std::vector<postfix_term> terms;
};

auto flatten(node value) -> postfix_form {
    switch (value.kind()) {
    case expression_kind::call: {
        auto result = flatten(value.child(0));
        result.terms.push_back({value.token(value.value->op), value});
        return result;
    }
    case expression_kind::member: {
        auto result = flatten(value.child(0));
        result.terms.push_back({value.token(value.value->op), value.child(1)});
        return result;
    }
    case expression_kind::subscript:
    case expression_kind::postfix: {
        auto result = flatten(value.child(0));
        result.terms.push_back({value.token(value.value->op), value});
        return result;
    }
    default: return {value, {}};
    }
}

auto is_postfix(node value) -> bool {
    return value.kind() == expression_kind::call || value.kind() == expression_kind::member ||
        value.kind() == expression_kind::subscript || value.kind() == expression_kind::postfix;
}

struct special_function final {
    std::string name;
    std::size_t arguments = 0;
    bool is_member = false;
    std::string primal, fwd, rws;
    std::string primal_higher_order, fwd_higher_order;
};

// Placeholders: `_o_`/`_od_` name the object and its derivative for member
// functions, `_aN_`/`_adN_`/`_abN_` the Nth argument and its derivatives, and
// `_rb_` the result's reverse derivative.
auto special_functions() -> const std::vector<special_function>& {
    static const auto functions = std::vector<special_function>{
        {"sin", 1, false, "sin(_a1_)", "cos(_a1_) * _ad1_", "_ab1_ += cos(_a1_) * _rb_;\n",
         "sin(_a1_)", "_ad1_.sin(_a1_)"},
        {"cos", 1, false, "cos(_a1_)", "-sin(_a1_) * _ad1_", "_ab1_ += -sin(_a1_) * _rb_;\n",
         "cos(_a1_)", "_ad1_.cos(_a1_)"},
        {"exp", 1, false, "exp(_a1_)", "exp(_a1_) * _ad1_", "_ab1_ += exp(_a1_) * _rb_;\n",
         "exp(_a1_)", "_ad1_.exp(_a1_)"},
        {"sqrt", 1, false, "sqrt(_a1_)", "0.5 * _ad1_ / sqrt(_a1_)",
         "_ab1_ += 0.5 * _rb_ / sqrt(_a1_);\n", "sqrt(_a1_)", "_ad1_.sqrt(_a1_)"},
        {"push_back", 1, true, "_o_.push_back(_a1_);", "_od_.push_back(_ad1_);", "TODO",
         "_o_.push_back(_a1_);", "_od_.push_back(_ad1_);"},
    };
    return functions;
}

struct declared_variable final {
    std::string name;
    std::string decl;
    bool is_active = false;
    bool is_member = false;
};

struct stack_item final {
    ir_declaration* decl = nullptr;
    std::vector<ir_declaration*> diff_request;
    std::vector<ir_declaration*> diff_done;
    std::vector<std::vector<declared_variable>> variables =
        std::vector<std::vector<declared_variable>>(1);
};

// A generated declaration added to `target`, before `before` when it is set.
struct addition final {
    symbol_id target = invalid_symbol;
    symbol_id before = invalid_symbol;
    std::string text;
    source_span span;
};

class declaration_handler;

// The declarations each `@autodiff` options key has differentiated, across all uses.
using differentiated_set = std::set<std::pair<symbol_id, std::string>>;

class context final {
public:
    context(const autodiff_options& value, const std::unordered_map<const ir_declaration*,
            ir_declaration*>& parents, differentiated_set& differentiated,
            std::vector<diagnostic>& diagnostics, expression_grammar grammar)
        : fwd_suffix{value.fwd_suffix}, rws_suffix{value.rws_suffix}, order_{value.order},
          reverse_{value.reverse}, parents_{&parents}, differentiated_{&differentiated},
          diagnostics_{&diagnostics}, grammar_{grammar} {
        if (order_ != 1) {
            if (reverse_) {
                fwd_ad_type = "cpp2::taylor<double, " + std::to_string(order_ - 1) + ">";
                rws_ad_type = "cpp2::taylor<double, " + std::to_string(order_) + ">";
            }
            else {
                fwd_ad_type = "cpp2::taylor<double, " + std::to_string(order_) + ">";
            }
        }
    }

    std::string fwd_suffix;
    std::string rws_suffix;
    std::string fwd_ad_type = "double";
    std::string rws_ad_type = "double";
    std::vector<stack_item> stack;
    std::vector<addition> additions;
    // The declaration that errors are reported on.
    source_span span;
    // The function being differentiated returns an unnamed value, named `r` in the derivatives.
    bool unnamed_return = false;
    // The unnamed return value's type, such as `int`, has no derivative.
    bool passive_return = false;
    // The function's `out` parameters.
    std::vector<std::string> out_parameters;

    [[nodiscard]] auto is_forward() const -> bool { return !reverse_; }
    [[nodiscard]] auto is_reverse() const -> bool { return reverse_; }
    [[nodiscard]] auto is_taylor() const -> bool { return order_ != 1; }

    // Whether an error was found, which leaves the generated code incomplete.
    bool failed = false;

    auto error(std::string message) -> void {
        failed = true;
        const auto duplicate = std::any_of(diagnostics_->begin(), diagnostics_->end(),
            [&](const diagnostic& value) {
                return value.message == message && value.span.begin.line == span.begin.line &&
                    value.span.begin.column == span.begin.column;
            });
        if (!duplicate) {
            diagnostics_->push_back({"autodiff", diagnostic_severity::error, span,
                                     std::move(message)});
        }
    }

    // Parses `text`; the node lives as long as the context.
    auto parse(std::string text) -> std::optional<node> {
        return root(parsed_.emplace_back(std::move(text), grammar_));
    }

    // The expression a statement or initializer consists of.
    auto root(const parsed_expression& text) -> std::optional<node> {
        const auto& tree = text.tree();
        if (tree.root.kind != expression_kind::sequence) return node{&tree, &tree.root};
        const auto tokens = tree.tokens.size();
        if (tree.root.children.size() == 1) {
            const auto& only = tree.root.children.front();
            if (only.first == 0 && (only.last == tokens ||
                                    (only.last + 1 == tokens && tree.tokens.back().text == ";"))) {
                return node{&tree, &only};
            }
        }
        // The postfix `?` and a for-comprehension of experiments.
        if (std::ranges::any_of(tree.tokens, [](const auto& token) { return token.text == "?"; }) ||
            (!tree.tokens.empty() && tree.tokens.front().text == "for")) {
            error("AD: Alpha limitation: experiment syntax is not differentiated: " + text.source());
            return std::nullopt;
        }
        error("AD: Could not parse expression: " + text.source());
        return std::nullopt;
    }

    // A name that no name of the function, nor a derivative of one, starts with.
    auto gen_temporary() -> std::string {
        auto name = std::string{};
        do {
            name = "temp_" + std::to_string(++temporary_count_);
        } while (std::any_of(function_names_.begin(), function_names_.end(),
                             [&](const std::string& used) { return used.starts_with(name); }));
        return name;
    }

    auto add_variable_declaration(std::string name, std::string type, bool is_active,
                                  bool is_member = false) -> void {
        if (unnamed_return && name == "r") {
            error("AD: A function with an unnamed return value cannot declare `r`, the name of "
                  "its differentiated return value.");
        }
        stack.back().variables.back().push_back(
            {std::move(name), std::move(type), is_active, is_member});
    }

    auto is_variable_active(const std::string& name) -> bool {
        return lookup_variable_declaration(name).is_active;
    }

    auto lookup_variable_declaration(const std::string& name) -> declared_variable {
        if (name == "_") return {name, "_", false, false};
        if (const auto* variable = find_variable_declaration(name)) return *variable;
        // A `==` constant of this type or an enclosing namespace, or one a qualified name
        // finds, is passive.
        for (const auto* declaration : lookup_declaration(name)) {
            if (declaration->kind == declaration_kind::object && !declaration->alias.empty()) {
                return {name, type_or_wildcard(declaration->type), false, false};
            }
        }
        // So is a template parameter.
        if (is_template_parameter(name)) return {name, "_", false, false};
        if (is_function_expression_name(name)) {
            error("AD: Alpha limitation: a function expression");
            return {};
        }
        error("AD: Could not find declaration of variable with name `" + name + "`.");
        return {};
    }

    // `this.m` for a data member `m` reads as `m`; any other value as itself.
    auto member_of_this(node value) const -> node {
        if (value.kind() != expression_kind::member || value.token(value.value->op) != "." ||
            value.child(0).to_string() != "this" || value.child(1).kind() != expression_kind::name) {
            return value;
        }
        const auto* variable = find_variable_declaration(value.child(1).to_string());
        return variable != nullptr && variable->is_member ? value.child(1) : value;
    }

    auto find_variable_declaration(const std::string& name) const -> const declared_variable* {
        for (auto item = stack.rbegin(); item != stack.rend(); ++item) {
            for (auto frame = item->variables.rbegin(); frame != item->variables.rend(); ++frame) {
                for (const auto& variable : *frame) {
                    if (variable.name == name) return &variable;
                }
            }
        }
        return nullptr;
    }

    // The declarations a name finds; a qualified name, `n::f`, finds those of the scope it
    // qualifies.
    auto lookup_declaration(const std::string& name) -> std::vector<ir_declaration*> {
        auto result = std::vector<ir_declaration*>{};
        if (name.find("::") != std::string::npos) {
            const auto type = parse_type(name);
            if (type.components.empty() || type.components.back().has_arguments) return result;
            const auto count = type.components.size() - 1;
            auto* scope = count == 0 ? stack.front().decl : qualified_scope(type, count);
            if (scope == nullptr) return result;
            for (auto* block : blocks(*scope)) {
                for (auto& member : block->members) {
                    if (member.name == type.components.back().identifier) result.push_back(&member);
                }
            }
            return result;
        }
        for (auto item = stack.rbegin(); item != stack.rend(); ++item) {
            for (auto* block : blocks(*item->decl)) {
                for (auto& member : block->members) {
                    if (member.name == name) result.push_back(&member);
                }
            }
            if (!result.empty()) break;
        }
        return result;
    }

    // Every declaration of a scope, since a namespace may be reopened.
    auto blocks(ir_declaration& scope) const -> std::vector<ir_declaration*> {
        auto* parent = parent_of(scope);
        if (scope.kind != declaration_kind::namespace_node || parent == nullptr) return {&scope};
        auto result = std::vector<ir_declaration*>{};
        for (auto* block : blocks(*parent)) {
            for (auto& member : block->members) {
                if (member.kind == declaration_kind::namespace_node && member.alias.empty() &&
                    member.name == scope.name) {
                    result.push_back(&member);
                }
            }
        }
        return result;
    }

    auto lookup_function_declaration(const std::string& name) -> std::vector<ir_declaration*> {
        auto result = lookup_declaration(name);
        std::erase_if(result, [](const ir_declaration* value) {
            return value->kind != declaration_kind::function;
        });
        return result;
    }

    // A function called without an object is a member function, called on `this`.
    auto is_member_function(const std::string& name) -> bool {
        const auto functions = lookup_function_declaration(name);
        return std::any_of(functions.begin(), functions.end(), [](const ir_declaration* f) {
            return !f->parameters.empty() && f->parameters.front().name == "this";
        });
    }

    auto lookup_type_declaration(const std::string& name) -> std::vector<ir_declaration*> {
        auto result = lookup_declaration(name);
        std::erase_if(result, [](const ir_declaration* value) {
            return value->kind != declaration_kind::type;
        });
        return result;
    }

    static auto lookup_member_function_declaration(ir_declaration& type, const std::string& name)
        -> std::vector<ir_declaration*> {
        auto result = std::vector<ir_declaration*>{};
        for (auto& member : type.members) {
            if (member.kind == declaration_kind::function && member.name == name) {
                result.push_back(&member);
            }
        }
        return result;
    }

    // The type a type-id names: the Cpp2 type that a name or an alias declares, with its
    // template arguments, and the type-id with aliases replaced.
    struct named_type final {
        std::string text;
        // The `n::` that qualifies the declaration's name.
        std::string qualifier;
        ir_declaration* declaration = nullptr;
        std::vector<std::string> arguments;
        bool has_arguments = false;
    };

    // The namespace or type that the first `count` components of a qualified name
    // name, through namespace aliases; none through one that leads back to
    // an alias being followed.
    auto qualified_scope(const type_id& type, std::size_t count) -> ir_declaration* {
        ir_declaration* scope = nullptr;
        for (std::size_t index = 0; index < count; ++index) {
            const auto& component = type.components[index];
            if (component.has_arguments) return nullptr;
            auto found = std::vector<ir_declaration*>{};
            if (index == 0 && !type.is_global) {
                found = lookup_declaration(component.identifier);
            }
            else {
                for (auto* block : blocks(index == 0 ? *stack.front().decl : *scope)) {
                    for (auto& member : block->members) {
                        if (member.name == component.identifier) found.push_back(&member);
                    }
                }
            }
            std::erase_if(found, [](const ir_declaration* value) {
                return value->kind != declaration_kind::namespace_node &&
                    value->kind != declaration_kind::type;
            });
            if (found.empty()) return nullptr;
            scope = found.front();
            if (!scope->alias.empty()) {
                if (scope->kind != declaration_kind::namespace_node) return nullptr;
                const auto step = chain<const ir_declaration*>::step{namespace_aliases_, scope};
                if (!step.entered()) return nullptr;
                const auto aliased = parse_type(scope->alias.source());
                scope = qualified_scope(aliased, aliased.components.size());
                if (scope == nullptr) return nullptr;
            }
        }
        return scope;
    }

    auto resolve(const std::string& written) -> named_type {
        auto result = named_type{written};
        // The aliases followed: one that leads back to itself is not resolved.
        auto followed = chain<const ir_declaration*>{};
        while (true) {
            const auto type = parse_type(result.text);
            if (type.components.empty()) break;
            const auto& component = type.components.back();
            auto qualifier = std::string{};
            auto declarations = std::vector<ir_declaration*>{};
            if (type.is_global || type.components.size() != 1) {
                auto* scope = qualified_scope(type, type.components.size() - 1);
                if (scope == nullptr) break;
                for (auto* block : blocks(*scope)) {
                    for (auto& member : block->members) {
                        if (member.kind == declaration_kind::type &&
                            member.name == component.identifier) {
                            declarations.push_back(&member);
                        }
                    }
                }
                qualifier = type.is_global ? "::" : "";
                for (std::size_t index = 0; index + 1 < type.components.size(); ++index) {
                    qualifier += type.components[index].identifier + "::";
                }
            }
            else {
                declarations = lookup_type_declaration(component.identifier);
            }
            if (declarations.empty()) break;
            auto& declaration = *declarations.front();
            auto arguments = std::vector<std::string>{};
            for (const auto& argument : component.arguments) arguments.push_back(argument.text);
            if (declaration.alias.empty()) {
                result.qualifier = std::move(qualifier);
                result.declaration = &declaration;
                result.arguments = std::move(arguments);
                result.has_arguments = component.has_arguments;
                break;
            }
            // An alias template names its type with the arguments, or the defaults, in place
            // of its parameters; a qualified alias names it from its own scope.
            const auto& parameters = declaration.template_parameters;
            if (!followed.add(&declaration) || parameters.size() < arguments.size() ||
                std::ranges::any_of(parameters, &template_parameter::is_variadic) ||
                !std::all_of(parameters.begin() + static_cast<std::ptrdiff_t>(arguments.size()),
                             parameters.end(), [](const template_parameter& parameter) {
                                 return parameter.has_default();
                             })) {
                break;
            }
            auto words = std::unordered_map<std::string, std::string>{};
            for (std::size_t index = 0; index < parameters.size(); ++index) {
                const auto& parameter = parameters[index];
                words.emplace(parameter.name, index < arguments.size() ? arguments[index]
                    : replace_words(parameter.default_type.empty()
                          ? parameter.default_value.source() : parameter.default_type.text,
                          words));
            }
            auto alias = declaration.alias.source();
            if (!qualifier.empty()) {
                const auto qualified = qualified_from(*parent_of(declaration), alias, words);
                if (!qualified) break;
                alias = *qualified;
            }
            result.text = replace_words(alias, words);
        }
        return result;
    }

    // Type-id `text` written in `scope`, as it names the same type from any scope: a
    // leading name other than a template parameter that `scope` or an enclosing scope
    // declares is fully qualified. Empty when that scope is in a template.
    auto qualified_from(ir_declaration& scope, const std::string& text,
                        const std::unordered_map<std::string, std::string>& parameters)
        -> std::optional<std::string> {
        const auto type = parse_type(text);
        if (type.components.empty() || type.is_global) return text;
        const auto& name = type.components.front().identifier;
        if (parameters.contains(name)) return text;
        for (auto* found = &scope; found != nullptr; found = parent_of(*found)) {
            const auto declares = std::ranges::any_of(blocks(*found), [&](ir_declaration* block) {
                return std::ranges::any_of(block->members, [&](const ir_declaration& member) {
                    return member.name == name;
                });
            });
            if (!declares) continue;
            auto path = std::string{"::"};
            for (auto* item = found; parent_of(*item) != nullptr; item = parent_of(*item)) {
                if (!item->template_parameters.empty()) return std::nullopt;
                path.insert(2, item->name + "::");
            }
            return path + text;
        }
        return text;
    }

    // The template parameters of the class templates being differentiated.
    [[nodiscard]] auto template_names() const -> const std::vector<std::string>& {
        static const auto none = std::vector<std::string>{};
        for (auto item = stack.rbegin(); item != stack.rend(); ++item) {
            if (item->decl->kind == declaration_kind::type) {
                return item->decl->template_names_in_scope;
            }
        }
        return none;
    }

    [[nodiscard]] auto is_template_parameter(const std::string& name) const -> bool {
        return std::ranges::find(template_names(), name) != template_names().end();
    }

    // Whether `type` names a template parameter, which a specialization may make active.
    auto is_dependent(const std::string& type) -> bool {
        const auto parsed = parse_type(type);
        return std::ranges::any_of(template_names(),
            [&](const std::string& name) { return mentions_name(parsed, name); });
    }

    auto is_type_active(const std::string& written) -> bool {
        const auto type = resolve(written);
        if (type.declaration == nullptr) {
            // Without a declaration that decides, a type that names a floating-point type
            // or has an active template argument, such as `std::vector<point>`, is active.
            if (is_dependent(type.text) ||
                replace_words(type.text, floating_types(), "") != type.text) {
                return true;
            }
            const auto parsed = parse_type(type.text);
            return parsed.kind == type_kind::name &&
                std::ranges::any_of(parsed.components, [&](const type_name_component& component) {
                    return std::ranges::any_of(component.arguments, [&](const type_id& argument) {
                        return argument.kind != type_kind::expression &&
                            is_type_active(argument.text);
                    });
                });
        }
        auto result = false;
        for (const auto& member : type.declaration->members) {
            if (member.kind == declaration_kind::object && member.alias.empty() &&
                member.name != "this") {
                result |= is_object_active(type_or_wildcard(member.type), member.body.source());
            }
        }
        for (const auto& argument : type.arguments) result |= is_type_active(argument);
        return result;
    }

    // The Cpp2 type that an initializer `T(arguments)` constructs, and the initializer
    // `(arguments)` of a local of that type.
    auto constructed(const std::string& initializer)
        -> std::optional<std::pair<std::string, std::string>> {
        auto value = parse(initializer);
        while (value && value->kind() == expression_kind::group && value->size() == 1) {
            value = value->child(0);
        }
        if (!value || !is_postfix(*value)) return std::nullopt;
        const auto form = flatten(*value);
        if (form.terms.size() != 1 || form.terms.front().op != "(") return std::nullopt;
        auto type = form.primary.to_string();
        if (resolve(type).declaration == nullptr) return std::nullopt;
        const auto call = form.terms.front().value;
        auto arguments = std::vector<std::string>{};
        for (std::size_t index = 1; index < call.size(); ++index) {
            arguments.push_back(call.child(index).to_string());
        }
        return std::pair{std::move(type), "(" + join(arguments) + ")"};
    }

    // The type of a value that names a variable or calls a declared function, or "" when
    // it is unknown.
    auto value_type_of(node value) -> std::string {
        while (value.kind() == expression_kind::group && value.size() == 1) value = value.child(0);
        if (value.is_identifier()) {
            const auto* variable = find_variable_declaration(value.to_string());
            return variable != nullptr && variable->decl != "_" ? variable->decl : std::string{};
        }
        if (!is_postfix(value)) return {};
        const auto form = flatten(value);
        if (form.terms.size() != 1 || form.terms.front().op != "(") return {};
        const auto functions = lookup_function_declaration(form.primary.to_string());
        if (functions.size() != 1) return {};
        const auto& type = value_type(*functions.front());
        return type.empty() || type.is_void() ? std::string{} : type_or_wildcard(type);
    }

    // Diagnoses an active value of a scalar or of another type that initializes or is
    // assigned to a variable of Cpp2 type `type`, such as the `x` of `p: point = (x)`,
    // since the derivative type has no constructor that takes its derivative.
    auto check_value_type(const std::string& type, node value) -> void {
        if (resolve(type).declaration == nullptr) return;
        while (value.kind() == expression_kind::group && value.size() == 1) value = value.child(0);
        const auto other = value_type_of(value);
        if (value.kind() == expression_kind::literal || value.kind() == expression_kind::binary ||
            value.kind() == expression_kind::prefix ||
            (!other.empty() && resolve(other).declaration != resolve(type).declaration)) {
            error("AD: Alpha limitation: a " + type + " constructed or assigned from an active "
                  "value of another type: " + value.to_string());
        }
    }

    auto is_object_active(const std::string& type, const std::string& initializer) -> bool {
        if (type != "_") return is_type_active(type);
        if (initializer.empty()) return true;
        const auto value = parse(initializer);
        return value && is_active(*value);
    }

    // Upstream's activity check of an expression.
    auto is_active(node value) -> bool {
        value = member_of_this(value);
        switch (value.kind()) {
        case expression_kind::name: return is_variable_active(value.to_string());
        case expression_kind::literal: return detail::is_floating_literal(value.to_string());
        // The type is not a value.
        case expression_kind::is_as: return is_active(value.child(0));
        // A comparison or a logical operation gives a `bool`, which has no derivative.
        case expression_kind::binary: {
            const auto& op = value.op_before(1);
            if (op == "<" || op == ">" || op == "<=" || op == ">=" || op == "==" || op == "!=" ||
                op == "<=>" || op == "&&" || op == "||") {
                return false;
            }
            break;
        }
        case expression_kind::prefix:
            if (value.token(value.value->first) == "!") return false;
            break;
        case expression_kind::typed_value:
        case expression_kind::sequence:
            error("AD: Unknown primary expression kind: " + value.to_string());
            return false;
        // Their alternatives and names are not expressions of the function.
        case expression_kind::inspect:
            error("AD: Inspect expressions are not yet handled.");
            return false;
        case expression_kind::comprehension:
            error("AD: Comprehensions are not yet handled.");
            return false;
        // `i++` has the value of its operand.
        case expression_kind::postfix: return is_active(value.child(0));
        default: break;
        }
        if (is_postfix(value)) {
            const auto form = flatten(value);
            if (const auto call = free_call(value)) return is_active(*call);
            if (is_passive_call(form)) return false;
            // A call of a declared function whose value has a derivative, such as `one()`.
            if (form.terms.size() == 1 && form.terms.front().op == "(") {
                const auto functions = lookup_function_declaration(form.primary.to_string());
                if (functions.size() == 1 && is_object_active(value_type(*functions.front()).text, {})) {
                    return true;
                }
            }
            auto is_func = false;
            for (std::size_t index = 0; index < form.terms.size(); ++index) {
                if (form.terms[index].op == ".") continue;
                if (form.terms[index].op == "(" && index + 1 == form.terms.size()) {
                    is_func = true;
                    continue;
                }
                error("AD: Unknown operator for postfix expression. op: " + form.terms[index].op +
                      " expr: " + value.to_string());
            }
            auto result = false;
            if (!is_func || form.terms.size() != 1) {
                result |= is_variable_active(form.primary.to_string());
            }
            // A member function called on `this` depends on its derivative.
            else if (is_member_function(form.primary.to_string())) {
                result = true;
            }
            if (is_func) {
                const auto call = form.terms.back().value;
                for (std::size_t index = 1; index < call.size(); ++index) {
                    result |= is_active(call.child(index));
                }
            }
            return result;
        }
        auto result = false;
        for (std::size_t index = 0; index < value.size(); ++index) {
            result |= is_active(value.child(index));
        }
        return result;
    }

    // The type of a function's value: its return type or its one named return's.
    static auto value_type(const ir_declaration& function) -> const type_id& {
        return function.named_returns.empty() ? function.type
                                              : function.named_returns.front().value.type;
    }

    // Whether a call of a declared function, or of a member function of a variable, gives a
    // value of a type without a derivative, such as `int`, and changes no argument.
    auto is_passive_call(const postfix_form& form) -> bool {
        const auto& terms = form.terms;
        if (terms.empty() || terms.size() > 2 || terms.back().op != "(") return false;
        auto functions = std::vector<ir_declaration*>{};
        auto names = std::vector<std::string>{};
        if (terms.size() == 1) {
            functions = lookup_function_declaration(form.primary.to_string());
        }
        else if (const auto* variable = find_variable_declaration(form.primary.to_string())) {
            auto* type = resolve(variable->decl).declaration;
            if (type == nullptr) return false;
            functions = lookup_member_function_declaration(*type, terms.front().value.to_string());
            names = type->template_names_in_scope;
        }
        if (functions.size() != 1) return false;
        const auto& function = *functions.front();
        if (function.named_returns.size() > 1) return false;
        const auto& type = value_type(function);
        return !type.empty() && !type.is_void() &&
            std::ranges::none_of(names, [&](const std::string& name) {
                return mentions_name(type, name);
            }) &&
            std::ranges::all_of(function.parameters, [](const parameter& value) {
                return value.passing == passing_style::in || value.passing == passing_style::in_ref ||
                    value.passing == passing_style::copy;
            }) &&
            !is_object_active(type.text, {});
    }

    // A UFCS call `x.f(args)` of a function that the type of variable `x` does not
    // have, or whose object is not a variable, as the call `f(x, args)`.
    auto free_call(node call) -> std::optional<node> {
        if (call.kind() != expression_kind::call ||
            call.child(0).kind() != expression_kind::member) {
            return std::nullopt;
        }
        const auto object = call.child(0).child(0);
        const auto name = call.child(0).child(1).to_string();
        if (lookup_special_function(name, call.size() - 1, true) != nullptr) return std::nullopt;
        if (object.is_identifier()) {
            const auto* variable = find_variable_declaration(object.to_string());
            if (variable == nullptr) return std::nullopt;
            if (auto* type = resolve(variable->decl).declaration;
                type != nullptr && !lookup_member_function_declaration(*type, name).empty()) {
                return std::nullopt;
            }
        }
        else if (is_postfix(object) && flatten(object).terms.back().op == ".") {
            // A member call on a member, which the member's type may have.
            return std::nullopt;
        }
        auto arguments = std::vector<std::string>{object.to_string()};
        for (std::size_t index = 1; index < call.size(); ++index) {
            arguments.push_back(call.child(index).to_string());
        }
        return parse(name + "(" + join(arguments) + ")");
    }

    // The value that resets the adjoint of variable `name`: `()` for one of a type.
    auto adjoint_zero(const std::string& name) -> std::string {
        const auto* variable = find_variable_declaration(name);
        return variable != nullptr && resolve(variable->decl).declaration != nullptr ? "()"
                                                                                     : "0.0";
    }

    // The derivative of a passive scalar, where an expression needs one.
    [[nodiscard]] auto zero_derivative() const -> std::string {
        return is_taylor() ? fwd_ad_type + "()" : "0.0";
    }

    auto get_fwd_ad_type(const std::string& type) -> std::string {
        return ad_type(type, fwd_suffix, fwd_ad_type);
    }

    auto get_rws_ad_type(const std::string& type) -> std::string {
        return ad_type(type, rws_suffix, rws_ad_type);
    }

    auto lookup_special_function(const std::string& name, std::size_t arguments, bool is_member)
        -> const special_function* {
        for (const auto& function : special_functions()) {
            if (function.name == name && function.arguments == arguments &&
                function.is_member == is_member) {
                return &function;
            }
        }
        return nullptr;
    }

    auto parent_of(const ir_declaration& value) const -> ir_declaration* {
        const auto found = parents_->find(&value);
        return found == parents_->end() ? nullptr : found->second;
    }

    auto add_as_differentiated(ir_declaration& value) -> void {
        stack.back().diff_done.push_back(&value);
        differentiated_->emplace(value.symbol, options_key());
    }

    auto add_for_differentiation(ir_declaration& value) -> void {
        const auto* parent = parent_of(value);
        // An @autodiff declaration with these options, or a member of one, has its derivative,
        // as has one that another use with these options differentiated.
        if (has_same_autodiff(value) || (parent != nullptr && has_same_autodiff(*parent)) ||
            differentiated_->contains({value.symbol, options_key()})) {
            return;
        }
        for (auto item = stack.rbegin(); item != stack.rend(); ++item) {
            const auto scope = blocks(*item->decl);
            if (parent != nullptr && std::find(scope.begin(), scope.end(), parent) != scope.end()) {
                if (std::find(item->diff_request.begin(), item->diff_request.end(), &value) ==
                    item->diff_request.end()) {
                    item->diff_request.push_back(&value);
                }
                return;
            }
        }
        error("AD: Alpha limitation: `" + value.name + "` is declared outside the types and "
              "namespaces that enclose the @autodiff type");
    }

    auto has_same_autodiff(const ir_declaration& value) const -> bool {
        const auto uses = autodiff_arguments(value);
        return std::any_of(uses.begin(), uses.end(), [&](const auto& arguments) {
            const auto other = parse_autodiff_options(arguments);
            return other.error.empty() && other.fwd_suffix == fwd_suffix &&
                other.rws_suffix == rws_suffix && other.order == order_ &&
                other.reverse == reverse_;
        });
    }

    auto add_member(const ir_declaration& target, std::string text,
                    const ir_declaration* before = nullptr) -> void {
        additions.push_back({target.symbol, before ? before->symbol : invalid_symbol,
                             std::move(text), span});
    }

    auto enter_function(const ir_declaration& function) -> void {
        temporary_count_ = 0;
        function_names_.clear();
        for (const auto& parameter : function.parameters) function_names_.push_back(parameter.name);
        for (const auto& named : function.named_returns) function_names_.push_back(named.value.name);
        if (function.function_statements) {
            ir_detail::visit_statements(function.function_statements->statements,
                                        [&](const statement& value) {
                if (const auto* form = std::get_if<statement::declaration_form>(&value.form);
                    form && form->declaration) {
                    function_names_.push_back(form->declaration->name);
                }
                // A statement parameter and a for loop's parameter are names of the function.
                if (const auto* form = std::get_if<statement::block_form>(&value.form)) {
                    for (const auto& parameter : form->parameters) {
                        function_names_.push_back(parameter.value.name);
                    }
                }
                if (const auto* form = std::get_if<statement::loop_form>(&value.form);
                    form && form->range_parameter) {
                    function_names_.push_back(form->range_parameter->name);
                }
            });
        }
        restored_.clear();
        assigned_.clear();
        unnamed_return = false;
        out_parameters.clear();
        stack.back().variables.emplace_back();
    }

    // A name of the function that a derivative also declares for another
    // name's derivative, `x_d` beside `x`.
    auto check_derivative_names() -> void {
        auto names = function_names_;
        if (unnamed_return) names.push_back("r");
        for (const auto& name : function_names_) {
            for (const auto* suffix : {&fwd_suffix, &rws_suffix}) {
                if (suffix == &rws_suffix && !reverse_) continue;
                if (!name.ends_with(*suffix) || name.size() == suffix->size()) continue;
                const auto base = name.substr(0, name.size() - suffix->size());
                if (std::ranges::find(names, base) != names.end()) {
                    error("AD: `" + name + "` is also the name of the derivative of `" + base +
                          "` - rename it");
                }
            }
        }
    }

    // A variable whose value the backprop pass restores to an earlier one.
    auto add_restored(const std::string& name) -> void { restored_.push_back(name); }

    [[nodiscard]] auto is_restored(const std::string& name) const -> bool {
        return std::find(restored_.begin(), restored_.end(), name) != restored_.end();
    }

    // A variable that holds a value: a parameter, an initialized local, or one assigned since.
    auto add_assigned(const std::string& name) -> void { assigned_.push_back(name); }

    [[nodiscard]] auto is_assigned(const std::string& name) const -> bool {
        return std::find(assigned_.begin(), assigned_.end(), name) != assigned_.end();
    }

    // The number of assignments recorded, for `was_assigned`.
    [[nodiscard]] auto assigned_count() const -> std::size_t { return assigned_.size(); }

    // Whether a variable held a value when `count` assignments were recorded; a member
    // always holds one.
    [[nodiscard]] auto was_assigned(const std::string& name, std::size_t count) -> bool {
        const auto end = assigned_.begin() + static_cast<std::ptrdiff_t>(count);
        return std::find(assigned_.begin(), end, name) != end ||
            lookup_variable_declaration(name).is_member;
    }

    // Forgets the assignments recorded after the first `count`.
    auto restore_assigned(std::size_t count) -> void {
        assigned_.resize(std::min(count, assigned_.size()));
    }

    auto leave_function() -> void { stack.back().variables.pop_back(); }

    // The variables a block or loop declares, which are visible only in it, as are
    // their assignments.
    class block_scope final {
    public:
        explicit block_scope(context& value)
            : ctx_{value}, assigned_{value.assigned_count()} {
            ctx_.stack.back().variables.emplace_back();
        }
        block_scope(const block_scope&) = delete;
        auto operator=(const block_scope&) -> block_scope& = delete;
        ~block_scope() {
            const auto& declared = ctx_.stack.back().variables.back();
            const auto declared_here = [&](const std::string& name) {
                return std::any_of(declared.begin(), declared.end(),
                                   [&](const auto& variable) { return variable.name == name; });
            };
            auto& assigned = ctx_.assigned_;
            const auto first = assigned.begin() +
                static_cast<std::ptrdiff_t>(std::min(assigned_, assigned.size()));
            assigned.erase(std::remove_if(first, assigned.end(), declared_here), assigned.end());
            ctx_.stack.back().variables.pop_back();
        }

    private:
        context& ctx_;
        std::size_t assigned_;
    };

    auto push_stack(ir_declaration& value) -> void { stack.push_back({&value}); }

    auto pop_stack() -> void;

    // Whether another use, with other options, generated a derivative type of `type`
    // with the name this one generates.
    [[nodiscard]] auto has_other_derivative_type(const ir_declaration& type) const -> bool {
        const auto name = [](const std::string& key) {
            // The key is `fwd rws order[ reverse]`.
            const auto first = key.find(' ');
            const auto second = key.find(' ', first + 1);
            return key.ends_with(" reverse") ? "b" + key.substr(first + 1, second - first - 1)
                                             : "d" + key.substr(0, first);
        };
        const auto key = options_key();
        for (auto item = differentiated_->lower_bound({type.symbol, ""});
             item != differentiated_->end() && item->first == type.symbol; ++item) {
            if (item->second != key && name(item->second) == name(key)) return true;
        }
        return false;
    }

    auto finish() -> void {
        while (!stack.empty()) pop_stack();
    }

private:
    int order_ = 1;
    bool reverse_ = false;
    int temporary_count_ = 0;
    std::vector<std::string> function_names_;
    std::vector<std::string> restored_;
    std::vector<std::string> assigned_;
    const std::unordered_map<const ir_declaration*, ir_declaration*>* parents_;
    differentiated_set* differentiated_;
    std::vector<diagnostic>* diagnostics_;
    expression_grammar grammar_;

    [[nodiscard]] auto options_key() const -> std::string {
        return fwd_suffix + " " + rws_suffix + " " + std::to_string(order_) +
            (reverse_ ? " reverse" : "");
    }
    std::list<parsed_expression> parsed_;
    // The namespace aliases `qualified_scope` is following.
    chain<const ir_declaration*> namespace_aliases_;

    auto ad_type(const std::string& type, const std::string& suffix, const std::string& ad,
                 bool is_argument = false) -> std::string {
        if (type == "double") return ad;
        const auto resolved = resolve(type);
        if (resolved.declaration == nullptr) {
            // A Taylor polynomial of a template parameter's type has no name; a template
            // argument keeps its type.
            if (is_taylor() && !is_argument && is_dependent(resolved.text)) {
                error("AD: Alpha limitation: a type that names a template parameter, with "
                      "order=: " + type);
            }
            // The derivative of a specialization of a Cpp1 template, such as
            // `std::vector<point>`, has its arguments' derivative types.
            const auto parsed = parse_type(resolved.text);
            if (parsed.kind == type_kind::name &&
                std::ranges::any_of(parsed.components, &type_name_component::has_arguments)) {
                auto result = std::string{parsed.is_global ? "::" : ""};
                for (const auto& component : parsed.components) {
                    if (&component != &parsed.components.front()) result += "::";
                    result += component.identifier;
                    if (!component.has_arguments) continue;
                    auto arguments = std::vector<std::string>{};
                    for (const auto& argument : component.arguments) {
                        arguments.push_back(argument.kind == type_kind::expression
                            ? argument.text : ad_type(argument.text, suffix, ad, true));
                    }
                    result += "<" + join(arguments) + ">";
                }
                return result;
            }
            // The derivative of each floating-point type is the active type.
            return replace_words(resolved.text, floating_types(), ad);
        }
        // A Cpp2 type, or an alias of one: differentiate it too. The derivative of a
        // specialization is the derivative template's specialization with the same arguments.
        add_for_differentiation(*resolved.declaration);
        auto result = resolved.qualifier + resolved.declaration->name + suffix;
        if (resolved.has_arguments) {
            for (const auto& argument : resolved.arguments) {
                if (ad_type(argument, suffix, ad, true) != argument) {
                    error("AD: Alpha limitation: a template argument that has a derivative type: " +
                          type);
                }
            }
            result += "<" + join(resolved.arguments) + ">";
        }
        return result;
    }
};

// Forward code, and reverse code split into the primal pass and the backward
// pass, which is built in reverse.
struct diff_code final {
    const context* ctx = nullptr;
    std::string fwd;
    std::string rws_primal;
    std::string rws_backprop;

    auto add_forward(const std::string& value) -> void {
        if (ctx->is_forward()) fwd += value;
    }
    auto add_reverse_primal(const std::string& value) -> void {
        if (ctx->is_reverse()) rws_primal += value;
    }
    auto add_reverse_backprop(const std::string& value) -> void {
        if (ctx->is_reverse()) rws_backprop = value + rws_backprop;
    }
    // As upstream, plain text goes to the forward code only.
    auto operator+=(const std::string& value) -> diff_code& {
        fwd += value;
        return *this;
    }
    auto append(const diff_code& other) -> void {
        fwd += other.fwd;
        rws_primal += other.rws_primal;
        rws_backprop = other.rws_backprop + rws_backprop;
    }
};

struct names final {
    std::string primal;
    std::string fwd;
    std::string rws;
    bool active = false;
};

class expression_handler final {
public:
    explicit expression_handler(context& value) : ctx{value}, diff{&value} {}

    context& ctx;
    diff_code diff;
    std::string primal_expr;
    std::string fwd_expr;
    // The backprop statements, in which `_rb_` is the result's adjoint.
    std::string rws_expr;
    // The adjoint of a name, which an assignment to it updates.
    std::string rws_name;
    // Assigns the value before its derivative, as an `out` parameter is initialized.
    bool value_first = false;

    auto prepare_backprop(const std::string& rhs_b, const std::string& lhs,
                          const std::string& lhs_d, const std::string& lhs_b) const -> std::string {
        auto result = replace_all(rhs_b, "_r_", lhs);
        result = replace_all(std::move(result), "_rd_", lhs_d);
        return replace_all(std::move(result), "_rb_", lhs_b);
    }

    auto prepare_backprop(const std::string& rhs_b, const std::string& lhs) const -> std::string {
        return prepare_backprop(rhs_b, lhs, lhs + ctx.fwd_suffix, lhs + ctx.rws_suffix);
    }

    auto gen_assignment(const std::string& lhs, const std::string& lhs_d, const std::string& lhs_b,
                        const std::string& rhs, const std::string& rhs_d,
                        const std::string& rhs_b) -> void {
        if (value_first) diff.add_forward(lhs + " = " + rhs + ";\n");
        diff.add_forward(lhs_d + " = " + rhs_d + ";\n");
        if (!value_first) diff.add_forward(lhs + " = " + rhs + ";\n");
        if (ctx.is_taylor()) diff.add_reverse_primal(lhs_d + " = " + rhs_d + ";\n");
        diff.add_reverse_primal(lhs + " = " + rhs + ";\n");
        // A discarded value has no adjoint.
        if (lhs == "_") return;
        diff.add_reverse_backprop(lhs_b + " = " + ctx.adjoint_zero(lhs) + ";\n");
        diff.add_reverse_backprop(prepare_backprop(rhs_b, lhs, lhs_d, lhs_b));
    }

    auto gen_assignment(const std::string& lhs, const std::string& lhs_d,
                        const std::string& lhs_b) -> void {
        gen_assignment(lhs, lhs_d, lhs_b, primal_expr, fwd_expr, rws_expr);
    }

    auto gen_assignment(const std::string& lhs) -> void {
        gen_assignment(lhs, suffixed(lhs, ctx.fwd_suffix), suffixed(lhs, ctx.rws_suffix));
    }

    auto gen_declaration(const std::string& lhs, const std::string& lhs_d,
                         const std::string& lhs_b, const std::string& rhs,
                         const std::string& rhs_d, const std::string& rhs_b,
                         const std::string& type, const std::string& type_d,
                         const std::string& type_b) -> void {
        diff.add_forward(lhs_d + ": " + type_or_wildcard(type_d) + " = " + rhs_d + ";\n");
        diff.add_forward(lhs + ": " + type_or_wildcard(type) + " = " + rhs + ";\n");
        if (ctx.is_taylor()) {
            diff.add_reverse_primal(lhs_d + ": " + type_or_wildcard(type_d) + " = " + rhs_d + ";\n");
        }
        // A typed adjoint, which may be an `int` one, is value-initialized.
        diff.add_reverse_primal(lhs_b + ": " + type_or_wildcard(type_b) +
                                (type_b.empty() ? " = 0.0;\n" : " = ();\n"));
        diff.add_reverse_primal(lhs + ": " + type_or_wildcard(type) + " = " + rhs + ";\n");
        diff.add_reverse_backprop(lhs_b + " = 0.0;\n");
        diff.add_reverse_backprop(prepare_backprop(rhs_b, lhs, lhs_d, lhs_b));
    }

    auto gen_declaration(const std::string& lhs, const std::string& type) -> void {
        gen_declaration(lhs, lhs + ctx.fwd_suffix, lhs + ctx.rws_suffix, primal_expr, fwd_expr,
                        rws_expr, type, ctx.get_fwd_ad_type(type), ctx.get_rws_ad_type(type));
    }

    // A temporary of the type of its value and of its derivative's, which `int` operands
    // keep, where a `double` would not take them without narrowing. A zero derivative
    // `()` has the active type.
    auto gen_declaration(const std::string& lhs) -> void {
        const auto zero = fwd_expr.empty() || fwd_expr == "()";
        gen_declaration(lhs, lhs + ctx.fwd_suffix, lhs + ctx.rws_suffix, primal_expr, fwd_expr,
                        rws_expr, "", zero ? ctx.get_fwd_ad_type("double") : "", "");
    }

    auto append(const expression_handler& other) -> void { diff.append(other.diff); }

    auto handle_expression_list(node call) -> std::vector<names> {
        auto result = std::vector<names>{};
        for (std::size_t index = 1; index < call.size(); ++index) {
            result.push_back(handle_expression_term(call.child(index)));
        }
        return result;
    }

    auto handle_expression_term(node term) -> names {
        if (term.is_identifier()) {
            const auto primal = term.to_string();
            auto fwd = primal + ctx.fwd_suffix;
            auto rws = primal + ctx.rws_suffix;
            const auto decl = ctx.lookup_variable_declaration(primal);
            if (decl.is_member) {
                fwd = "this" + ctx.fwd_suffix + "." + fwd;
                rws = "this" + ctx.rws_suffix + "." + rws;
            }
            if (decl.is_active) return {primal, fwd, rws, true};
            return {primal, "", "", false};
        }
        // An argument's passing keyword, `out y`, passes its derivative the same way; its
        // adjoint is passed `inout`.
        if (term.kind() == expression_kind::argument && term.size() == 1) {
            const auto keyword = term.token(term.value->op) + " ";
            auto inner = handle_expression_term(term.child(0));
            inner.primal = keyword + inner.primal;
            if (inner.active) inner.fwd = keyword + inner.fwd;
            return inner;
        }
        if (term.kind() == expression_kind::group) {
            if (term.size() != 1) {
                ctx.error("Can not handle multiple expressions. " + term.to_string());
                return {"error", "", "", false};
            }
            if (term.child(0).kind() == expression_kind::assignment) {
                ctx.error("Can not handle assign expr inside of expression. " +
                          term.child(0).to_string());
                return {"error", "", "", false};
            }
            auto inner = handle_expression_term(term.child(0));
            // A passive group keeps its parentheses.
            if (!inner.active) inner.primal = term.to_string();
            return inner;
        }
        // A data member, `p.x`, is passed itself, as an `inout` argument must be.
        if (const auto access = is_postfix(term) && !ctx.is_reverse() &&
                std::ranges::all_of(flatten(term).terms,
                                    [](const auto& value) { return value.op == "."; });
            access && ctx.is_active(term)) {
            auto handler = expression_handler{ctx};
            handler.traverse(term);
            append(handler);
            return {handler.primal_expr, handler.fwd_expr, "", true};
        }
        if (ctx.is_active(term)) {
            auto handler = expression_handler{ctx};
            handler.traverse(term);
            const auto temporary = ctx.gen_temporary();
            handler.gen_declaration(temporary);
            append(handler);
            return {temporary, temporary + ctx.fwd_suffix, temporary + ctx.rws_suffix, true};
        }
        return {term.to_string(), "", "", false};
    }

    // The derivative of variable `name`, which is a member of `this` derivative for a
    // data member.
    auto member_derivative(const std::string& name, const std::string& suffix) -> std::string {
        const auto* variable = ctx.find_variable_declaration(name);
        return (variable != nullptr && variable->is_member ? "this" + suffix + "." : "") + name +
            suffix;
    }

    auto handle_function_call(const postfix_form& form, bool has_return) -> void {
        const auto& terms = form.terms;
        auto is_func = true;
        for (std::size_t index = 0; index < terms.size(); ++index) {
            if (terms[index].op == ".") continue;
            if (terms[index].op == "(" && index + 1 == terms.size()) continue;
            is_func = false;
        }
        const auto text = terms.empty() ? form.primary.to_string()
            : node{form.primary.tree, terms.back().value.value}.to_string();
        if (!is_func || terms.empty() || terms.back().op != "(") {
            ctx.error("AD: Postfix expressions are only handled for function calls, or member "
                      "function calls. Do not know how to handle: " + text);
            return;
        }
        if (ctx.is_passive_call(form)) {
            primal_expr = text;
            fwd_expr = "()";
            return;
        }
        auto object = std::string{};
        auto object_d = std::string{};
        auto object_b = std::string{};
        auto function_name = std::string{};
        auto args = std::vector<names>{};
        if (terms.size() != 1) {
            object = form.primary.to_string();
            object_d = member_derivative(object, ctx.fwd_suffix);
            object_b = member_derivative(object, ctx.rws_suffix);
        }
        else {
            function_name = form.primary.to_string();
        }
        for (std::size_t index = 0; index < terms.size(); ++index) {
            if (terms[index].op == ".") {
                const auto name = terms[index].value.to_string();
                if (index + 2 == terms.size()) {
                    function_name = name;
                }
                else {
                    object += "." + name;
                    object_d += "." + name + ctx.fwd_suffix;
                }
            }
            else {
                args = handle_expression_list(terms[index].value);
            }
        }
        // A function the program declares is called, though it has a special function's name.
        const auto declared = object.empty() && !ctx.lookup_function_declaration(function_name).empty();
        if (!declared && handle_special_function(object, object_d, object_b, function_name, args)) {
            return;
        }
        // A declared function takes a derivative for each active parameter: a passive argument
        // of one passes a copy, converted as an argument is, with a zero derivative, and an
        // active argument of a passive one passes none.
        const auto callee = callee_parameters(object, function_name);
        // An omitted argument is the parameter's default, which the derivative has not.
        for (auto index = args.size(); callee && index < callee->size(); ++index) {
            const auto* value = (*callee)[index].default_value;
            const auto parsed = value != nullptr ? ctx.root(*value) : std::nullopt;
            if (!parsed) break;
            args.push_back(handle_expression_term(*parsed));
        }
        if (callee && callee->size() == args.size()) {
            for (std::size_t index = 0; index < args.size(); ++index) {
                auto& arg = args[index];
                const auto& type = (*callee)[index].type;
                const auto active = (*callee)[index].active;
                if (!active) arg.active = false;
                // A scalar's derivative is the active type, or of its own type when it
                // names a template parameter.
                const auto type_d = ctx.get_fwd_ad_type(type);
                if (!active || arg.active || (type_d != ctx.fwd_ad_type && type_d != type)) {
                    continue;
                }
                auto handler = expression_handler{ctx};
                handler.primal_expr = "unchecked_narrow<" + type + ">(" + arg.primal + ")";
                handler.fwd_expr = "()";
                const auto temporary = ctx.gen_temporary();
                handler.gen_declaration(temporary, type);
                append(handler);
                arg = {temporary, temporary + ctx.fwd_suffix, temporary + ctx.rws_suffix, true};
            }
        }
        // A reverse call takes each adjoint `inout`; a repeated argument passes a copy, whose
        // adjoint does not alias the first one's.
        for (std::size_t index = 0; ctx.is_reverse() && index < args.size(); ++index) {
            auto& arg = args[index];
            if (!arg.active || std::none_of(args.begin(), args.begin() + index,
                    [&](const names& other) { return other.active && other.rws == arg.rws; })) {
                continue;
            }
            auto handler = expression_handler{ctx};
            handler.primal_expr = arg.primal;
            handler.rws_expr = arg.rws + " += _rb_;\n";
            const auto temporary = ctx.gen_temporary();
            handler.gen_declaration(temporary);
            append(handler);
            arg = {temporary, temporary + ctx.fwd_suffix, temporary + ctx.rws_suffix, true};
        }
        if (object.find('.') != std::string::npos) {
            ctx.error("AD: can not handle nested member function calls: " + text);
            return;
        }

        auto call_primal = std::string{};
        auto call_fwd = std::string{};
        auto call_rws = std::string{};
        auto ret_temp = std::string{};
        if (has_return) {
            ret_temp = ctx.gen_temporary();
            call_fwd += ret_temp + " := ";
        }
        if (!object.empty()) {
            call_primal += object + ".";
            call_fwd += object + ".";
            call_rws += object + ".";
        }
        call_primal += function_name + "(";
        call_fwd += function_name + ctx.fwd_suffix + "(";
        call_rws += function_name + ctx.rws_suffix + "(";
        if (!object.empty()) {
            call_fwd += object_d + ", ";
            call_rws += object_b + ", ";
        }
        else if (ctx.is_member_function(function_name)) {
            // A call of a member function on `this` passes this function's `this` derivative.
            call_fwd += "this" + ctx.fwd_suffix + ", ";
            call_rws += "this" + ctx.rws_suffix + ", ";
        }
        for (const auto& arg : args) {
            call_primal += arg.primal + ", ";
            call_fwd += arg.primal + ", ";
            call_rws += arg.primal + ", ";
            if (arg.active) {
                call_fwd += arg.fwd + ", ";
                call_rws += arg.rws + ", ";
            }
        }

        if (!has_return && ctx.is_reverse()) {
            // The backprop call would need the arguments as they were before the call.
            ctx.error("AD: Alpha limitation: reverse mode for calls without a return value: " +
                      text);
            return;
        }
        if (!has_return) {
            call_primal += ");\n";
            call_fwd += ");\n";
            call_rws += ");\n";
            diff.add_forward(call_fwd);
            diff.add_reverse_primal(call_primal);
            diff.add_reverse_backprop(call_rws);
            return;
        }
        auto functions = std::vector<ir_declaration*>{};
        if (!object.empty()) {
            const auto object_decl = ctx.lookup_variable_declaration(object);
            auto* type = ctx.resolve(object_decl.decl).declaration;
            if (type == nullptr) {
                ctx.error("AD: Could not find type declaration for `" + object + " with type " +
                          object_decl.decl + "`.\n"
                          "    If cpp2 object: this is an alpha limitation, please declare its "
                          "type in this type or a namespace enclosing it, by its unqualified "
                          "name.\n"
                          "    If cpp function: please add a special handling for this member "
                          "function.");
                return;
            }
            functions = context::lookup_member_function_declaration(*type, function_name);
            ctx.add_for_differentiation(*type);
            if (functions.empty()) {
                ctx.error("AD: Could not find member function declaration for `" +
                          function_name + "`.");
                return;
            }
        }
        else {
            functions = ctx.lookup_function_declaration(function_name);
            if (function_name.find(generated_name_prefix) != std::string::npos) {
                ctx.error("AD: Alpha limitation: a function expression");
                return;
            }
            if (functions.empty()) {
                ctx.error("AD: Could not find function declaration for `" + function_name + "`.\n"
                          "    If cpp2 function: this is an alpha limitation, please declare it "
                          "in this type or a namespace enclosing it.\n"
                          "    If cpp function: please add a special handling for this "
                          "function.");
                return;
            }
            if (functions.size() != 1) {
                ctx.error("AD: No handling for overload resultion is currently implemented.");
                return;
            }
            ctx.add_for_differentiation(*functions.front());
        }
        auto ret_name = std::string{"r"};
        const auto& returns = functions.front()->named_returns;
        if (returns.size() > 1) ctx.error("AD: Expecting single return.");
        if (!returns.empty()) ret_name = returns.back().value.name;

        call_rws += "_rb_, ";
        call_primal += ")";
        call_fwd += ");\n";
        call_rws += ");\n";
        diff.add_forward(call_fwd);
        primal_expr = call_primal;
        // A call that may change its arguments runs once: the derivative returns its value.
        const auto& parameters = functions.front()->parameters;
        if (std::any_of(parameters.begin(), parameters.end(), [](const auto& value) {
                return value.passing != passing_style::in && value.passing != passing_style::in_ref &&
                    value.passing != passing_style::copy;
            })) {
            if (ctx.is_reverse()) {
                ctx.error("AD: Alpha limitation: reverse mode for a call that may change its "
                          "arguments: " + text);
                return;
            }
            primal_expr = ret_temp + "." + ret_name;
        }
        fwd_expr = ret_temp + "." + ret_name + ctx.fwd_suffix;
        rws_expr = "_ = " + call_rws;
    }

    // A parameter of a called function, of the type the caller passes, and whether
    // it takes a derivative.
    struct callee_parameter final {
        std::string type;
        bool active = false;
        const parsed_expression* default_value = nullptr;
    };

    // The parameters, without `this`, of the function a call names, when the program
    // declares one function of that name. A member function of a specialization takes
    // a derivative of a parameter whose type names a template parameter.
    auto callee_parameters(const std::string& object, const std::string& name)
        -> std::optional<std::vector<callee_parameter>> {
        auto functions = std::vector<ir_declaration*>{};
        auto template_names = std::vector<std::string>{};
        auto words = std::unordered_map<std::string, std::string>{};
        if (object.empty()) {
            functions = ctx.lookup_function_declaration(name);
        }
        else if (const auto* variable = ctx.find_variable_declaration(object)) {
            const auto type = ctx.resolve(variable->decl);
            if (type.declaration != nullptr) {
                functions = context::lookup_member_function_declaration(*type.declaration, name);
                template_names = type.declaration->template_names_in_scope;
                const auto& parameters = type.declaration->template_parameters;
                for (std::size_t index = 0;
                     index < parameters.size() && index < type.arguments.size(); ++index) {
                    words.emplace(parameters[index].name, type.arguments[index]);
                }
            }
        }
        if (functions.size() != 1) return std::nullopt;
        auto result = std::vector<callee_parameter>{};
        for (const auto& parameter : functions.front()->parameters) {
            if (parameter.name == "this") continue;
            const auto type = type_or_wildcard(parameter.type);
            const auto dependent = std::ranges::any_of(template_names,
                [&](const std::string& value) { return mentions_name(parameter.type, value); });
            result.push_back({replace_words(type, words),
                              dependent || ctx.is_object_active(type, {}),
                              parameter.default_value.empty() ? nullptr : &parameter.default_value});
        }
        return result;
    }

    auto handle_special_function(const std::string& object, const std::string& object_d,
                                 const std::string& object_b, const std::string& function_name,
                                 const std::vector<names>& args) -> bool {
        const auto* function = ctx.lookup_special_function(function_name, args.size(),
                                                           !object.empty());
        if (function == nullptr) return false;
        auto code_primal = ctx.is_taylor() ? function->primal_higher_order : function->primal;
        auto code_fwd = ctx.is_taylor() ? function->fwd_higher_order : function->fwd;
        auto code_rws = function->rws;
        // `TODO` marks a derivative the table does not have yet.
        if (ctx.is_reverse() && code_rws == "TODO") {
            ctx.error("AD: Alpha limitation: no derivative of `" + function_name +
                      "` in this mode.");
            return true;
        }
        if (!object.empty()) {
            code_primal = replace_all(replace_all(code_primal, "_od_", object_d), "_o_", object);
            code_fwd = replace_all(replace_all(code_fwd, "_od_", object_d), "_o_", object);
            code_rws = replace_all(replace_all(replace_all(code_rws, "_od_", object_d), "_ob_",
                                               object_b), "_o_", object);
        }
        for (std::size_t index = 0; index < args.size(); ++index) {
            const auto number = std::to_string(index + 1);
            const auto& arg = args[index];
            const auto arg_fwd = arg.active ? arg.fwd : ctx.zero_derivative();
            code_primal = replace_all(code_primal, "_a" + number + "_", arg.primal);
            code_primal = replace_all(code_primal, "_ad" + number + "_", arg_fwd);
            code_fwd = replace_all(code_fwd, "_a" + number + "_", arg.primal);
            code_fwd = replace_all(code_fwd, "_ad" + number + "_", arg_fwd);
            code_rws = replace_all(code_rws, "_a" + number + "_", arg.primal);
            code_rws = replace_all(code_rws, "_ad" + number + "_", arg_fwd);
            code_rws = replace_all(code_rws, "_ab" + number + "_", arg.rws);
        }
        primal_expr = std::move(code_primal);
        fwd_expr = std::move(code_fwd);
        rws_expr = std::move(code_rws);
        return true;
    }

    auto traverse(node value) -> void {
        value = ctx.member_of_this(value);
        if (value.kind() != expression_kind::name && value.kind() != expression_kind::assignment &&
            !ctx.is_active(value)) {
            // A passive expression has a zero derivative.
            primal_expr = value.to_string();
            fwd_expr = "()";
            return;
        }
        switch (value.kind()) {
        case expression_kind::assignment:
            ctx.error("AD: Assign expressions are not yet handled.");
            return;
        case expression_kind::binary: {
            const auto& op = value.op_before(1);
            if (op == "+" || op == "-") return additive(value);
            if (op == "*" || op == "/" || op == "%") return multiplicative(value);
            ctx.error("AD: " + binary_kind(op) + " expressions are not yet handled.");
            return;
        }
        case expression_kind::is_as:
            ctx.error("AD: Is as expressions are not yet handled.");
            return;
        case expression_kind::prefix: return prefix(value);
        case expression_kind::name:
        case expression_kind::group:
        case expression_kind::literal: return primary(value);
        default: break;
        }
        if (is_postfix(value)) return postfix(value);
        ctx.error("AD: Unknown primary expression kind: " + value.to_string());
    }

    static auto binary_kind(const std::string& op) -> std::string {
        if (op == "||") return "Logical or";
        if (op == "&&") return "Logical and";
        if (op == "|") return "Bit or";
        if (op == "^") return "Bit xor";
        if (op == "&") return "Bit and";
        if (op == "==" || op == "!=") return "Equality or";
        if (op == "<=>") return "Compare or";
        if (op == "<<" || op == ">>") return "Shift or";
        return "Relational";
    }

private:
    static auto suffixed(const std::string& name, const std::string& suffix) -> std::string {
        return name == "_" ? name : name + suffix;
    }

    auto additive(node value) -> void {
        auto first_fwd = true;
        auto op = std::string{"+"};
        auto fwd = std::string{};
        auto rws = std::string{};
        auto primal = std::string{};
        for (std::size_t index = 0; index < value.size(); ++index) {
            if (index != 0) {
                op = value.op_before(index);
                primal += " " + op + " ";
            }
            const auto var = handle_expression_term(value.child(index));
            if (var.active) {
                if (first_fwd) fwd += op == "-" ? "-" + var.fwd : var.fwd;
                else fwd += op + " " + var.fwd;
                rws += var.rws + " " + op + "= _rb_;\n";
                first_fwd = false;
            }
            primal += var.primal;
        }
        primal_expr = std::move(primal);
        fwd_expr = std::move(fwd);
        rws_expr = std::move(rws);
    }

    auto multiplicative(node value) -> void {
        // A Taylor operand without a derivative takes part as a zero polynomial.
        const auto taylor_fwd = [&](const names& var) {
            return var.active ? var.fwd : ctx.zero_derivative();
        };
        auto var_a = handle_expression_term(value.child(0));
        for (std::size_t index = 1; index < value.size(); ++index) {
            auto var_b = handle_expression_term(value.child(index));
            const auto& op = value.op_before(index);
            auto fwd = std::string{};
            auto rws = std::string{};
            auto primal = std::string{};
            const auto active = var_a.active || var_b.active;
            if (ctx.is_taylor() && active) {
                var_a.fwd = taylor_fwd(var_a);
                var_b.fwd = taylor_fwd(var_b);
            }
            if (!active) {
                // A passive product has no derivative, so it needs no temporary.
                primal = var_a.primal + " " + op + " " + var_b.primal;
                fwd = "()";
            }
            else if (op == "*") {
                if (ctx.is_taylor()) {
                    fwd = var_a.fwd + "..mul(" + var_b.fwd + ", " + var_a.primal + ", " +
                        var_b.primal + ")";
                    if (var_a.active) {
                        rws += var_a.rws + " += " + var_b.fwd + "..mul(_rb_, " + var_b.primal +
                            ", _r_);\n";
                    }
                    if (var_b.active) {
                        rws += var_b.rws + " += " + var_a.fwd + "..mul(_rb_, " + var_a.primal +
                            ", _r_);\n";
                    }
                }
                else {
                    if (var_a.active) {
                        fwd += var_b.primal + " * " + var_a.fwd;
                        rws += var_a.rws + " += " + var_b.primal + " * _rb_;\n";
                    }
                    if (var_b.active) {
                        if (!fwd.empty()) fwd += " + ";
                        fwd += var_a.primal + " * " + var_b.fwd;
                        rws += var_b.rws + " += " + var_a.primal + " * _rb_;\n";
                    }
                }
                primal = var_a.primal + " * " + var_b.primal;
            }
            else if (op == "/") {
                if (ctx.is_taylor()) {
                    fwd = var_a.fwd + ".div(" + var_b.fwd + ", " + var_a.primal + ", " +
                        var_b.primal + ")";
                    if (var_a.active) {
                        rws += var_a.rws + " += _rb_.div(" + var_b.fwd + ", _r_, " +
                            var_b.primal + ");\n";
                    }
                    if (var_b.active) {
                        rws += var_b.rws + " -= " + var_a.fwd + ".mul(_rb_, " + var_a.primal +
                            ", _r_).div(" + var_b.fwd + ".mul(" + var_b.fwd + ", " +
                            var_b.primal + ", " + var_b.primal + "), " + var_a.primal +
                            " * _r_, " + var_b.primal + " * " + var_b.primal + ");\n";
                    }
                }
                else {
                    if (var_a.active) {
                        fwd += var_a.fwd + " / " + var_b.primal;
                        rws = var_a.rws + " += _rb_ / " + var_b.primal + ";\n";
                    }
                    if (var_b.active) {
                        if (!fwd.empty()) fwd += " + ";
                        fwd += "-" + var_a.primal + " * " + var_b.fwd + " / (" + var_b.primal +
                            " * " + var_b.primal + ")";
                        rws += var_b.rws + " -= " + var_a.primal + " * _rb_ / (" +
                            var_b.primal + " * " + var_b.primal + ");\n";
                    }
                }
                primal = var_a.primal + " / " + var_b.primal;
            }
            else {
                ctx.error("unkown multiplicative operator '" + op + "'");
            }

            if (index + 1 == value.size()) {
                primal_expr = std::move(primal);
                fwd_expr = std::move(fwd);
                rws_expr = std::move(rws);
            }
            else if (!active) {
                var_a.primal = std::move(primal);
            }
            else {
                var_a.primal = ctx.gen_temporary();
                var_a.fwd = var_a.primal + ctx.fwd_suffix;
                var_a.rws = var_a.primal + ctx.rws_suffix;
                var_a.active = var_a.active || var_b.active;
                gen_declaration(var_a.primal, var_a.fwd, var_a.rws, primal, fwd, rws, "", "", "");
            }
        }
    }

    auto prefix(node value) -> void {
        const auto ops = value.child(0).value->first - value.value->first;
        if (ops != 1) {
            ctx.error("AD: Can only handle one prefix operation. Expression is: " +
                      value.to_string());
        }
        if (ctx.is_reverse()) {
            ctx.error("AD: Alpha limitation: no reverse mode for prefix operators.");
        }
        auto handler = expression_handler{ctx};
        handler.traverse(value.child(0));
        append(handler);
        const auto& op = value.token(value.value->first);
        primal_expr = op + handler.primal_expr;
        fwd_expr = handler.fwd_expr == "()" ? "()" : op + handler.fwd_expr;
    }

    auto postfix(node value) -> void {
        if (const auto call = ctx.free_call(value)) return traverse(*call);
        const auto form = flatten(value);
        auto is_func = false;
        for (std::size_t index = 0; index < form.terms.size(); ++index) {
            if (form.terms[index].op == ".") continue;
            if (form.terms[index].op == "(" && index + 1 == form.terms.size()) {
                is_func = true;
                continue;
            }
            ctx.error("AD: Unknown operator for postfix expression. op: " + form.terms[index].op +
                      " expr: " + value.to_string());
        }
        if (is_func) {
            handle_function_call(form, true);
            return;
        }
        if (ctx.is_reverse()) {
            ctx.error("AD: Alpha limitation: no reverse mode for member access: " +
                      value.to_string());
        }
        auto access = form.primary.to_string();
        auto access_d = member_derivative(access, ctx.fwd_suffix);
        // A member of a Cpp1 type, such as `std::pair`'s `first`, keeps its name in the
        // derivative, whose type is a specialization of the same template; a member of a
        // Cpp2 type, or of a value of unknown type, has the suffix.
        auto type = std::string{};
        if (const auto* variable = ctx.find_variable_declaration(access)) type = variable->decl;
        for (const auto& term : form.terms) {
            const auto name = term.value.to_string();
            auto suffix = ctx.fwd_suffix;
            auto member_type = std::string{};
            if (!type.empty() && type != "_" && !ctx.is_dependent(type)) {
                const auto* declaration = ctx.resolve(type).declaration;
                if (declaration == nullptr) {
                    suffix.clear();
                }
                else if (declaration->template_parameters.empty()) {
                    for (const auto& member : declaration->members) {
                        if (member.kind == declaration_kind::object && member.name == name) {
                            member_type = type_or_wildcard(member.type);
                        }
                    }
                }
            }
            type = std::move(member_type);
            access += term.op + name;
            access_d += term.op + name + suffix;
        }
        primal_expr = std::move(access);
        fwd_expr = std::move(access_d);
    }

    auto primary(node value) -> void {
        if (value.kind() == expression_kind::name) {
            primal_expr = value.to_string();
            fwd_expr = suffixed(primal_expr, ctx.fwd_suffix);
            rws_name = suffixed(primal_expr, ctx.rws_suffix);
            const auto decl = ctx.lookup_variable_declaration(primal_expr);
            if (decl.is_member) {
                fwd_expr = "this" + ctx.fwd_suffix + "." + fwd_expr;
                rws_name = "this" + ctx.rws_suffix + "." + rws_name;
            }
            if (decl.is_active) rws_expr = rws_name + " += _rb_;\n";
            // A passive variable has a zero derivative.
            else if (primal_expr != "_") fwd_expr = "()";
        }
        else if (value.kind() == expression_kind::group) {
            if (value.size() == 0) {
                primal_expr = fwd_expr = "()";
            }
            else if (value.size() == 1 && value.child(0).kind() != expression_kind::assignment) {
                traverse(value.child(0));
                primal_expr = "(" + primal_expr + ")";
                if (fwd_expr != "()") fwd_expr = "(" + fwd_expr + ")";
            }
            else {
                ctx.error("AD: Do not know how to handle non empty expression list inside of "
                          "primary_expression: " + value.to_string());
            }
        }
        else {
            // A literal has no adjoint, so it has no backprop statement.
            primal_expr = value.to_string();
            fwd_expr = "()";
        }
    }
};

class statement_handler final {
public:
    statement_handler(context& value, const ir_declaration& function)
        : ctx{value}, diff{&value}, function_{&function} {}

    context& ctx;
    diff_code diff;
    std::vector<std::string> overwritten;
    bool overwrite_push_pop = false;
    // The last statement of the function body, where reverse mode allows a return.
    const statement* last = nullptr;
    // Generates only the primal pass, recording nothing, for a block whose
    // backprop pass reruns it.
    bool plain = false;
    // Generates the assertions, which a block's rerun in the backprop pass
    // leaves to its primal pass.
    bool checks = true;
    // The assignments recorded before a branch, after which its block saves
    // only the variables that held a value.
    std::optional<std::size_t> assigned_before;

    // Errors are reported on the statement they are found in.
    auto traverse(const statement& value) -> void {
        const auto saved_span = ctx.span;
        if (value.span.begin.line != 0) ctx.span = value.span;
        traverse_statement(value);
        ctx.span = saved_span;
    }

    auto traverse_statement(const statement& value) -> void {
        switch (value.kind) {
        case statement_kind::declaration_statement: {
            const auto& form = value.as<statement::declaration_form>();
            if (!form.declaration) return expression_statement(form.text);
            const auto& declaration = *form.declaration;
            if (declaration.is_named_return) return;
            // A local `==` constant is passive, and the derivatives declare it as written.
            const auto value = declaration.initializer.empty() ? declaration.alias
                                                               : declaration.initializer.source();
            if (declaration.kind == declaration_kind::object && declaration.is_alias &&
                declaration.template_parameters.empty() && !value.empty()) {
                const auto text = declaration.name + ": " + type_or_wildcard(declaration.type) +
                    " == " + value + ";\n";
                diff.add_forward(text);
                diff.add_reverse_primal(text);
                ctx.add_variable_declaration(declaration.name, type_or_wildcard(declaration.type),
                                             false);
                return;
            }
            if (declaration.kind != declaration_kind::object || declaration.is_alias) {
                ctx.error("AD: Do not know how to handle declaration: " + form.text.source());
                return;
            }
            return object(declaration);
        }
        case statement_kind::destructuring_statement:
            ctx.error("AD: destructuring declarations are not supported");
            return;
        case statement_kind::expression:
            return expression_statement(value.as<statement::expression_form>().text);
        case statement_kind::discard_statement: {
            // `_ = value`, which upstream sees as an assignment.
            if (const auto parsed = ctx.parse(
                    "_ = " + value.as<statement::expression_form>().text.source())) {
                expression(*parsed);
            }
            return;
        }
        case statement_kind::return_statement: {
            // The backprop pass follows the primal pass, so a reverse derivative
            // cannot return before the end.
            if (ctx.is_reverse() && &value != last) {
                ctx.error("AD: Alpha limitation: no reverse mode for a return before the end "
                          "of the function.");
            }
            const auto& text = value.as<statement::expression_form>().text;
            if (!text.empty()) {
                if (const auto parsed = ctx.root(text)) return_value(*parsed);
            }
            if (&value != last) diff.add_forward("return;\n");
            return;
        }
        case statement_kind::block: {
            const auto& form = value.as<statement::block_form>();
            if (form.parameters.empty()) return compound(form.body);
            if (form.body.size() == 1 && is_loop(*form.body.front())) {
                return loop(*form.body.front(), form.parameters);
            }
            ctx.error("AD: Statement parameters are only handled on loops.");
            return;
        }
        case statement_kind::if_statement: return if_statement(value.as<statement::if_form>());
        case statement_kind::while_statement:
        case statement_kind::do_statement:
        case statement_kind::for_statement: return loop(value, {});
        case statement_kind::break_statement:
        case statement_kind::continue_statement: {
            if (ctx.is_reverse()) {
                ctx.error("AD: Alpha limitation: no reverse mode for break or continue.");
            }
            const auto& label = value.as<statement::jump_form>().label;
            diff += std::string{value.kind == statement_kind::break_statement ? "break" : "continue"} +
                (label.empty() ? "" : " " + label) + ";\n";
            return;
        }
        case statement_kind::contract_statement: {
            // The derivative checks an assertion where the function does, in
            // the forward or the primal pass.
            const auto& form = value.as<statement::contract_form>();
            if (form.is_unevaluated() || !checks) return;
            auto check = std::string{"assert"};
            if (!form.group.empty() || !form.flags.empty()) {
                check += "<" + (form.group.empty() ? std::string{"_"} : form.group.source());
                for (const auto& flag : form.flags) check += ", " + flag.source();
                check += ">";
            }
            check += "(" + form.condition.source() +
                (form.message.empty() ? "" : ", " + form.message.source()) + ");\n";
            diff.add_forward(check);
            diff.add_reverse_primal(check);
            return;
        }
        case statement_kind::try_statement:
        case statement_kind::using_declaration:
        case statement_kind::defer_statement:
        case statement_kind::unsafe_block:
            ctx.error("AD: Do not know how to handle this kind of statement.");
            return;
        }
    }

    // A named return's initializer, which the derivative assigns where the body begins.
    auto named_return(const initialized_parameter& value) -> void {
        if (value.initializer.empty()) return;
        if (const auto parsed = ctx.parse(value.value.name + " = " + value.initializer.source())) {
            assignment(*parsed);
        }
    }

    // A function's `= value;` body, which is `{ return value; }`, or `{ value; }` in a
    // function without a return value.
    auto expression_body(const parsed_expression& text, bool returns) -> void {
        if (!returns) return expression_statement(text);
        if (const auto parsed = ctx.root(text)) return_value(*parsed);
    }

    // A block's primal pass saves the variables declared before it that the
    // block overwrites; its backprop pass restores them, reruns the block to
    // record what the block's backprop needs, and runs that backprop.
    auto compound(const statement_list& statements) -> void {
        const auto scope = context::block_scope{ctx};
        auto handler = statement_handler{ctx, *function_};
        handler.plain = true;
        handler.checks = checks;
        auto rerun = statement_handler{ctx, *function_};
        rerun.overwrite_push_pop = true;
        rerun.checks = false;
        const auto assigned = assigned_before.value_or(ctx.assigned_count());
        // The rerun is traversed even when unused, which numbers temporaries as upstream.
        // Each statement's rerun sees the assignments recorded before it, as its primal does.
        for (const auto& value : statements) {
            const auto before = ctx.assigned_count();
            handler.traverse(*value);
            ctx.restore_assigned(before);
            rerun.traverse(*value);
        }
        // A nested block's handler has dropped the names it declares, so a name it
        // shadows is still the outer variable's here.
        for (const auto& value : statements) {
            if (value->kind != statement_kind::declaration_statement) continue;
            const auto& declaration = value->as<statement::declaration_form>().declaration;
            if (declaration) std::erase(handler.overwritten, declaration->name);
        }
        add_overwritten(handler.overwritten);
        // A variable without a value before the block has none to save.
        std::erase_if(handler.overwritten, [&](const std::string& name) {
            return !ctx.was_assigned(name, assigned);
        });
        diff.add_forward("{\n" + handler.diff.fwd + "}\n");
        if (plain) {
            diff.add_reverse_primal("{\n" + handler.diff.rws_primal + "}\n");
            return;
        }
        auto pushes = std::string{};
        auto pops = std::string{};
        for (const auto& name : handler.overwritten) {
            const auto variable = ctx.lookup_variable_declaration(name);
            ctx.add_restored(name);
            pushes += "cpp2::ad_stack::push<" + variable.decl + ">(" + name + ");";
            // The stack pops the last push first.
            pops = name + " = cpp2::ad_stack::pop<" + variable.decl + ">();" + pops;
        }
        diff.add_reverse_primal("{\n" + pushes + handler.diff.rws_primal + "}\n");
        diff.add_reverse_backprop("{\n" + pops + rerun.diff.rws_primal + rerun.diff.rws_backprop +
                                  "}\n");
    }

private:
    const ir_declaration* function_;

    auto return_value(node value) -> void {
        if (ctx.passive_return) {
            diff.add_forward("r = " + value.to_string() + ";\n");
            diff.add_reverse_primal("r = " + value.to_string() + ";\n");
            return;
        }
        auto handler = expression_handler{ctx};
        handler.traverse(value);
        handler.gen_assignment("r");
        diff.append(handler.diff);
    }

    static auto is_loop(const statement& value) -> bool {
        return value.kind == statement_kind::while_statement ||
            value.kind == statement_kind::do_statement ||
            value.kind == statement_kind::for_statement;
    }

    // As upstream, every if has an else branch, and an `else if` is a compound
    // holding the nested if. In reverse mode the primal pass records the branch
    // taken, and the backprop pass pops it to run that branch's backprop.
    auto if_statement(const statement::if_form& form) -> void {
        const auto assigned = ctx.assigned_count();
        auto then_branch = statement_handler{ctx, *function_};
        then_branch.plain = plain;
        then_branch.checks = checks;
        then_branch.assigned_before = assigned;
        then_branch.compound(form.body);
        auto else_branch = statement_handler{ctx, *function_};
        else_branch.plain = plain;
        else_branch.checks = checks;
        else_branch.assigned_before = assigned;
        else_branch.compound(form.else_body);
        add_overwritten(then_branch.overwritten);
        add_overwritten(else_branch.overwritten);
        const auto& then_diff = then_branch.diff;
        const auto& else_diff = else_branch.diff;
        const auto condition = form.condition.source();
        if (form.is_constexpr) {
            const auto head = "if constexpr " + condition;
            diff.add_forward(head + then_diff.fwd + "else " + else_diff.fwd);
            diff.add_reverse_primal(head + then_diff.rws_primal + "else " + else_diff.rws_primal);
            diff.add_reverse_backprop(head + then_diff.rws_backprop + "else " +
                                      else_diff.rws_backprop);
            return;
        }
        diff.add_forward("if " + condition + then_diff.fwd + "else " + else_diff.fwd);
        if (plain) {
            diff.add_reverse_primal("if " + condition + then_diff.rws_primal + "else " +
                                    else_diff.rws_primal);
            return;
        }
        if (!ctx.is_reverse()) return;
        // The branch is pushed after it runs, so it is popped before the branch's own pops.
        const auto taken = ctx.gen_temporary();
        diff.add_reverse_primal(taken + ": bool = " + condition + ";\nif " + taken + " " +
                                then_diff.rws_primal + "else " + else_diff.rws_primal +
                                "cpp2::ad_stack::push<bool>(" + taken + ");\n");
        diff.add_reverse_backprop("if cpp2::ad_stack::pop<bool>() " + then_diff.rws_backprop +
                                  "else " + else_diff.rws_backprop);
    }

    auto add_overwritten(const std::vector<std::string>& names) -> void {
        for (const auto& name : names) {
            if (std::find(overwritten.begin(), overwritten.end(), name) == overwritten.end()) {
                overwritten.push_back(name);
            }
        }
    }

    auto handle_stmt_parameters(const std::vector<initialized_parameter>& parameters) -> diff_code {
        auto result = diff_code{&ctx};
        for (const auto& parameter : parameters) {
            const auto& name = parameter.value.name;
            const auto type = type_or_wildcard(parameter.value.type);
            const auto style = passing_name(parameter.value.passing);
            const auto active = ctx.is_object_active(type, parameter.initializer.source());
            auto init = std::string{};
            auto init_d = std::string{};
            if (!parameter.initializer.empty()) {
                if (const auto parsed = ctx.root(parameter.initializer)) {
                    auto handler = expression_handler{ctx};
                    handler.traverse(*parsed);
                    // The initializer's temporaries are declared before the statement.
                    diff.append(handler.diff);
                    init = " = " + handler.primal_expr;
                    if (active) init_d = " = " + handler.fwd_expr;
                }
            }
            result.add_forward(style + " " + name + " : " + type + init + ", ");
            result.add_reverse_primal(style + " " + name + " : " + type + init + ", ");
            if (active) {
                result.add_forward(style + " " + name + ctx.fwd_suffix + " : " +
                                   ctx.get_fwd_ad_type(type) + init_d + ", ");
            }
            ctx.add_variable_declaration(name, type, active);
            if (!parameter.initializer.empty()) ctx.add_assigned(name);
        }
        return result;
    }

    auto object(const statement::declaration_data& declaration) -> void {
        const auto& lhs = declaration.name;
        auto type = type_or_wildcard(declaration.type);
        auto initializer = declaration.initializer.source();
        const auto has_initializer = !declaration.initializer.empty();
        if (type == "_" && !has_initializer) {
            ctx.error("AD: A deduced declaration requires an initializer: " + lhs);
            return;
        }
        // `p := point()` declares a local of the type it constructs, as `p: point =
        // point()` does, and `q := p` or `q := make()` one of the Cpp2 type of the value.
        const auto may_construct = type != "_" && has_initializer &&
            (std::isalpha(static_cast<unsigned char>(initializer.front())) != 0 ||
             initializer.front() == '_' || initializer.front() == '(') &&
            initializer.back() == ')';
        if (auto value = may_construct ? ctx.constructed(initializer) : std::nullopt;
            value && ctx.resolve(type).declaration != nullptr &&
            ctx.resolve(value->first).declaration == ctx.resolve(type).declaration) {
            initializer = std::move(value->second);
        }
        if (type == "_") {
            if (auto value = ctx.constructed(initializer)) {
                std::tie(type, initializer) = std::move(*value);
            }
            // A copy of a variable has its type, so its adjoint has the variable's
            // adjoint type.
            else if (const auto parsed = ctx.parse(initializer)) {
                if (auto value = ctx.value_type_of(*parsed);
                    value != "_" && !value.empty() &&
                    (ctx.resolve(value).declaration != nullptr || parsed->is_identifier())) {
                    type = std::move(value);
                }
            }
        }
        const auto active = ctx.is_object_active(type, initializer);
        // Reverse mode adds the adjoints of a copy with `+=`, which a Cpp1
        // type such as `std::vector<double>` does not have.
        if (active && ctx.is_reverse() && type != "_" && ctx.resolve(type).declaration == nullptr &&
            !floating_types().contains(ctx.resolve(type).text)) {
            ctx.error("AD: Alpha limitation: reverse mode for a local of type `" + type +
                      "`, which is neither a floating-point type nor a type declared in this "
                      "file: " + lhs);
            return;
        }
        if (active) {
            const auto fwd_ad_type = ctx.get_fwd_ad_type(type);
            // A deduced active variable has the active scalar type, which its
            // adjoint and saved values are declared with.
            const auto rws_ad_type = ctx.get_rws_ad_type(type == "_" ? "double" : type);
            auto prim_init = std::string{};
            auto fwd_init = std::string{};
            if (has_initializer) {
                if (const auto parsed = ctx.parse(initializer)) {
                    auto handler = expression_handler{ctx};
                    handler.traverse(*parsed);
                    if (handler.fwd_expr != "()") ctx.check_value_type(type, *parsed);
                    diff.append(handler.diff);
                    prim_init = " = " + handler.primal_expr;
                    fwd_init = " = " + handler.fwd_expr;
                    // The reset keeps a call's `inout` adjoint argument from being a last
                    // use; an adjoint of a type, which may not be assignable, is discarded.
                    diff.add_reverse_backprop(rws_ad_type == ctx.rws_ad_type
                        ? lhs + ctx.rws_suffix + " = 0.0;\n"
                        : "_ = " + lhs + ctx.rws_suffix + ";\n");
                    diff.add_reverse_backprop(handler.prepare_backprop(handler.rws_expr, lhs));
                    if (type == "_" && handler.fwd_expr == "()") {
                        // A deduced type initialized from a literal.
                        fwd_init = " = " + ctx.get_fwd_ad_type("double") + "()";
                    }
                }
            }
            // A local without a value is initialized before its derivative, as an `out`
            // argument pair is, in the order they are declared.
            if (!has_initializer) diff.add_forward(lhs + " : " + type + ";\n");
            diff.add_forward(lhs + ctx.fwd_suffix + " : " + fwd_ad_type + fwd_init + ";\n");
            if (has_initializer) diff.add_forward(lhs + " : " + type + prim_init + ";\n");
            diff.add_reverse_primal(lhs + ctx.rws_suffix + " : " + rws_ad_type + " = ();\n");
            diff.add_reverse_primal(lhs + " : " + type + prim_init + ";\n");
        }
        else {
            auto text = lhs + ": " + type;
            if (has_initializer) text += " = " + initializer;
            text += ";\n";
            diff.add_forward(text);
            diff.add_reverse_primal(text);
        }
        ctx.add_variable_declaration(lhs, active && type == "_" ? "double" : type, active);
        if (has_initializer) ctx.add_assigned(lhs);
    }

    auto expression_statement(const parsed_expression& text) -> void {
        // An empty statement, such as the `;` that ends a do loop.
        if (text.source().find_first_not_of(" \t\r\n;") == std::string::npos) return;
        if (const auto parsed = ctx.root(text)) expression(*parsed);
    }

    auto expression(node value) -> void {
        if (value.kind() == expression_kind::assignment) return assignment(value);
        if (const auto call = ctx.free_call(value)) return expression(*call);
        if (is_postfix(value)) {
            const auto form = flatten(value);
            auto is_func = false;
            for (std::size_t index = 0; index < form.terms.size(); ++index) {
                if (form.terms[index].op == ".") continue;
                if (form.terms[index].op == "(" && index + 1 == form.terms.size()) {
                    is_func = true;
                    continue;
                }
                ctx.error("AD: Unknown operator for standalone postfix expression. op: " +
                          form.terms[index].op + " expr: " + value.to_string());
            }
            if (!is_func) {
                ctx.error("AD: Postfix expressions are only handled for function calls, or "
                          "member function calls. Do not know how to handle: " +
                          value.to_string());
                return;
            }
            auto handler = expression_handler{ctx};
            handler.handle_function_call(form, false);
            handler.diff += handler.fwd_expr + "\n";
            handler.diff += handler.primal_expr + "\n";
            diff.append(handler.diff);
            return;
        }
        const auto kind = value.kind() == expression_kind::binary
            ? (value.op_before(1) == "+" || value.op_before(1) == "-" ? std::string{"Additive"}
               : value.op_before(1) == "*" || value.op_before(1) == "/" ||
                       value.op_before(1) == "%"
                   ? std::string{"Multiplicative"}
                   : expression_handler::binary_kind(value.op_before(1)))
            : value.kind() == expression_kind::prefix ? std::string{"Prefix"}
            : value.kind() == expression_kind::is_as ? std::string{"Is as"}
            : std::string{"Primary"};
        ctx.error("AD: " + kind + " expressions are not yet handled as standalone statements.");
    }

    auto assignment(node value) -> void {
        const auto lhs = ctx.member_of_this(value.child(0));
        const auto rhs = value.child(1);
        auto active = ctx.is_active(lhs);
        if (lhs.to_string() == "_") active = ctx.is_active(rhs) || active;
        // An active value stored in a member of an object of a type declared
        // elsewhere, a Cpp1 or an included one, would lose its derivative.
        if (!active && lhs.kind() == expression_kind::member && ctx.is_active(rhs)) {
            const auto root = flatten(lhs).primary;
            if (root.kind() == expression_kind::name && root.to_string() != "this") {
                const auto type = ctx.lookup_variable_declaration(root.to_string()).decl;
                if (type != "_" && ctx.resolve(type).declaration == nullptr) {
                    ctx.error("AD: Alpha limitation: an active value stored in a member of `" +
                              root.to_string() + "`, whose type `" + type + "` is not declared "
                              "in this file, would have no derivative: " + value.to_string());
                    return;
                }
            }
        }
        if (!active) {
            diff.add_forward(value.to_string() + ";\n");
            diff.add_reverse_primal(value.to_string() + ";\n");
            return;
        }
        // `a op= b` differentiates as `a = a op (b)`.
        if (const auto op = value.token(value.value->op); op != "=") {
            if (op != "+=" && op != "-=" && op != "*=" && op != "/=") {
                ctx.error("AD: Compound assignments are not yet handled: " + value.to_string());
                return;
            }
            const auto desugared = parsed_expression{lhs.to_string() + " = " + lhs.to_string() +
                " " + std::string{op.substr(0, 1)} + " (" + rhs.to_string() + ")", value.tree->grammar};
            if (const auto parsed = ctx.root(desugared)) assignment(*parsed);
            return;
        }
        auto h_lhs = expression_handler{ctx};
        h_lhs.traverse(lhs);
        auto h = expression_handler{ctx};
        h.traverse(rhs);
        const auto& name = h_lhs.primal_expr;
        if (lhs.is_identifier() && h.fwd_expr != "()") {
            ctx.check_value_type(ctx.lookup_variable_declaration(name).decl, rhs);
        }
        const auto is_variable = lhs.is_identifier() && name != "_";
        const auto reads_self = is_variable ? rhs.mentions(name)
                                            : rhs.to_string().find(name) != std::string::npos;
        // Overwriting a value saves it for the backprop of the statements that read it.
        const auto saves = is_variable && (reads_self || ctx.is_assigned(name)) &&
            overwrite_push_pop;
        auto type = std::string{};
        if (saves) {
            type = ctx.lookup_variable_declaration(name).decl;
            diff.add_reverse_primal("cpp2::ad_stack::push<" + type + ">(" + name + ");");
        }
        if (reads_self && ctx.is_reverse()) {
            const auto t_b = ctx.gen_temporary() + ctx.rws_suffix;
            h.gen_assignment(name, h_lhs.fwd_expr, t_b);
            diff.append(h.diff);
            diff.add_reverse_backprop(h_lhs.rws_name + " = " + ctx.adjoint_zero(name) + ";\n");
            diff.add_reverse_backprop(t_b + " := " + h_lhs.rws_name + ";\n");
        }
        else {
            // An `out` parameter or a local without a value, which the right side does not
            // read, is initialized before its derivative, in the order they are declared.
            h.value_first = is_variable && !reads_self &&
                (std::find(ctx.out_parameters.begin(), ctx.out_parameters.end(), name) !=
                     ctx.out_parameters.end() ||
                 !ctx.was_assigned(name, ctx.assigned_count()));
            h.gen_assignment(name, h_lhs.fwd_expr, h_lhs.rws_name);
            diff.append(h.diff);
        }
        if (saves) {
            diff.add_reverse_backprop(name + " = cpp2::ad_stack::pop<" + type + ">();");
            ctx.add_restored(name);
        }
        if (is_variable) {
            add_overwritten({name});
            ctx.add_assigned(name);
        }
    }

    static auto reverse_next(context& ctx, const std::string& expression) -> std::string {
        if (expression.find("+=") != std::string::npos) return replace_all(expression, "+=", "-=");
        if (expression.find("-=") != std::string::npos) return replace_all(expression, "-=", "+=");
        ctx.error("AD: Do not know how to reverse: " + expression);
        return "Error";
    }

    auto loop(const statement& value, const std::vector<initialized_parameter>& parameters)
        -> void {
        const auto& form = value.as<statement::loop_form>();
        const auto scope = context::block_scope{ctx};
        const auto diff_params = handle_stmt_parameters(parameters);
        const auto is_while = value.kind == statement_kind::while_statement;
        const auto is_do = value.kind == statement_kind::do_statement;
        if (ctx.is_reverse()) {
            ctx.error("AD: Alpha limitation: no reverse mode for while, do while or for.");
        }
        const auto& next = form.next.source();
        const auto label = form.label.empty() ? std::string{} : form.label + ": ";
        // `next` takes one expression, which has no room for a derivative's update.
        if (const auto parsed = next.empty() || ctx.is_reverse() ? std::nullopt : ctx.parse(next);
            parsed && ctx.is_active(*parsed)) {
            ctx.error("AD: Alpha limitation: a next expression with an active value: " + next);
        }
        if (is_while) {
            if (!parameters.empty()) diff.add_forward("(" + diff_params.fwd + ")");
            diff += label + "while " + form.condition.source() + " ";
            if (!next.empty()) diff += "next " + next + " ";
            compound(form.body);
            return;
        }
        if (is_do) {
            if (!parameters.empty()) diff.add_forward("(" + diff_params.fwd + ")");
            diff += label + "do ";
            compound(form.body);
            if (!next.empty()) diff += "next " + next + " ";
            diff += "while " + form.condition.source() + ";";
            return;
        }
        if (!form.range_parameter) {
            ctx.error("AD: A for loop requires a parameter.");
            return;
        }
        const auto& range = form.condition.source();
        const auto& parameter = *form.range_parameter;
        const auto style = passing_name(parameter.passing);
        const auto& name = parameter.name;
        const auto type = type_or_wildcard(parameter.type);
        // A passive range, such as a `std::vector<int>`, has no derivative to iterate.
        if (const auto parsed = ctx.parse(range); !ctx.is_reverse() && parsed &&
            !ctx.is_active(*parsed)) {
            if (!parameters.empty()) diff.add_forward("(" + diff_params.fwd + ")");
            diff += label + "for " + range + " ";
            if (!next.empty()) diff += "next " + next + " ";
            diff += "do (" + style + " " + name + ": " + type + ") ";
            ctx.add_variable_declaration(name, type, false);
            compound(form.body);
            return;
        }
        // An active range's derivative is the range's name with the suffix.
        if (const auto parsed = ctx.parse(range); !ctx.is_reverse() && parsed &&
            !parsed->is_identifier()) {
            ctx.error("AD: Alpha limitation: a for loop over an active range that is not a "
                      "variable: " + range);
            return;
        }
        // A data member's derivative is a member of `this` derivative.
        const auto* range_variable = ctx.find_variable_declaration(range);
        const auto range_derivative = [&](const std::string& suffix) {
            return (range_variable && range_variable->is_member ? "this" + suffix + "." : "") +
                range + suffix;
        };
        auto rws = std::string{"("};
        auto rws_restore = std::string{};
        diff.add_forward("(");
        diff.add_reverse_primal("{\n");
        if (!parameters.empty()) {
            for (const auto& current : parameters) {
                if (current.initializer.empty()) continue;
                const auto current_type = type_or_wildcard(current.value.type);
                diff.add_reverse_primal(current.value.name + ": " + current_type + " = " +
                                        current.initializer.source() + ";\n");
                rws_restore += "cpp2::ad_stack::push<" + current_type + ">(" +
                    current.value.name + ");\n";
                rws += passing_name(current.value.passing) + " " + current.value.name + ": " +
                    current_type + " = cpp2::ad_stack::pop<" + current_type + ">(), ";
            }
            diff.add_forward(diff_params.fwd);
        }
        diff.add_forward("copy " + name + ctx.fwd_suffix + "_iter := " +
                         range_derivative(ctx.fwd_suffix) + ".begin())\n");
        // The iterator advances in `next`, or, since `next` is one expression, where it is
        // read when the loop has its own `next`.
        const auto iter = name + ctx.fwd_suffix + "_iter";
        diff.add_forward(label + "for " + range + " next " + (next.empty() ? "(" + iter + "++)" : next));
        rws += "copy " + name + ctx.rws_suffix + "_iter := " + range_derivative(ctx.rws_suffix) +
            ".rbegin())\n";
        rws += "for std::ranges::reverse_view(" + range + ") next (";
        diff.add_reverse_primal("for " + range + " next (");
        if (!next.empty()) {
            diff.add_reverse_primal(next + ", ");
            // Only reverse mode runs the `next` statement backwards.
            if (ctx.is_reverse()) rws += reverse_next(ctx, next) + ", ";
        }
        diff.add_forward(" do (" + style + " " + name + ": " + type + ") {\n");
        rws += name + ctx.rws_suffix + "_iter++";
        rws += ") do (" + style + " " + name + ": " + type + ") {\n";
        rws += "(inout " + name + ctx.rws_suffix + " := " + name + ctx.rws_suffix + "_iter*)\n";
        diff.add_reverse_primal(") do (" + style + " " + name + ": " + type + ")");
        diff.add_forward("(" + style + " " + name + ctx.fwd_suffix + ": " +
                         ctx.get_fwd_ad_type(type) + " = " +
                         (next.empty() ? iter : "std::exchange(" + iter + ", std::next(" + iter +
                                                    "))") + "*)");
        ctx.add_variable_declaration(name, type, true);
        diff.add_reverse_backprop("}\n");
        compound(form.body);
        diff.add_forward("}\n");
        if (!next.empty() && ctx.is_reverse()) {
            diff.add_reverse_primal(reverse_next(ctx, next) + ";\n");
        }
        if (!plain) diff.add_reverse_primal(rws_restore);
        diff.add_reverse_primal("}\n");
        diff.add_reverse_backprop(rws);
    }
};

class declaration_handler final {
public:
    declaration_handler(context& value, ir_declaration& decl)
        : ctx{value}, decl_{&decl}, diff{&value} {}

    context& ctx;
    bool is_type_context = false;
    // A type differentiated because an @autodiff calls its members: the functions
    // that another @autodiff generated in it are not differentiated.
    bool is_requested = false;
    std::string diff_ad_type;

    auto traverse(ir_declaration& value) -> void {
        if (value.kind == declaration_kind::function) return function(value);
        if (value.kind == declaration_kind::type) return type(value);
        if (is_data_member(value)) return object(value);
    }

private:
    ir_declaration* decl_;
    diff_code diff;

    // The type a member function's `this` has: a class template's is specialized with its
    // parameters.
    static auto self_type(const ir_declaration& type) -> std::string {
        if (type.template_parameters.empty()) return type.name;
        auto arguments = std::vector<std::string>{};
        for (const auto& parameter : type.template_parameters) {
            arguments.push_back(parameter.name + (parameter.is_variadic ? "..." : ""));
        }
        return type.name + "<" + join(arguments) + ">";
    }

    static auto is_data_member(const ir_declaration& value) -> bool {
        return value.kind == declaration_kind::object && value.alias.empty() &&
            value.name != "this";
    }

    // In a namespace, where order matters, a derivative follows the declaration it
    // comes from, which is where it is reported; in a type it is added at the end.
    auto after(const ir_declaration& origin) const -> const ir_declaration* {
        if (decl_->kind == declaration_kind::type) return nullptr;
        const auto found = std::find_if(decl_->members.begin(), decl_->members.end(),
            [&](const ir_declaration& member) { return &member == &origin; });
        return found == decl_->members.end() || found + 1 == decl_->members.end()
            ? nullptr : &*(found + 1);
    }

    auto function(ir_declaration& f) -> void {
        // A constructor, assignment or destructor has none: the derivative type has its own.
        if (f.name == "operator=") return;
        const auto saved_span = std::exchange(ctx.span, f.span);
        if (f.name.starts_with("operator")) {
            ctx.error("AD: Alpha limitation: an operator function: " + f.name);
            ctx.span = saved_span;
            return;
        }
        if (f.deduction != return_deduction::none &&
            f.deduction != return_deduction::by_forwarding_typed) {
            // A derivative returns named values, which need a type.
            ctx.error("AD: Alpha limitation: a deduced return type, declare the return type of " +
                      f.name);
            ctx.span = saved_span;
            return;
        }
        if (!f.template_parameters.empty()) {
            ctx.error("AD: Alpha limitation: a function template: " + f.name);
            ctx.span = saved_span;
            return;
        }
        if (const auto pack = std::ranges::find_if(f.parameters, &parameter::is_variadic);
            pack != f.parameters.end()) {
            ctx.error("AD: Alpha limitation: a parameter pack: " + pack->name);
            ctx.span = saved_span;
            return;
        }
        ctx.enter_function(f);
        const auto unnamed_return = f.named_returns.empty() && !f.type.empty() && !f.type.is_void();
        ctx.unnamed_return = unnamed_return;
        ctx.passive_return = unnamed_return && !ctx.is_object_active(f.type.text, {});
        ctx.check_derivative_names();
        diff.add_forward("    " + f.name + ctx.fwd_suffix + ": (");
        diff.add_reverse_primal("    " + f.name + ctx.rws_suffix + ": (");

        for (const auto& parameter : f.parameters) {
            const auto& name = parameter.name;
            const auto fwd_style = passing_name(parameter.passing);
            const auto rws_style = std::string{"inout"};
            if (name == "this") {
                const auto fwd_ad_type = ctx.get_fwd_ad_type(self_type(*decl_));
                const auto rws_ad_type = ctx.get_rws_ad_type(self_type(*decl_));
                diff.add_forward(fwd_style + " " + name + ", ");
                diff.add_forward(fwd_style + " " + name + ctx.fwd_suffix + ": " + fwd_ad_type +
                                 ", ");
                diff.add_reverse_primal(fwd_style + " " + name + ", ");
                if (ctx.is_taylor()) {
                    diff.add_reverse_primal(fwd_style + " " + name + ctx.fwd_suffix + ": " +
                                            fwd_ad_type + ", ");
                }
                diff.add_reverse_primal(rws_style + " " + name + ctx.rws_suffix + ": " +
                                        rws_ad_type + ", ");
                continue;
            }
            const auto type = type_or_wildcard(parameter.type);
            const auto active = ctx.is_object_active(type, {});
            // An `out` parameter holds no value until the function assigns it.
            if (parameter.passing == passing_style::out) ctx.out_parameters.push_back(name);
            else ctx.add_assigned(name);
            diff.add_forward(fwd_style + " " + name + " : " + type + ", ");
            diff.add_reverse_primal(fwd_style + " " + name + " : " + type + ", ");
            if (active) {
                diff.add_forward(fwd_style + " " + name + ctx.fwd_suffix + " : " +
                                 ctx.get_fwd_ad_type(type) + ", ");
                if (ctx.is_taylor()) {
                    diff.add_reverse_primal(fwd_style + " " + name + ctx.fwd_suffix + " : " +
                                            ctx.get_fwd_ad_type(type) + ", ");
                }
                diff.add_reverse_primal(rws_style + " " + name + ctx.rws_suffix + " : " +
                                        ctx.get_rws_ad_type(type) + ", ");
            }
            ctx.add_variable_declaration(name, type, active);
        }

        if (unnamed_return) {
            diff.add_reverse_primal("inout r" + ctx.rws_suffix + ": " +
                                    ctx.get_rws_ad_type(f.type.text) + ", ");
        }
        else {
            for (const auto& named : f.named_returns) {
                diff.add_reverse_primal("inout " + named.value.name + ctx.rws_suffix + " : " +
                                        ctx.get_rws_ad_type(named.value.type.text) + " , ");
            }
        }
        // A function without returns has a derivative without returns.
        const auto returns_list = unnamed_return || !f.named_returns.empty() ? ") -> (" : "";
        diff.add_forward(returns_list);
        diff.add_reverse_primal(returns_list);
        if (unnamed_return) {
            diff.add_forward("r: " + f.type.text + " = (), r" + ctx.fwd_suffix + ": " +
                             ctx.get_fwd_ad_type(f.type.text) + " = (), ");
            diff.add_reverse_primal("r: " + f.type.text + " = (), ");
            if (ctx.is_taylor()) {
                diff.add_reverse_primal("r" + ctx.fwd_suffix + ": " +
                                        ctx.get_fwd_ad_type(f.type.text) + " = (), ");
            }
        }
        else {
            for (const auto& named : f.named_returns) {
                const auto& name = named.value.name;
                const auto& type = named.value.type.text;
                // As upstream, a `double` starts at `0.0`; another type is value-initialized.
                const auto zero = std::string{type == "double" ? " = 0.0, " : " = (), "};
                diff.add_forward("out " + name + " : " + type + zero);
                diff.add_forward("out " + name + ctx.fwd_suffix + " : " +
                                 ctx.get_fwd_ad_type(type) + zero);
                diff.add_reverse_primal("out " + name + " : " + type + zero);
                if (ctx.is_taylor()) {
                    diff.add_reverse_primal("out " + name + ctx.fwd_suffix + " : " +
                                            ctx.get_fwd_ad_type(type) + zero);
                }
                ctx.add_variable_declaration(name, type, ctx.is_object_active(type, {}));
            }
        }
        // The derivatives check the function's contracts, on the primal values.
        auto contracts = std::string{")"};
        for (const auto& contract : f.contracts) {
            contracts += contract.is_post ? " post" : " pre";
            if (!contract.group.empty() || !contract.flags.empty()) {
                contracts += "<" + (contract.group.empty() ? std::string{"_"} : contract.group.source());
                for (const auto& flag : contract.flags) contracts += ", " + flag.source();
                contracts += ">";
            }
            // A capture `x$` reads as its name `_N` in the condition.
            auto condition = std::string{};
            const auto& tokens = contract.condition.tree().tokens;
            for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
                if (index != 0) condition += tokens[index].leading;
                const auto capture = std::ranges::find(contract.captures, tokens[index].text,
                                                       &function_contract::capture::name);
                condition += capture == contract.captures.end() ? tokens[index].text
                    : "(" + capture->expression.source() + ")$";
            }
            contracts += "(" + condition +
                (contract.message.empty() ? "" : ", " + contract.message.source()) + ")";
        }
        diff.add_forward(contracts + " = {");
        diff.add_reverse_primal(contracts + " = {");

        if (!f.function_statements && f.body.empty()) {
            ctx.error("temporary alpha limitation: a differentiable function must have a "
                      "{}-enclosed body");
            ctx.leave_function();
            ctx.span = saved_span;
            diff = diff_code{&ctx};
            return;
        }
        auto body = statement_handler{ctx, f};
        body.overwrite_push_pop = true;
        for (const auto& named : f.named_returns) body.named_return(named);
        if (f.function_statements) {
            const auto& statements = f.function_statements->statements;
            if (!statements.empty()) body.last = statements.back().get();
            for (const auto& value : statements) body.traverse(*value);
        }
        else {
            body.expression_body(f.body, unnamed_return);
        }
        diff.add_forward(body.diff.fwd);
        diff.add_reverse_primal(body.diff.rws_primal);
        // The backprop pass restores overwritten values, so it keeps the returned ones,
        // and those of `inout` and `out` parameters and members, aside.
        auto returns = std::vector<std::string>{};
        if (unnamed_return) returns.emplace_back("r");
        for (const auto& named : f.named_returns) returns.push_back(named.value.name);
        for (const auto& parameter : f.parameters) {
            const auto output = parameter.passing == passing_style::inout ||
                parameter.passing == passing_style::out;
            if (output && parameter.name != "this") returns.push_back(parameter.name);
            if (!output || parameter.name != "this") continue;
            for (const auto& member : decl_->members) {
                if (member.kind == declaration_kind::object) returns.push_back(member.name);
            }
        }
        auto restore = std::string{};
        for (const auto& name : returns) {
            if (!ctx.is_restored(name)) continue;
            const auto saved = ctx.gen_temporary();
            diff.add_reverse_primal(saved + " := " + name + ";\n");
            restore += name + " = " + saved + ";\n";
        }
        // The adjoint argument of a `copy` parameter accumulates the caller's adjoint of a
        // value the call does not change, so the backprop pass of the assignments to the
        // parameter starts from zero and adds the caller's part back.
        auto add_back = std::string{};
        for (const auto& parameter : f.parameters) {
            const auto& name = parameter.name;
            if ((parameter.passing != passing_style::copy &&
                 parameter.passing != passing_style::move) ||
                std::find(body.overwritten.begin(), body.overwritten.end(), name) ==
                    body.overwritten.end() ||
                !ctx.is_variable_active(name) ||
                ctx.get_rws_ad_type(type_or_wildcard(parameter.type)) != ctx.rws_ad_type) {
                continue;
            }
            const auto saved = ctx.gen_temporary();
            diff.add_reverse_primal(saved + " := " + name + ctx.rws_suffix + ";\n" + name +
                                    ctx.rws_suffix + " = 0.0;\n");
            add_back += name + ctx.rws_suffix + " += " + saved + ";\n";
        }
        diff.add_reverse_primal(body.diff.rws_backprop);
        diff.add_reverse_primal(restore);
        diff.add_reverse_primal(add_back);
        diff.add_forward("}");
        diff.add_reverse_primal("}");
        ctx.leave_function();

        if (ctx.is_forward()) ctx.add_member(*decl_, diff.fwd, after(f));
        if (ctx.is_reverse()) ctx.add_member(*decl_, diff.rws_primal, after(f));
        diff = diff_code{&ctx};
        ctx.add_as_differentiated(f);
        ctx.span = saved_span;
    }

    auto object(ir_declaration& o) -> void {
        const auto saved_span = std::exchange(ctx.span, o.span);
        const auto type = type_or_wildcard(o.type);
        // A member's derivative and adjoint start at zero, as do those of the members its
        // initializer reads.
        const auto init = std::string{o.body.empty() ? "" : " = ()"};
        const auto text = ctx.is_forward()
            ? o.name + ctx.fwd_suffix + " : " + ctx.get_fwd_ad_type(type) + init + ";"
            : o.name + ctx.rws_suffix + " : " + ctx.get_rws_ad_type(type) + init + ";";
        if (is_type_context) diff_ad_type += "public " + text + "\n";
        else ctx.add_member(*decl_, text, after(o));
        ctx.add_variable_declaration(o.name, type, true, true);
        ctx.span = saved_span;
    }

    // The derivative type copies and moves memberwise where the type copies or moves.
    static auto copy_functions(const ir_declaration& t) -> std::string {
        auto result = std::string{};
        for (const auto& member : t.members) {
            if (member.name == "operator=" && member.parameters.size() == 2 &&
                member.parameters[1].name == "that") {
                result += "operator=: (" + passing_name(member.parameters[0].passing) +
                    " this, " + passing_name(member.parameters[1].passing) + " that) = {}\n";
            }
        }
        static const auto copyable = std::vector<std::string_view>{
            "basic_value", "copyable", "cpp1_rule_of_zero", "partially_ordered_value", "struct",
            "value", "weakly_ordered_value"};
        if (result.empty() && std::ranges::any_of(t.metaclasses, [](const std::string& name) {
                return std::ranges::find(copyable, name) != copyable.end();
            })) {
            result = "operator=: (out this, that) = {}\n";
        }
        return result.empty() ? result : "operator=: (implicit out this) = {}\n" + result;
    }

    auto type(ir_declaration& t) -> void {
        const auto saved_span = std::exchange(ctx.span, t.span);
        if (ctx.has_other_derivative_type(t)) {
            ctx.error("AD: " + t.name + " is differentiated by another @autodiff with other "
                      "options and the same suffix; give one of them another suffix");
            ctx.span = saved_span;
            return;
        }
        ctx.push_stack(t);
        auto handler = declaration_handler{ctx, t};
        handler.is_type_context = true;
        handler.is_requested = is_requested;
        // A member function may read a data member declared after it.
        for (const auto& member : t.members) {
            if (is_data_member(member)) {
                ctx.add_variable_declaration(member.name, type_or_wildcard(member.type), true, true);
            }
        }
        for (auto& member : t.members) {
            if (!is_requested || !member.is_generated || member.kind != declaration_kind::function) {
                handler.traverse(member);
            }
        }
        ctx.pop_stack();
        ctx.add_as_differentiated(t);
        // Generated even when empty, as the type of member functions' `this` derivative;
        // a class template's is a template with the same parameters.
        auto parameters = std::vector<std::string>{};
        for (const auto& parameter : t.template_parameters) {
            auto text = parameter.name + (parameter.is_variadic ? "..." : "") + ": " +
                (parameter.is_type_parameter() ? "type" : parameter.type.text);
            if (!parameter.default_type.empty()) text += " = " + parameter.default_type.text;
            if (!parameter.default_value.empty()) {
                text += " = " + parameter.default_value.source();
            }
            parameters.push_back(std::move(text));
        }
        auto functions = copy_functions(t);
        // An adjoint type of a type that copies accumulates a copy's adjoint memberwise.
        if (ctx.is_reverse() && !functions.empty()) {
            functions += "operator+=: (inout this, that) = {\n";
            for (const auto& member : t.members) {
                if (is_data_member(member)) {
                    const auto name = member.name + ctx.rws_suffix;
                    functions += name + " += that." + name + ";\n";
                }
            }
            functions += "}\n";
        }
        ctx.add_member(*decl_, t.name + (ctx.is_forward() ? ctx.fwd_suffix : ctx.rws_suffix) +
                       " : " + (parameters.empty() ? "" : "<" + join(parameters) + "> ") +
                       "type = {\n" + handler.diff_ad_type + functions + "}", &t);
        ctx.span = saved_span;
    }
};

auto context::pop_stack() -> void {
    // Differentiating a request may add more. Each derivative is added to the block of a
    // reopened namespace that holds the request.
    for (std::size_t index = 0; index < stack.back().diff_request.size(); ++index) {
        auto* request = stack.back().diff_request[index];
        const auto& done = stack.back().diff_done;
        if (std::find(done.begin(), done.end(), request) == done.end()) {
            auto handler = declaration_handler{*this, *parent_of(*request)};
            handler.is_requested = true;
            handler.traverse(*request);
        }
    }
    stack.pop_back();
}

auto parents_of(std::vector<ir_declaration>& declarations, ir_declaration* parent,
                std::unordered_map<const ir_declaration*, ir_declaration*>& parents) -> void {
    for (auto& declaration : declarations) {
        parents[&declaration] = parent;
        parents_of(declaration.members, &declaration, parents);
    }
}

auto find_declaration(std::vector<ir_declaration>& declarations, symbol_id symbol)
    -> ir_declaration* {
    for (auto& declaration : declarations) {
        if (declaration.symbol == symbol) return &declaration;
        if (auto* found = find_declaration(declaration.members, symbol)) return found;
    }
    return nullptr;
}

// Parses a generated member of `target` into IR, allocating its symbols in `program`.
auto parse_generated(const addition& value, const ir_declaration& target, ir_program& program,
                     const experiment_set& experiments, std::vector<diagnostic>& diagnostics)
    -> std::vector<ir_declaration> {
    auto parsed = parse_generated_members(value.text, target, program, value.span, experiments);
    if (!parsed.error.empty()) {
        diagnostics.push_back({"autodiff", diagnostic_severity::error, value.span,
                               "AD: Generated code is not valid Cpp2 (" + parsed.error + "):\n" +
                                   value.text});
    }
    return std::move(parsed.members);
}

// Adds the generated declarations; one whose target is `invalid_symbol` is at file scope.
auto apply_additions(ir_program& program, const std::vector<addition>& additions,
                     const experiment_set& experiments, std::vector<diagnostic>& diagnostics)
    -> void {
    auto file_scope = ir_declaration{};
    file_scope.kind = declaration_kind::namespace_node;
    for (const auto& value : additions) {
        auto* target = value.target == invalid_symbol
            ? &file_scope : find_declaration(program.declarations, value.target);
        if (target == nullptr) continue;
        auto& declarations = target == &file_scope ? program.declarations : target->members;
        auto members = parse_generated(value, *target, program, experiments, diagnostics);
        if (target == &file_scope) {
            for (auto& member : members) member.scope = declaration_scope::file;
        }
        auto position = declarations.end();
        if (value.before != invalid_symbol) {
            position = std::find_if(declarations.begin(), declarations.end(),
                [&](const ir_declaration& member) { return member.symbol == value.before; });
        }
        auto generated = ir_declaration::generated_member{value.text, std::nullopt, {}};
        for (const auto& member : members) generated.symbols.push_back(member.symbol);
        if (position != declarations.end() && !position->is_generated) {
            generated.before = position->span.begin;
        }
        target->generated_members.push_back(std::move(generated));
        declarations.insert(position, std::make_move_iterator(members.begin()),
                            std::make_move_iterator(members.end()));
    }
}

// Runs one `@autodiff` on `type`.
auto autodiff(ir_program& program, symbol_id type_symbol,
              const std::vector<std::string>& arguments, differentiated_set& differentiated,
              const experiment_set& experiments,
              std::vector<diagnostic>& diagnostics) -> void {
    auto* type = find_declaration(program.declarations, type_symbol);
    // Reflection reports a metafunction on a declaration that is not a type.
    if (type->kind != declaration_kind::type) return;
    const auto settings = parse_autodiff_options(arguments);
    if (!settings.error.empty()) {
        diagnostics.push_back({"autodiff", diagnostic_severity::error, type->span, settings.error});
        return;
    }
    // The file scope is a namespace that holds the declarations while they are differentiated;
    // moving them keeps their addresses.
    auto file_scope = ir_declaration{};
    file_scope.kind = declaration_kind::namespace_node;
    file_scope.members = std::move(program.declarations);
    auto parents = std::unordered_map<const ir_declaration*, ir_declaration*>{};
    parents_of(file_scope.members, &file_scope, parents);
    auto ctx = context{settings, parents, differentiated, diagnostics, program.grammar};
    ctx.span = type->span;
    auto chain = std::vector<ir_declaration*>{};
    for (auto* scope = parents[type]; scope != nullptr; scope = parents[scope]) {
        chain.push_back(scope);
    }
    for (auto scope = chain.rbegin(); scope != chain.rend(); ++scope) ctx.push_stack(**scope);
    auto handler = declaration_handler{ctx, *parents[type]};
    handler.traverse(*type);
    ctx.finish();
    program.declarations = std::move(file_scope.members);
    // Code generated after an error is incomplete; parsing it would only report that again.
    if (!ctx.failed) apply_additions(program, ctx.additions, experiments, diagnostics);
}

}

auto apply_autodiff(ir_program& program, const experiment_set& experiments,
                    std::vector<diagnostic>& diagnostics) -> void {
    auto uses = std::vector<std::pair<symbol_id, std::vector<std::string>>>{};
    const auto collect = [&](const auto& self, const std::vector<ir_declaration>& declarations)
        -> void {
        for (const auto& declaration : declarations) {
            for (auto& arguments : autodiff_arguments(declaration)) {
                uses.emplace_back(declaration.symbol, std::move(arguments));
            }
            self(self, declaration.members);
        }
    };
    collect(collect, program.declarations);
    auto differentiated = differentiated_set{};
    for (const auto& [symbol, arguments] : uses) {
        autodiff(program, symbol, arguments, differentiated, experiments, diagnostics);
    }
}

auto autodiff_includes(const std::vector<ir_declaration>& declarations)
    -> std::vector<std::string> {
    auto taylor = false;
    auto stack = false;
    ir_detail::visit_declarations(declarations, [&](const ir_declaration& declaration) {
        for (const auto& arguments : autodiff_arguments(declaration)) {
            const auto settings = parse_autodiff_options(arguments);
            taylor |= settings.order != 1;
            stack |= settings.reverse;
        }
    });
    auto result = std::vector<std::string>{};
    if (stack) result.emplace_back("\"cpp2ad_stack.h\"");
    if (taylor) result.emplace_back("\"cpp2taylor.h\"");
    return result;
}

}
