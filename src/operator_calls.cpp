#include "operator_calls.hpp"

#include <cppfrontier/type.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <string_view>

namespace cppfrontier {

namespace {

using entry = scope_model::entry;
using entry_kind = scope_model::entry_kind;

// What an operand is: a value of fundamental or pointer type, an object of a
// Cpp2 type, a type (a fundamental one when `type` is null and `builtin`), a
// function, or something unknown.
enum class operand_kind : std::uint8_t { fundamental, object, type, function, unknown };

struct operand final {
    operand_kind kind = operand_kind::unknown;
    const entry* type = nullptr;
    bool builtin = false;
    // A value of the fundamental type of this spelling, or of the Cpp2 type
    // `type` that is no specialization of a template.
    std::string_view spelling;
    bool exact = false;
    // The name of a function, which a call `f(...)` calls by name.
    const token* callee = nullptr;
};

constexpr auto unknown_operand = operand{};
constexpr auto fundamental_operand = operand{operand_kind::fundamental};

template <std::size_t size>
auto is_one_of(std::string_view text, const std::array<std::string_view, size>& list) -> bool {
    return std::ranges::find(list, text) != list.end();
}

constexpr auto binary_operators = std::array<std::string_view, 19>{
    "||", "&&", "|", "^", "&", "==", "!=", "<", ">", "<=", ">=", "<=>", "<<", ">>", "+", "-",
    "*", "/", "%"};
constexpr auto assignment_operators = std::array<std::string_view, 11>{
    "=", "+=", "-=", "*=", "/=", "%=", "<<=", ">>=", "&=", "|=", "^="};
constexpr auto prefix_operators = std::array<std::string_view, 4>{"-", "+", "!", "~"};
// Words before an operand or parameter that are no operand.
constexpr auto operand_words = std::array<std::string_view, 13>{
    "in", "copy", "inout", "out", "move", "forward", "in_ref", "forward_ref", "implicit",
    "const", "virtual", "override", "final"};

auto is_operator_name(std::string_view name) -> bool {
    if (const auto last = name.rfind("::"); last != std::string_view::npos) {
        name.remove_prefix(last + 2);
    }
    return name.starts_with("operator") && name.size() > 8 && name[8] != '_' &&
        std::isalnum(static_cast<unsigned char>(name[8])) == 0;
}

auto unqualified(std::string_view name) -> std::string {
    const auto last = name.rfind("::");
    return std::string{last == std::string_view::npos ? name : name.substr(last + 2)};
}

// The fundamental type of the literal `text`, an `int` or `double` without
// a suffix, `float` with `f`, `long` or `longlong` with `l` or `ll` (values
// any `int` holds), `char` or `bool`, or empty when another.
auto literal_spelling(const token& value) -> std::string_view {
    auto text = std::string{};
    for (const auto letter : value.text) {
        if (letter != '\'') text += static_cast<char>(std::tolower(static_cast<unsigned char>(letter)));
    }
    if (value.kind == token_kind::character_literal) {
        return value.text.starts_with('\'') ? "char" : "";
    }
    if (text.starts_with("0x") || text.starts_with("0b")) return "";
    if (text.find_first_of(".e") != std::string::npos) {
        if (text.find_first_not_of("0123456789.e+-f") != std::string::npos) return "";
        const auto suffixes = std::ranges::count(text, 'f');
        return suffixes == 0 ? "double" : suffixes == 1 && text.ends_with('f') ? "float" : "";
    }
    const auto digits = text.find_first_not_of("0123456789");
    const auto number = text.substr(0, digits);
    const auto suffix = digits == std::string::npos ? std::string{} : text.substr(digits);
    if (number.empty() || number.size() > 10 || std::stoll(number) > 2147483647 ||
        (number.size() > 1 && number.front() == '0')) {
        return "";
    }
    return suffix.empty() ? "int" : suffix == "l" ? "long" : suffix == "ll" ? "longlong" : "";
}

// The operand an object or parameter of the declared type of `value` is.
auto operand_of(const scope_model& scopes, const entry& value) -> operand {
    if (value.kind != entry_kind::object && value.kind != entry_kind::parameter &&
        value.kind != entry_kind::statement_parameter &&
        value.kind != entry_kind::template_parameter) {
        return unknown_operand;
    }
    const auto* type = &value.type;
    while ((type->kind == type_kind::constant || type->kind == type_kind::reference) &&
           !type->children.empty()) {
        type = &type->children.front();
    }
    if (type->kind == type_kind::fundamental) {
        return {operand_kind::fundamental, nullptr, false, type->text};
    }
    if (type->kind == type_kind::pointer) return fundamental_operand;
    if (type->kind != type_kind::name || type->components.empty()) return unknown_operand;
    if (type->components.size() == 1 && !type->is_global &&
        is_fundamental_type_name(type->components.front().identifier)) {
        return {operand_kind::fundamental, nullptr, false, type->components.front().identifier};
    }
    auto name = std::string{type->is_global ? "::" : ""};
    for (const auto& component : type->components) {
        if (&component != &type->components.front()) name += "::";
        name += component.identifier;
    }
    const auto* found = scopes.lookup(name, value.point());
    if (found != nullptr) found = scopes.resolve(*found);
    if (found != nullptr) found = scopes.aliased(*found);
    if (found == nullptr || found->kind != entry_kind::type) return unknown_operand;
    return {operand_kind::object, found, false, {},
            !found->is_template && std::ranges::none_of(type->components, [](const auto& component) {
                return component.has_arguments;
            })};
}

class scanner final {
public:
    scanner(const scope_model& scopes, std::span<const token* const> tokens,
            std::vector<operator_call>& calls, std::vector<function_call>* named = nullptr)
        : scopes_{scopes}, tokens_{tokens}, calls_{calls}, named_{named} {}

    auto run() -> void {
        while (at_ < tokens_.size()) {
            sequence({});
            if (at_ < tokens_.size()) ++at_;
        }
    }

private:
    const scope_model& scopes_;
    std::span<const token* const> tokens_;
    std::vector<operator_call>& calls_;
    std::vector<function_call>* named_ = nullptr;
    std::size_t at_ = 0;
    // Template argument lists open around the current token, outside
    // parentheses, and whether a `>>` closed the innermost of two.
    std::size_t angles_ = 0;
    bool half_closed_ = false;
    // A `p*` token that is `p *` of a multiplication.
    bool multiplies_ = false;
    // The receiver of the member call whose `(` is the current token.
    std::optional<call_argument> receiver_;

    [[nodiscard]] auto peek(std::size_t ahead = 0) const -> const token* {
        return at_ + ahead < tokens_.size() ? tokens_[at_ + ahead] : nullptr;
    }
    [[nodiscard]] auto text(std::size_t ahead = 0) const -> std::string_view {
        const auto* value = peek(ahead);
        return value == nullptr ? std::string_view{} : std::string_view{value->text};
    }
    [[nodiscard]] auto is_keyword(std::string_view word, std::size_t ahead = 0) const -> bool {
        const auto* value = peek(ahead);
        return value != nullptr && value->kind == token_kind::keyword && value->text == word;
    }
    [[nodiscard]] auto closes() const -> bool {
        const auto value = text();
        return value == ")" || value == "]" || value == "}" ||
            (angles_ > 0 && (value == ">" || value == ">>"));
    }
    // Whether the token `ahead` begins an operand.
    [[nodiscard]] auto begins_operand(std::size_t ahead) const -> bool {
        const auto* value = peek(ahead);
        if (value == nullptr) return false;
        switch (value->kind) {
        case token_kind::identifier:
        case token_kind::pointer_dereference:
        case token_kind::integer_literal:
        case token_kind::string_literal:
        case token_kind::character_literal:
            return true;
        case token_kind::keyword:
            return value->text == "this" || value->text == "that" || value->text == "true" ||
                value->text == "false" || value->text == "nullptr" || value->text == "move" ||
                value->text == "forward";
        default:
            return value->text == "(" || value->text == ":" ||
                is_one_of(value->text, prefix_operators);
        }
    }

    auto record(std::string name, std::vector<const entry*> types, bool known) -> void {
        if (name == "operator!=") calls_.push_back({"operator==", types, known});
        if (name == "operator<" || name == "operator>" || name == "operator<=" ||
            name == "operator>=") {
            calls_.push_back({"operator<=>", types, known});
        }
        calls_.push_back({std::move(name), std::move(types), known});
    }
    // Records operator `name` applied to `operands`; whether it calls none.
    auto apply(std::string_view name, std::span<const operand> operands) -> bool {
        if (std::ranges::all_of(operands, [](const operand& value) {
                return value.kind == operand_kind::fundamental;
            })) {
            return true;
        }
        auto types = std::vector<const entry*>{};
        auto known = true;
        for (const auto& value : operands) {
            if (value.kind == operand_kind::object) types.push_back(value.type);
            else if (value.kind != operand_kind::fundamental) known = false;
        }
        record("operator" + std::string{name}, known ? std::move(types) : std::vector<const entry*>{},
               known);
        return false;
    }
    auto apply_one(std::string_view name, const operand& value) -> bool {
        return apply(name, std::span{&value, 1});
    }

    // Statements, declarations and expressions until a closing bracket.
    auto sequence(std::string_view closer) -> void {
        while (at_ < tokens_.size()) {
            if (closes()) {
                if (!closer.empty()) return;
                ++at_;
                continue;
            }
            const auto before = at_;
            statement();
            if (at_ != before) continue;
            // A token no rule reads, recorded as an operator of unknown operands.
            const auto value = text();
            if (is_one_of(value, binary_operators) || is_one_of(value, assignment_operators) ||
                is_one_of(value, prefix_operators) || value == "++" || value == "--" ||
                peek()->kind == token_kind::pointer_suffix) {
                record("operator" + std::string{value}, {}, false);
            }
            ++at_;
        }
    }
    auto expect(std::string_view closer) -> void {
        if (text() == closer) ++at_;
    }
    // Tokens up to and including a closing parenthesis or bracket.
    auto group(std::string_view closer) -> void {
        ++at_;
        const auto angles = std::exchange(angles_, 0);
        sequence(closer);
        angles_ = angles;
        expect(closer);
    }
    // A template argument or parameter list.
    auto angle() -> void {
        ++at_;
        ++angles_;
        sequence(">");
        --angles_;
        if (text() == ">") ++at_;
        else if (text() == ">>") {
            if (half_closed_) ++at_;
            half_closed_ = !half_closed_;
        }
    }

    auto statement() -> void {
        const auto* value = peek();
        if (value->kind == token_kind::keyword) {
            if (value->text == "for") {
                for (const auto* name : {"begin", "end", "operator*", "operator++", "operator!=",
                                         "operator=="}) {
                    calls_.push_back({name, {}, false});
                }
            }
            if (!begins_operand(0)) {
                ++at_;
                return;
            }
        }
        if (value->text == "{") {
            group("}");
            return;
        }
        if ((value->kind == token_kind::identifier || value->kind == token_kind::keyword) &&
            (text(1) == ":" || text(1) == ":=")) {
            declaration();
            return;
        }
        if (value->text == ";" || value->text == "," || value->text == "->") {
            ++at_;
            return;
        }
        static_cast<void>(assignment());
    }

    // `name: head = value`, `name := value` or, without a name, `: head = value`.
    auto declaration() -> void {
        const entry* declared = nullptr;
        auto named = false;
        if (text() != ":") {
            named = true;
            const auto& name = *peek();
            const auto point = scopes_.at(name.span.begin);
            for (const auto* found : scopes_.declared(point.scope, name.text)) {
                if (found->span.begin.line == name.span.begin.line &&
                    found->span.begin.column == name.span.begin.column) {
                    declared = found;
                }
            }
            if (declared == nullptr) declared = scopes_.lookup(name.text, point);
            ++at_;
        }
        if (text() == ":=") {
            ++at_;
            if (text() == "=") ++at_;
            value();
            return;
        }
        ++at_;
        // A label of a loop.
        if (is_keyword("while") || is_keyword("for") || is_keyword("do")) return;
        const auto parameters = text() == "(";
        const auto function = parameters || text() == "<";
        head();
        if (text() != "=" && text() != "==") return;
        ++at_;
        // An object's initializer constructs its type.
        if (declared != nullptr) {
            if (declared->kind == entry_kind::object || declared->kind == entry_kind::parameter) {
                construct(operand_of(scopes_, *declared));
            }
        }
        else if (named ? !parameters : !function) {
            record("operator=", {}, false);
        }
        value();
    }
    auto construct(const operand& type) -> void {
        if (type.kind == operand_kind::object) record("operator=", {type.type}, true);
        else if (type.kind != operand_kind::fundamental) record("operator=", {}, false);
    }
    // A declaration's head after its `:`, up to its `=`, `==` or end.
    auto head() -> void {
        auto previous = std::string_view{":"};
        while (at_ < tokens_.size()) {
            const auto* value = peek();
            if (closes() || value->text == "=" || value->text == "==" || value->text == ";" ||
                value->text == "," || value->text == "{") {
                return;
            }
            if (value->text == "(") group(")");
            else if (value->text == "<" &&
                     (previous == ":" || tokens_[at_ - 1]->kind == token_kind::identifier)) {
                angle();
            }
            else if (value->kind == token_kind::keyword && value->text == "requires") {
                ++at_;
                static_cast<void>(chain());
            }
            else ++at_;
            previous = value->text;
        }
    }
    auto value() -> void {
        if (text() == "{") group("}");
        else static_cast<void>(assignment());
    }

    auto assignment() -> operand {
        const auto left = chain();
        const auto op = text();
        if (!is_one_of(op, assignment_operators)) return left;
        ++at_;
        const auto right = assignment();
        if (left.kind == operand_kind::object) {
            auto types = std::vector<const entry*>{left.type};
            if (op != "=" && right.kind == operand_kind::object) types.push_back(right.type);
            record("operator" + std::string{op}, std::move(types),
                   op == "=" || right.kind == operand_kind::object ||
                       right.kind == operand_kind::fundamental);
        }
        else if (left.kind != operand_kind::fundamental) {
            record("operator" + std::string{op}, {}, false);
        }
        return left;
    }

    // Operands joined by binary operators. One operator's operands are known;
    // with more, which applies to the result of which is not.
    auto chain() -> operand {
        auto operands = std::vector<operand>{unary()};
        auto operators = std::vector<std::string_view>{};
        while (at_ < tokens_.size()) {
            const auto* value = peek();
            if (std::exchange(multiplies_, false)) {
                operators.push_back("*");
            }
            else if ((value->kind == token_kind::punctuation ||
                      value->kind == token_kind::pointer_suffix) &&
                     is_one_of(value->text, binary_operators) && !closes()) {
                operators.push_back(value->text);
                ++at_;
            }
            else if (value->kind == token_kind::identifier && !value->escaped_identifier &&
                     (value->text == "is" || value->text == "as")) {
                ++at_;
                static_cast<void>(unary());
                operands.back() = value->text == "is" ? fundamental_operand : unknown_operand;
                continue;
            }
            else break;
            operands.push_back(unary());
        }
        if (operators.empty()) return operands.front();
        if (std::ranges::all_of(operands, [](const operand& value) {
                return value.kind == operand_kind::fundamental;
            })) {
            return fundamental_operand;
        }
        if (operators.size() == 1) {
            static_cast<void>(apply(operators.front(), operands));
        }
        else {
            for (const auto op : operators) record("operator" + std::string{op}, {}, false);
        }
        return unknown_operand;
    }

    auto unary() -> operand {
        auto prefixes = std::vector<std::string_view>{};
        while (at_ < tokens_.size()) {
            const auto* value = peek();
            if (value->kind == token_kind::punctuation && is_one_of(value->text, prefix_operators)) {
                prefixes.push_back(value->text);
            }
            // A pointer or reference type's `*` or `&`.
            else if (value->text == "*" || value->text == "&") {}
            else if ((value->kind == token_kind::identifier || value->kind == token_kind::keyword) &&
                     !value->escaped_identifier && is_one_of(value->text, operand_words) &&
                     begins_operand(1) && text(1) != ":") {}
            else break;
            ++at_;
        }
        auto result = postfix(primary());
        for (auto prefix = prefixes.rbegin(); prefix != prefixes.rend(); ++prefix) {
            if (!apply_one(*prefix, result)) result = unknown_operand;
        }
        return result;
    }

    auto primary() -> operand {
        const auto* value = peek();
        if (value == nullptr) return unknown_operand;
        switch (value->kind) {
        case token_kind::integer_literal:
        case token_kind::character_literal:
            ++at_;
            if (value->text.find('_') != std::string::npos) return unknown_operand;
            return {operand_kind::fundamental, nullptr, false, literal_spelling(*value)};
        case token_kind::string_literal:
            ++at_;
            return fundamental_operand;
        case token_kind::keyword:
            if (value->text == "true" || value->text == "false" || value->text == "nullptr") {
                ++at_;
                return {operand_kind::fundamental, nullptr, false,
                        value->text == "nullptr" ? std::string_view{} : std::string_view{"bool"}};
            }
            if (value->text == "this" || value->text == "that") {
                ++at_;
                const auto* type = scopes_.enclosing_type(scopes_.at(value->span.begin));
                return type != nullptr ? operand{operand_kind::object, type, false, {}, !type->is_template}
                                       : unknown_operand;
            }
            return unknown_operand;
        case token_kind::identifier:
            return name(value->text, *value);
        case token_kind::pointer_dereference: {
            const auto stripped = std::string_view{value->text};
            const auto stars = stripped.size() - stripped.find_last_not_of('*') - 1;
            auto result = name(stripped.substr(0, stripped.size() - stars), *value);
            if (begins_operand(0)) {
                multiplies_ = true;
                return result;
            }
            for (std::size_t star = 0; star < stars; ++star) {
                static_cast<void>(apply_one("*", result));
                result = unknown_operand;
            }
            return result;
        }
        default:
            break;
        }
        if (value->text == "(") {
            ++at_;
            const auto angles = std::exchange(angles_, 0);
            const auto first = at_;
            auto result = assignment();
            if (text() != ")" || at_ == first) {
                result = unknown_operand;
                sequence(")");
            }
            angles_ = angles;
            expect(")");
            return result;
        }
        if (value->text == ":") {
            declaration();
            return unknown_operand;
        }
        if (value->text == "{" || value->text == "[") {
            group(value->text == "{" ? "}" : "]");
            return unknown_operand;
        }
        return unknown_operand;
    }

    // The arguments of a call by name of `callee`, or of a member call with
    // `receiver`, as `group` reads them.
    auto arguments(const token& callee, std::optional<call_argument> receiver) -> void {
        ++at_;
        const auto angles = std::exchange(angles_, 0);
        auto call = function_call{callee.span.begin};
        call.receiver = std::move(receiver);
        auto read = true;
        while (text() != ")") {
            call.arguments.push_back(argument_of(assignment()));
            call.spread = tokens_[at_ - 1]->text == "...";
            if (text() == "," && !call.spread) ++at_;
            else if (text() != ")") {
                read = false;
                sequence(")");
                break;
            }
        }
        angles_ = angles;
        expect(")");
        if (read) named_->push_back(std::move(call));
    }

    [[nodiscard]] static auto argument_of(const operand& value) -> call_argument {
        if (value.kind == operand_kind::fundamental) {
            return {call_argument::kind_t::fundamental, nullptr, std::string{value.spelling}};
        }
        if (value.kind == operand_kind::object) {
            return {call_argument::kind_t::object, value.type, {}, value.exact};
        }
        return {};
    }

    // The name at the current token, `text` without a dereference's `*`.
    auto name(std::string_view text, const token& value) -> operand {
        ++at_;
        if (is_operator_name(text)) {
            record(unqualified(text), {}, false);
            return {operand_kind::function};
        }
        if (text == "_") return fundamental_operand;
        if (is_fundamental_type_name(text)) return {operand_kind::type, nullptr, true};
        const auto* found = scopes_.lookup(text, scopes_.at(value.span.begin));
        if (found != nullptr) found = scopes_.resolve(*found);
        if (found == nullptr) {
            // A template of a namespace not declared here, as `std::vector<int>`.
            if (text.find("::") != std::string_view::npos && this->text() == "<") angle();
            return unknown_operand;
        }
        const auto arguments = this->text() == "<";
        if (found->is_template && arguments &&
            (found->kind == entry_kind::type || found->kind == entry_kind::function)) {
            angle();
        }
        switch (found->kind) {
        case entry_kind::type: {
            const auto* type = scopes_.aliased(*found);
            if (type == nullptr || type->kind != entry_kind::type) return {operand_kind::type};
            return {operand_kind::type, type, false, {}, !type->is_template && !arguments};
        }
        case entry_kind::function:
            return {operand_kind::function, nullptr, false, {}, false, arguments ? nullptr : &value};
        default:
            return operand_of(scopes_, *found);
        }
    }

    auto postfix(operand result) -> operand {
        while (at_ < tokens_.size()) {
            const auto* value = peek();
            const auto op = std::string_view{value->text};
            if (op == "." && value->kind == token_kind::punctuation) {
                ++at_;
                if (text() == ".") ++at_;
                const auto* member = peek();
                if (member == nullptr || (member->kind != token_kind::identifier &&
                                          member->kind != token_kind::pointer_dereference)) {
                    return unknown_operand;
                }
                auto spelled = std::string_view{member->text};
                const auto stars = member->kind == token_kind::pointer_dereference
                    ? spelled.size() - spelled.find_last_not_of('*') - 1 : 0;
                spelled.remove_suffix(stars);
                ++at_;
                const auto called = stars == 0 && text() == "(" && named_ != nullptr;
                const auto receiver = argument_of(result);
                const auto* type = result.kind == operand_kind::object ? result.type : nullptr;
                if (is_operator_name(spelled)) {
                    record(std::string{spelled}, type != nullptr ? std::vector{type} : std::vector<const entry*>{},
                           type != nullptr);
                    result = {operand_kind::function};
                    continue;
                }
                const auto* found = type != nullptr ? scopes_.member(*type, spelled) : nullptr;
                if (found != nullptr && found->is_template && text() == "<") angle();
                // `x.f()` without a member `f` calls the function `f`.
                const auto ufcs = found == nullptr && type != nullptr && type->bases.empty() &&
                    text() == "(";
                result = ufcs ? operand{operand_kind::function}
                    : found == nullptr ? unknown_operand
                    : found->kind == entry_kind::function ? operand{operand_kind::function}
                    : operand_of(scopes_, *found);
                for (std::size_t star = 0; star < stars; ++star) {
                    static_cast<void>(apply_one("*", result));
                    result = unknown_operand;
                }
                if (called) {
                    result.callee = member;
                    receiver_ = receiver;
                }
            }
            else if (op == "(") {
                if (result.callee != nullptr && named_ != nullptr) {
                    arguments(*result.callee, std::exchange(receiver_, std::nullopt));
                }
                else group(")");
                switch (result.kind) {
                case operand_kind::type:
                    if (result.type != nullptr) {
                        record("operator=", {result.type}, true);
                        result = {operand_kind::object, result.type, false, {}, result.exact};
                    }
                    else result = result.builtin ? fundamental_operand : unknown_operand;
                    break;
                case operand_kind::object:
                    record("operator()", {result.type}, true);
                    result = unknown_operand;
                    break;
                case operand_kind::unknown:
                    record("operator()", {}, false);
                    break;
                default:
                    result = unknown_operand;
                }
            }
            else if (op == "[") {
                group("]");
                if (result.kind != operand_kind::fundamental) static_cast<void>(apply_one("[]", result));
                result = unknown_operand;
            }
            else if (op == "++" || op == "--") {
                ++at_;
                if (!apply_one(op, result)) result = unknown_operand;
            }
            // A dereference `x*` or address `x&`, not a multiplication or a
            // bitwise and.
            else if ((value->kind == token_kind::pointer_suffix || op == "&") &&
                     op != "*=" && !begins_operand(1)) {
                ++at_;
                for (std::size_t star = 0; star < (op == "&" ? 1 : op.size()); ++star) {
                    static_cast<void>(apply_one(op == "&" ? "&" : "*", result));
                    result = op == "&" ? fundamental_operand : unknown_operand;
                }
            }
            else if (op == "$" || op == "...") {
                ++at_;
                if (op == "...") result = unknown_operand;
            }
            else if (op == "::") {
                ++at_;
                result = unknown_operand;
            }
            else break;
        }
        return result;
    }
};

}

auto operator_calls(const scope_model& scopes, std::span<const token* const> tokens)
    -> std::vector<operator_call> {
    auto result = std::vector<operator_call>{};
    scanner{scopes, tokens, result}.run();
    return result;
}

auto function_calls(const scope_model& scopes, std::span<const token* const> tokens)
    -> std::vector<function_call> {
    auto operators = std::vector<operator_call>{};
    auto result = std::vector<function_call>{};
    scanner{scopes, tokens, operators, &result}.run();
    return result;
}

call_overloads::call_overloads(const ir_program& program, const scope_model& scopes)
    : scopes_{scopes} {
    // Whether a type has a base not declared here, directly or through its
    // bases, which may declare a conversion function.
    auto unseen = std::unordered_map<const entry*, bool>{};
    const auto unseen_base = [&](const entry* type) {
        for (auto pending = std::vector<std::pair<const entry*, bool>>{{type, false}}; !pending.empty();) {
            const auto [owner, visited] = pending.back();
            pending.pop_back();
            if (visited) {
                auto result = false;
                for (const auto& base : owner->bases) {
                    const auto* found = scopes.base_of(*owner, base);
                    result = result || found == nullptr || unseen.at(found);
                }
                unseen[owner] = result;
            } else if (unseen.emplace(owner, false).second) {
                pending.emplace_back(owner, true);
                for (const auto& base : owner->bases) {
                    if (const auto* found = scopes.base_of(*owner, base)) pending.emplace_back(found, false);
                }
            }
        }
        return unseen.at(type);
    };
    const auto visit = [&](const auto& self, const std::vector<ir_declaration>& declarations) -> void {
        for (const auto& value : declarations) {
            self(self, value.members);
            if (value.kind != declaration_kind::type || value.symbol == invalid_symbol) continue;
            const entry* type = nullptr;
            for (const auto* found : scopes.declared(scopes.outside(value.symbol).scope, value.name)) {
                if (found->symbol == value.symbol) type = found;
            }
            if (type == nullptr) continue;
            const auto converts = type->is_template ||
                std::ranges::any_of(value.members, [](const ir_declaration& member) {
                    return member.kind == declaration_kind::using_declaration ||
                        (member.kind == declaration_kind::function && member.name == "operator=" &&
                         !member.parameters.empty() && member.parameters.front().name == "this" &&
                         member.parameters.front().is_implicit);
                });
            if (converts || unseen_base(type)) converting_.insert(type);
        }
    };
    visit(visit, program.declarations);
}

auto call_overloads::converts(const call_argument& from, const call_argument& to) const -> bool {
    using kind = call_argument::kind_t;
    if (from.kind == kind::unknown || to.kind == kind::unknown) return true;
    if (from.kind == kind::object && converting_.contains(from.type)) return true;
    if (to.kind == kind::fundamental) return from.kind == kind::fundamental;
    if (converting_.contains(to.type) || from.type == to.type) return true;
    if (from.kind == kind::fundamental) return false;
    // Or `to` is a base of `from`.
    auto seen = std::unordered_set<const entry*>{from.type};
    for (auto pending = std::vector<const entry*>{from.type}; !pending.empty();) {
        const auto* owner = pending.back();
        pending.pop_back();
        for (const auto& base : owner->bases) {
            const auto* found = scopes_.base_of(*owner, base);
            if (found == to.type) return true;
            if (found != nullptr && seen.insert(found).second) pending.push_back(found);
        }
    }
    return false;
}

auto call_overloads::parameters(const ir_declaration& function) const
    -> std::vector<std::pair<const parameter*, call_argument>> {
    auto result = std::vector<std::pair<const parameter*, call_argument>>{};
    for (const auto& value : function.parameters) {
        if (value.name == "this") continue;
        const auto* found = scopes_.parameter_of(function.symbol, value.name);
        const auto type = found == nullptr ? unknown_operand : operand_of(scopes_, *found);
        auto argument = call_argument{};
        if (type.kind == operand_kind::fundamental) {
            argument = {call_argument::kind_t::fundamental, nullptr, std::string{type.spelling}};
        }
        else if (type.kind == operand_kind::object) {
            argument = {call_argument::kind_t::object, type.type, {}, type.exact};
        }
        result.emplace_back(&value, std::move(argument));
    }
    return result;
}

auto call_overloads::viable(const function_call& call,
                            std::vector<const ir_declaration*> candidates) const
    -> std::vector<const ir_declaration*> {
    const auto count = call.arguments.size() - (call.spread ? 1 : 0);
    std::erase_if(candidates, [&](const ir_declaration* function) {
        if (function->kind != declaration_kind::function) return false;
        const auto taken = parameters(*function);
        const auto variadic = !taken.empty() && taken.back().first->is_variadic;
        const auto required = static_cast<std::size_t>(std::ranges::count_if(taken, [](const auto& value) {
            return value.first->default_value.empty() && !value.first->is_variadic;
        }));
        if ((!call.spread && count < required) || (!variadic && count > taken.size())) return true;
        for (std::size_t index = 0; index < count && index < taken.size(); ++index) {
            if (!taken[index].first->is_variadic &&
                !converts(call.arguments[index], taken[index].second)) {
                return true;
            }
        }
        return false;
    });
    return candidates;
}

auto call_overloads::index(std::span<const ir_declaration* const> functions) const -> overload_index {
    auto result = overload_index{};
    for (const auto* function : functions) {
        const auto taken = function->kind == declaration_kind::function
            ? parameters(*function) : std::vector<std::pair<const parameter*, call_argument>>{};
        if (taken.empty() || taken.front().first->is_variadic) result.other.push_back(function);
        else if (const auto& type = taken.front().second; type.kind == call_argument::kind_t::fundamental) {
            result.fundamental.push_back(function);
        }
        else if (type.kind == call_argument::kind_t::object && type.type != nullptr &&
                 !converting_.contains(type.type)) {
            result.by_type[type.type].push_back(function);
        }
        else result.other.push_back(function);
    }
    return result;
}

auto call_overloads::select(const function_call& call, const overload_index& index) const
    -> std::vector<const ir_declaration*> {
    auto candidates = index.other;
    const auto* first = call.arguments.size() > (call.spread ? 1u : 0u) ? &call.arguments.front() : nullptr;
    if (first == nullptr || first->kind != call_argument::kind_t::object || first->type == nullptr ||
        converting_.contains(first->type)) {
        candidates.insert(candidates.end(), index.fundamental.begin(), index.fundamental.end());
        for (const auto& [type, functions] : index.by_type) {
            candidates.insert(candidates.end(), functions.begin(), functions.end());
        }
        return select(call, std::move(candidates));
    }
    // Those that take the type of the first argument or one of its bases.
    auto seen = std::unordered_set<const entry*>{first->type};
    for (auto pending = std::vector<const entry*>{first->type}; !pending.empty();) {
        const auto* owner = pending.back();
        pending.pop_back();
        if (const auto found = index.by_type.find(owner); found != index.by_type.end()) {
            candidates.insert(candidates.end(), found->second.begin(), found->second.end());
        }
        for (const auto& base : owner->bases) {
            const auto* next = scopes_.base_of(*owner, base);
            if (next != nullptr && seen.insert(next).second) pending.push_back(next);
        }
    }
    return select(call, std::move(candidates));
}

auto call_overloads::select(const function_call& call,
                            std::vector<const ir_declaration*> candidates) const
    -> std::vector<const ir_declaration*> {
    candidates = viable(call, std::move(candidates));
    // The function that is no template and takes each argument as its exact type.
    const auto exact = [&](const ir_declaration* function) {
        if (call.spread || function->kind != declaration_kind::function ||
            !function->template_parameters.empty()) {
            return false;
        }
        const auto taken = parameters(*function);
        for (std::size_t index = 0; index < taken.size(); ++index) {
            const auto& [value, type] = taken[index];
            if (index >= call.arguments.size()) {
                if (value->default_value.empty()) return false;
                continue;
            }
            const auto& argument = call.arguments[index];
            using kind = call_argument::kind_t;
            if (value->is_variadic || argument.kind == kind::unknown || argument.kind != type.kind ||
                (value->passing != passing_style::in && value->passing != passing_style::in_ref &&
                 value->passing != passing_style::copy) ||
                (argument.kind == kind::fundamental &&
                 (argument.spelling.empty() || argument.spelling != type.spelling)) ||
                (argument.kind == kind::object &&
                 (!argument.exact || !type.exact || argument.type != type.type))) {
                return false;
            }
        }
        return call.arguments.size() <= taken.size();
    };
    if (std::ranges::count_if(candidates, exact) == 1) {
        return {*std::ranges::find_if(candidates, exact)};
    }
    return candidates;
}

operator_functions::operator_functions(const ir_program& program, const scope_model& scopes)
    : scopes_{scopes} {
    const auto add = [&](const ir_declaration& function) {
        if (function.kind != declaration_kind::function ||
            !(is_operator_name(function.name) || function.name == "begin" || function.name == "end")) {
            return;
        }
        all_[function.name].push_back(&function);
        if (function.scope == declaration_scope::type_scope) {
            const auto* owner = scopes.enclosing_type(scopes.inside(function.symbol));
            if (owner == nullptr) any_type_[function.name].push_back(&function);
            else of_type_[{owner, function.name}].push_back(&function);
            return;
        }
        auto types = std::vector<const entry*>{};
        for (const auto& parameter : function.parameters) {
            const auto* value = scopes.parameter_of(function.symbol, parameter.name);
            const auto type = value == nullptr ? unknown_operand : operand_of(scopes, *value);
            if (type.kind == operand_kind::unknown) {
                any_type_[function.name].push_back(&function);
                return;
            }
            if (type.kind == operand_kind::object && std::ranges::find(types, type.type) == types.end()) {
                types.push_back(type.type);
            }
        }
        for (const auto* type : types) of_type_[{type, function.name}].push_back(&function);
    };
    const auto visit = [&](const auto& self, const std::vector<ir_declaration>& declarations) -> void {
        for (const auto& value : declarations) {
            add(value);
            self(self, value.members);
        }
    };
    visit(visit, program.declarations);
}

auto operator_functions::operand_types(const operator_call& call) const
    -> std::optional<std::vector<const entry*>> {
    if (!call.known) return std::nullopt;
    auto types = call.types;
    for (std::size_t index = 0; index < types.size(); ++index) {
        const auto& owner = *types[index];
        for (const auto& base : owner.bases) {
            const auto* found = scopes_.base_of(owner, base);
            if (found == nullptr) return std::nullopt;
            if (std::ranges::find(types, found) == types.end()) types.push_back(found);
        }
    }
    return types;
}

auto operator_functions::calls_any(const operator_call& call) const -> bool {
    return !operand_types(call);
}

auto operator_functions::named(const std::string& name) const
    -> const std::vector<const ir_declaration*>& {
    static const auto none = std::vector<const ir_declaration*>{};
    const auto found = all_.find(name);
    return found == all_.end() ? none : found->second;
}

auto operator_functions::candidates(const operator_call& call) const
    -> std::vector<const ir_declaration*> {
    const auto types = operand_types(call);
    if (!types) return named(call.name);
    auto result = std::vector<const ir_declaration*>{};
    if (const auto found = any_type_.find(call.name); found != any_type_.end()) result = found->second;
    for (const auto* type : *types) {
        const auto found = of_type_.find({type, call.name});
        if (found == of_type_.end()) continue;
        for (const auto* function : found->second) {
            if (std::ranges::find(result, function) == result.end()) result.push_back(function);
        }
    }
    return result;
}

}
