// `check_operand_types`: the checks of operands by the types Clang gives
// them in each instantiation: mixed-sign equality, literal conversions that
// narrow, division by zero, `is std::nullopt_t` and pointers compared with
// string literals.

#include "../cpp1_text.hpp"
#include "../diagnostic_codes.hpp"
#include "../expression_queries.hpp"
#include "../interpolation.hpp"
#include "../name_spelling.hpp"
#include "../source_nodes.hpp"
#include "typed_detail.hpp"

#include <cmath>
#include <limits>

namespace cppfrontier {
namespace {

using typed_detail::spelled;
using typed_detail::token_at;

constexpr auto float_bits = std::uint32_t{std::numeric_limits<std::uint32_t>::digits};
constexpr auto double_bits = std::uint32_t{std::numeric_limits<std::uint64_t>::digits};
constexpr auto max_integer_bits = std::uint32_t{std::numeric_limits<std::uint64_t>::digits};
constexpr auto max_number_length = 64;

// The magnitude from which a value rounds to infinity in a floating-point
// type of `bits`, and the type's greatest finite value as text.
struct floating_range {
    long double overflow = 0;
    std::string greatest;
};
auto floating_range_of(std::uint32_t bits) -> floating_range {
    const auto range = [](auto value) {
        using limits = std::numeric_limits<decltype(value)>;
        // Halfway between the greatest value and the next power of two; in
        // `long double` itself this is infinity.
        const auto overflow = std::ldexp(1.0L - std::ldexp(1.0L, -(limits::digits + 1)), limits::max_exponent);
        char buffer[max_number_length];
        const auto written = std::to_chars(buffer, buffer + sizeof buffer, limits::max());
        return floating_range{overflow, std::string(buffer, written.ptr)};
    };
    return bits == float_bits ? range(0.0f) : bits == double_bits ? range(0.0) : range(0.0L);
}

// The magnitude of the floating-point literal `token`, infinity when it
// exceeds `long double`'s range.
auto floating_literal_magnitude(std::string_view token) -> long double {
    auto digits = std::string{};
    for (const auto character : token) {
        if (character != '\'') digits += character;
    }
    return std::fabs(std::strtold(digits.c_str(), nullptr));
}

// Whether `node` is a string literal without an interpolation, an array.
auto is_array_literal(const expression_text& text, const expression& node) -> bool {
    if (node.kind != expression_kind::literal || node.first == node.last) return false;
    for (auto index = node.first; index < node.last; ++index) {
        const auto& token = text.tokens[index];
        if (token.kind != expression_token_kind::string || !interpolated_expressions(token.text).empty()) {
            return false;
        }
    }
    return true;
}

// safety.md: `<`, `<=`, `>`, `>=`, `==`, `!=` and an `is` test or inspect
// pattern with a value reject signed/unsigned integer operands, at each
// comparison, where `cpp2::impl::cmp_*` rejects the first of `<`, `<=`, `>`
// and `>=` for a pair of types in the Cpp1 compile. An integer literal of a
// signed type without a `-` compares with either signedness.
// A literal that a number type cannot hold, assigned, passed to a function
// declared in the file or an included `.h2` header, returned, a default
// argument, or converted by `T(x)`, narrows (narrowing-assignment).
class operand_checker final {
public:
    explicit operand_checker(const check_input& input)
        : input_{input}, texts_{input}, check_signedness_{input.options.check_comparisons},
          integer_narrowing_{input.options.experiments.enabled("integer-narrowing")},
          unsafe_blocks_{ir_detail::unsafe_spans(input.program.declarations)} {}

    auto check() -> std::vector<diagnostic> {
        return texts_.each_declaration([&](const ir_declaration& declaration, bool body,
                                                           std::vector<diagnostic>& found) {
            diagnostics_ = &found;
            special_ = special_member(declaration);
            typed_detail::declaration_texts(input_, declaration, body,
                [&](const parsed_expression& text, source_span span, scope_point point) {
                    point_ = point;
                    // Inside an `unsafe` block, as with `-no-comparison-checks`, a
                    // mixed-sign comparison is not rejected.
                    unchecked_ = !check_signedness_ || ir_detail::inside_any(unsafe_blocks_, span);
                    typed_detail::visit_nodes(text.tree(), text.tree().root,
                        [&](const expression_text& tree, const expression& node) { check(tree, node, span); });
                });
            check_initializers(declaration, body);
        });
    }

private:
    const check_input& input_;
    typed_detail::typed_texts texts_;
    bool check_signedness_;
    bool integer_narrowing_;
    std::vector<source_span> unsafe_blocks_;
    // The declarations of each file of the unit read, by node.
    mutable std::map<const ir_program*, std::map<cpp2_ref, const ir_declaration*>> declarations_;
    std::vector<diagnostic>* diagnostics_ = nullptr;
    bool unchecked_ = false;
    // Where the text being read is.
    scope_point point_;
    // "a constructor" or "a destructor" while one's body is read, else empty.
    std::string_view special_;

    // Whether `declaration` is a constructor, `operator=: (out this, ...)`, or
    // a destructor, `operator=: (move this)`.
    [[nodiscard]] static auto special_member(const ir_declaration& declaration) -> std::string_view {
        if (is_constructor(declaration)) return "a constructor";
        return declaration.special_member == ir_declaration::special_member_kind::destructor ? "a destructor" : "";
    }

    auto report(std::string code, source_span span, std::string message) -> void {
        diagnostics_->push_back({std::move(code), diagnostic_severity::error, span, std::move(message)});
    }

    // The Cpp2 declaration of `declaration` in a file of the unit, the
    // translated file or an included `.h2` header, or null.
    [[nodiscard]] auto declaration_of(decl_ref declaration) const -> const ir_declaration* {
        const auto declared = unit_declaration_of(input_, declaration);
        if (!declared) return nullptr;
        const auto [program, added] = declarations_.try_emplace(&declared->program);
        if (added) {
            ir_detail::visit_declarations(declared->program.declarations, [&](const ir_declaration& value) {
                if (const auto node = declaration_node(value)) program->second.emplace(*node, &value);
            });
        }
        const auto found = program->second.find(declared->node);
        return found == program->second.end() ? nullptr : found->second;
    }

    auto check(const expression_text& text, const expression& node, source_span span) -> void {
        if (node.kind == expression_kind::binary && node.children.size() > 1) {
            for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
                const auto op = binary_operator(text.tokens, node, index);
                const auto kind = comparison_kind(op);
                if (kind != '\0') check_signedness(text, node.children[index - 1], node.children[index], op, span);
                if (kind != '\0') check_address_comparison(text, node.children[index - 1], node.children[index], span);
                if (index == 1) check_zero_divisor(text, op, node.children[0], node.children[1], span);
                if (index == 1) check_shift_count(text, op, node.children[0], node.children[1], span);
            }
        }
        if (node.kind == expression_kind::range && node.children.size() == 2) check_bounds(text, node, span);
        if (node.kind == expression_kind::assignment && node.children.size() == 2) {
            const auto& op = text.tokens[node.op].text;
            if (op == "=") check_literal_assignment(text, node, span);
            check_zero_divisor(text, op, node.children[0], node.children[1], span);
            check_shift_count(text, op, node.children[0], node.children[1], span);
        }
        check_narrowing_conversion(text, node, span);
        if (node.kind == expression_kind::call && text.tokens[node.op].text == "(" && !node.children.empty()) {
            check_pure_virtual_call(text, node, span);
            check_literal_arguments(text, node, span);
            check_literal_cast(text, node, span);
        }
        if (node.kind == expression_kind::is_as && node.children.size() == 2 && text.tokens[node.op].text == "is") {
            check_test(text, node.children[0], node.children[1], span);
        }
        if (node.kind == expression_kind::inspect) {
            for (auto index = std::size_t{2}; index < node.children.size(); ++index) {
                const auto parts = inspect_alternative_of(text.tokens, node.children[index]);
                if (parts.wildcard) continue;
                for (const auto* pattern : parts.patterns) check_test(text, node.children[0], *pattern, span);
            }
        }
    }

    // `x is v` or an inspect alternative `is v` of subject `x`: `v` is a value
    // when the facts know its value category, as they do not a type's.
    auto check_test(const expression_text& text, const expression& subject, const expression& pattern,
                    source_span span) -> void {
        if (!texts_.is_value(text, subject)) return;
        check_nullopt_test(text, subject, pattern, span);
        if (pattern.kind == expression_kind::sequence || !texts_.is_value(text, pattern)) return;
        // `p is ("abc")` compares as `p == "abc"`, and `u is (-1)` as `u == -1`.
        check_address_comparison(text, ungrouped(text.tokens, subject), ungrouped(text.tokens, pattern), span);
        check_signedness(text, subject, pattern, "is", span);
    }

    // Whether `operand` is signed, as an integer that a comparison with
    // another of the other signedness rejects: not `bool`, a plain `char`, an
    // unsigned type narrower than `int`, which promotes to `int`, a literal of
    // a signed type without a `-`, being non-negative, or a name of a constant of such a literal.
    auto signedness(const expression_text& text, const expression& operand) const
        -> std::optional<bool> {
        const auto& written = ungrouped(text.tokens, operand);
        const auto literal = written.kind == expression_kind::literal && written.last == written.first + 1 &&
            text.tokens[written.first].kind == expression_token_kind::number;
        const auto* type = texts_.type_at(text, written);
        if (type == nullptr) type = texts_.type_at(text, operand);
        // `0` is lowered as `cpp2::impl::zero`, which has no node; a literal's
        // type is its spelling's.
        if (type == nullptr && literal) {
            const auto is_signed = detail::integer_literal_signedness(text.tokens[written.first].text);
            return is_signed && *is_signed ? std::nullopt : is_signed;
        }
        if (type == nullptr || !type->integral || type->boolean || type->plain_char) return std::nullopt;
        if (!type->is_signed && type->bits < detail::int_bits) return std::nullopt;
        if (type->is_signed && (literal || literal_constant(text, written))) return std::nullopt;
        return type->is_signed;
    }

    // Whether `name` names an object declared with `==` in the file or an
    // included `.h2` header whose value is an integer literal, as
    // `N: i32 == 10;`, which compares as the literal does.
    [[nodiscard]] auto literal_constant(const expression_text& text, const expression& name) const -> bool {
        if (name.kind != expression_kind::name) return false;
        const auto* found = input_.scopes.lookup(spelled(text, name), point_);
        return found != nullptr && input_.scopes.resolve(*found)->is_literal_constant;
    }

    auto check_signedness(const expression_text& text, const expression& left, const expression& right,
                          const std::string& op, source_span span) -> void {
        if (unchecked_) return;
        const auto lhs = signedness(text, left);
        const auto rhs = signedness(text, right);
        if (!lhs || !rhs || *lhs == *rhs) return;
        const auto* opt_out = op == "<" ? "unchecked_cmp_less to opt out"
            : op == "<=" ? "unchecked_cmp_less_eq to opt out"
            : op == ">" ? "unchecked_cmp_greater to opt out"
            : op == ">=" ? "unchecked_cmp_greater_eq to opt out"
            : op == "!=" ? "std::cmp_not_equal to compare the values"
            : "std::cmp_equal to compare the values";
        report(mixed_sign_comparison_code, token_at(text, left.first, span),
               "'" + typed_detail::written(text, left) + " " + op + " " + typed_detail::written(text, right) +
                   "' is a mixed signed/unsigned comparison, which is unsafe - "
                   "use 'as' to change the signedness of one operand, or " + opt_out);
    }

    // `i ..< v.size()`: the bounds convert to one type, so a negative one of
    // a signed type becomes the largest values of an unsigned one.
    auto check_bounds(const expression_text& text, const expression& range, source_span span) -> void {
        if (unchecked_) return;
        const auto first = signedness(text, range.children[0]);
        const auto last = signedness(text, range.children[1]);
        if (!first || !last || *first == *last) return;
        const auto& written = range.children[*first ? 0 : 1];
        report(mixed_sign_comparison_code, token_at(text, range.children[0].first, span),
               "the bounds of '" + spelled(text, range) + "' are signed and unsigned, and a negative '" +
                   spelled(text, written) + "' would become a large value - use 'as' to change the signedness of one bound");
    }

    // `opt is std::nullopt_t` for a `std::optional`, which holds a value of
    // its own type or none, never a `std::nullopt_t`.
    auto check_nullopt_test(const expression_text& text, const expression& subject, const expression& pattern,
                            source_span span) -> void {
        const auto name = spelled(text, pattern);
        if (name != "std::nullopt_t" && name != "::std::nullopt_t") return;
        const auto* type = texts_.type_at(text, subject);
        if (type == nullptr || type->pointer || !type->declaration ||
            texts_.known().decl(*type->declaration).qualified_name != "std::optional") {
            return;
        }
        report("nullopt-test", token_at(text, pattern.first, span),
               "'is " + name + "' is never true for a std::optional; write 'is void' to test for no value");
    }

    // A pointer compared with a string literal compares addresses.
    auto check_address_comparison(const expression_text& text, const expression& left, const expression& right,
                                  source_span span) -> void {
        const auto left_literal = is_array_literal(text, left) && !is_array_literal(text, right);
        if (!left_literal && !is_array_literal(text, right)) return;
        const auto& value = left_literal ? right : left;
        const auto* type = texts_.type_at(text, value);
        if (type == nullptr || (!type->pointer && !type->array)) return;
        const auto& literal = left_literal ? left : right;
        // The view of the literal's character type.
        const auto& first = text.tokens[literal.first].text;
        const auto prefix = std::string_view{first}.substr(0, detail::encoding_prefix_size(first, 0));
        const auto* view = prefix == "u8" ? "std::u8string_view"
            : prefix == "u" ? "std::u16string_view" : prefix == "U" ? "std::u32string_view"
            : prefix == "L" ? "std::wstring_view" : "std::string_view";
        report(pointer_string_comparison_code, token_at(text, value.first, span),
               "comparing the pointer '" + spelled(text, value) + "' with a string literal compares addresses - "
                   "write '" + view + "(" + spelled(text, value) + ")' to compare the text with " +
                   spelled(text, literal));
    }

    // `x / 0`, `x % 0`, `x /= 0` and `x %= 0` for an integer `x`: a divisor
    // that is an integer literal 0, possibly parenthesized or negated.
    auto check_zero_divisor(const expression_text& text, std::string_view op, const expression& numerator,
                            const expression& divisor, source_span span) -> void {
        if (op != "/" && op != "%" && op != "/=" && op != "%=") return;
        if (!typed_detail::number_literal(text, divisor)) return;
        const auto& written = ungrouped(text.tokens, divisor);
        const auto& literal = written.kind == expression_kind::prefix ? ungrouped(text.tokens, written.children.front())
                                                                      : written;
        if (detail::integer_literal_value(text.tokens[literal.first].text) != 0) return;
        const auto* type = texts_.type_at(text, numerator);
        if (type == nullptr || !type->integral || type->boolean) return;
        report(division_by_zero_code, token_at(text, divisor.first, span),
               "'" + spelled(text, numerator) + " " + std::string{op} + " " + spelled(text, divisor) +
                   "' divides an integer by zero, which is undefined behavior");
    }

    // In a constructor or destructor, `f()` or `this.f()` that calls a pure virtual function on `this`, which the object's type when
    // it runs does not override.
    auto check_pure_virtual_call(const expression_text& text, const expression& call, source_span span) -> void {
        if (special_.empty()) return;
        const auto callee = texts_.callee_at(expression_node(text, call));
        if (!callee || !callee->pure || !callee->object) return;
        const auto is_this = [&](const expression& value) {
            const auto& written = ungrouped(text.tokens, value);
            return written.last == written.first + 1 && text.tokens[written.first].text == "this";
        };
        const auto& called = call.children.front();
        const auto on_this = called.kind == expression_kind::member && called.children.size() == 2 &&
                text.tokens[called.op].text == "."
            ? is_this(called.children.front())
            : called.kind == expression_kind::name;
        if (!on_this) return;
        report(pure_virtual_call_code, token_at(text, call.first, span),
               "'" + spelled(text, call) + "' calls the pure virtual function '" +
                   texts_.known().decl(callee->function).qualified_name + "' in " + std::string{special_} +
                   ", which is undefined behavior - call it from a member function that runs after construction "
                   "and before destruction");
    }

    // `x << 40`, `x >> -1`, `x <<= 40` and `x >>= 40` for an integer `x`: a
    // count that is an integer literal, possibly parenthesized or negated,
    // that is negative or not less than the width of `x`'s promoted type,
    // `int`'s 32 bits for a narrower type.
    auto check_shift_count(const expression_text& text, std::string_view op, const expression& shifted,
                           const expression& count, source_span span) -> void {
        if (op != "<<" && op != ">>" && op != "<<=" && op != ">>=") return;
        if (!typed_detail::number_literal(text, count)) return;
        const auto& written = ungrouped(text.tokens, count);
        const auto negated = written.kind == expression_kind::prefix;
        const auto& literal = negated ? ungrouped(text.tokens, written.children.front()) : written;
        const auto value = detail::integer_literal_value(text.tokens[literal.first].text);
        if (!value) return;
        const auto* type = texts_.type_at(text, shifted);
        if (type == nullptr || !type->integral || type->bits == 0) return;
        const auto width = std::max<std::uint32_t>(type->bits, detail::int_bits);
        if (!(negated && *value != 0) && *value < width) return;
        report(shift_count_code, token_at(text, count.first, span),
               "'" + spelled(text, shifted) + " " + std::string{op} + " " + spelled(text, count) + "' shifts a " +
                   std::to_string(width) + "-bit value by " + (negated ? "a negative count" : "its width or more") +
                   ", which is undefined behavior - the count must be at least 0 and less than " +
                   std::to_string(width));
    }

    // `i = d`, `f(d)`, `return d;` or `i += d` for an `int i` and a `double
    // d`: a value converted implicitly so that it can be lost. A floating-point
    // value converted to an integer drops its fraction and is undefined
    // behavior out of the integer's range; with -experiment=integer-narrowing,
    // an integer converted to a type that cannot hold all of its type's values
    // too. A literal's conversion is not a fact: check_literal checks its value.
    auto check_narrowing_conversion(const expression_text& text, const expression& node, source_span span) -> void {
        auto converted = std::optional<narrowing_conversion>{};
        for (const auto kind : {node_kind_of(node), node_kind::expression}) {
            const auto found = expression_node(text, node.first, node.last, kind);
            if (found) converted = texts_.known().narrowing(*found, texts_.context());
            if (converted) break;
        }
        if (!converted) return;
        const auto& from = texts_.known().type(converted->from);
        const auto& to = texts_.known().type(converted->to);
        if (to.dependent || (!from.floating && !integer_narrowing_)) return;
        const auto& type = to.cpp2;
        const auto at = source_span{token_at(text, node.first, span).begin, token_at(text, node.last - 1, span).end};
        // checked-arithmetic checks `T(x)` to an integer type.
        const auto suggestion = [&](const std::string& verb, const std::string& value) {
            return verb + " '" + type + "(" + value + ")'" +
                (to.integral && !to.boolean ? ", which -checked-arithmetic checks," : "") +
                " or 'unchecked_narrow<" + type + ">(" + value + ")'";
        };
        if (node.kind == expression_kind::assignment && node.children.size() == 2) {
            const auto op = binary_operator(text.tokens, node, 1);
            const auto left = spelled(text, node.children[0]);
            const auto right = spelled(text, node.children[1]);
            const auto value = left + " " + op.substr(0, op.size() - 1) + " " + right;
            report(narrowing_assignment_code, at,
                   "'" + left + " " + op + " " + right + "' converts its " +
                       (from.floating ? "floating-point result" : "result of type " + from.cpp2) + " to integer type " +
                       type + " implicitly, which narrows - " + suggestion("assign", value));
            return;
        }
        const auto value = spelled(text, node);
        report(narrowing_assignment_code, at,
               "'" + value + "' " + (from.floating ? "is floating-point" : "is of type " + from.cpp2) +
                   ", so converting it to integer type " + type + " implicitly narrows - " + suggestion("write", value));
    }

    // `x = 300` for a `u8 x`.
    auto check_literal_assignment(const expression_text& text, const expression& node, source_span span) -> void {
        if (!typed_detail::number_literal(text, node.children[1])) return;
        // The first assignment of a deferred or `out` object constructs it,
        // with braces, so Clang reports a narrowing one (narrowing-conversion).
        if (const auto* result = texts_.type_at(text, node); result != nullptr && result->cpp1 == "void") return;
        const auto* type = texts_.type_at(text, node.children[0]);
        if (type == nullptr) return;
        const auto target = spelled(text, node.children[0]);
        check_literal(text, node.children[1], *type, type->cpp2, target, "assigning it to " + target, "assign", span);
    }

    // `f(300)` or `(300).f()` for a call of a function whose parameter of the
    // argument is a `u8`, also a Cpp1 one, `v.push_back(300)`; a `forward`
    // parameter and a pack take the argument's own type.
    auto check_literal_arguments(const expression_text& text, const expression& call, source_span span) -> void {
        // Argument 0 is the object of `x.f()`.
        const auto& function = call.children.front();
        const auto member = function.kind == expression_kind::member && text.tokens[function.op].text == "." &&
            !function.children.empty();
        const auto argument = [&](std::size_t index) -> const expression& {
            if (index == 0) return member ? function.children.front() : function;
            const auto& item = call.children[index];
            return item.kind == expression_kind::argument && !item.children.empty() ? item.children.front() : item;
        };
        auto any = false;
        for (auto index = std::size_t{member ? 0u : 1u}; index < call.children.size(); ++index) {
            any = any || typed_detail::number_literal(text, argument(index));
        }
        if (!any) return;
        const auto callee = texts_.callee_at(expression_node(text, call));
        if (!callee) return;
        // The parameters of one declared in the file or an included `.h2` header.
        const auto* found = declaration_of(callee->function);
        auto parameters = std::vector<const parameter*>{};
        if (found != nullptr) {
            for (const auto& value : found->parameters) {
                if (value.name != "this") parameters.push_back(&value);
            }
        }
        // `x.f()` that calls a free `f` passes `x` first; otherwise argument 0
        // is the object or the callee.
        const auto object_first = !callee->object && member;
        for (auto index = std::size_t{object_first ? 0u : 1u}; index < call.children.size(); ++index) {
            const auto at = object_first ? index : index - 1;
            if (at >= callee->parameters.size() || (found != nullptr && at >= parameters.size())) break;
            const auto* parameter = found != nullptr ? parameters[at] : nullptr;
            if (parameter != nullptr && parameter->is_variadic) break;
            if (callee->parameters[at].how == passing::forward || !typed_detail::number_literal(text, argument(index))) {
                continue;
            }
            const auto& type = texts_.known().type(callee->parameters[at].type);
            if (type.dependent) continue;
            const auto target = "parameter " + (parameter != nullptr ? parameter->name : std::to_string(at + 1));
            // A Cpp1 parameter may be a `const u8&`.
            const auto name = std::string{without_prefix(type.cpp2, const_qualifier)};
            check_literal(text, argument(index), type, name, target, "passing it to " + target, "pass", span);
        }
    }

    // `u8(300)`, `int(2.7)` or `(300).u8()`: a literal converted by a call of
    // a number type with one argument, which calls no function.
    auto check_literal_cast(const expression_text& text, const expression& call, source_span span) -> void {
        const auto& callee = call.children.front();
        const expression* type = nullptr;
        const expression* value = nullptr;
        if (callee.kind == expression_kind::name && call.children.size() == 2) {
            type = &callee;
            const auto& item = call.children[1];
            value = item.kind == expression_kind::argument && !item.children.empty() ? &item.children.front() : &item;
        }
        else if (callee.kind == expression_kind::member && text.tokens[callee.op].text == "." &&
                 callee.children.size() == 2 && call.children.size() == 1) {
            type = &callee.children[1];
            value = &callee.children.front();
        }
        // The facts know the callee as a type, not a value.
        if (type == nullptr || !typed_detail::number_literal(text, *value) || texts_.is_value(text, *type) ||
            texts_.type_at(text, *type) == nullptr) {
            return;
        }
        const auto node = expression_node(text, call);
        if (texts_.callee_at(node)) return;
        const auto* converted = texts_.type_at(node);
        if (converted == nullptr) return;
        if (converted->enumeration_bits == 0) {
            check_literal(text, *value, *converted, spelled(text, *type), "", "converting it", "convert", span);
            return;
        }
        // An enumeration holds the values of an integer type, and no
        // truncated value: converting another integer is undefined, or for a
        // fixed underlying type changes the value.
        auto values = type_info{};
        values.integral = true;
        values.bits = converted->enumeration_bits;
        values.is_signed = converted->enumeration_signed;
        if (!detail::is_floating_literal(text.tokens[ungrouped(text.tokens, *value).first].text)) {
            check_literal(text, *value, values, spelled(text, *type), "", "converting it", "", span);
        }
    }

    // The values returned from a function with a declared result type, and
    // the default arguments of its parameters, of the types written.
    auto check_initializers(const ir_declaration& declaration, bool body) -> void {
        if (declaration.is_generated || declaration.kind != declaration_kind::function) return;
        for (const auto& parameter : declaration.parameters) {
            check_initializer(parameter.default_value, parameter.type, false, "parameter " + parameter.name,
                              parameter.name_span);
        }
        if (return_form_of(declaration) != return_form::declared) return;
        if (!declaration.function_statements) {
            check_initializer(expression_body_text(declaration.body), declaration.type, true, "the result",
                              declaration.span);
            return;
        }
        if (!body) return;
        ir_detail::visit_statements(declaration.function_statements->statements, [&](const statement& value) {
            const auto* returned = std::get_if<statement::expression_form>(&value.form);
            if (returned != nullptr && value.kind == statement_kind::return_statement) {
                check_initializer(returned->text, declaration.type, true, "the result", value.span);
            }
        });
    }

    auto check_initializer(const parsed_expression& text, const type_id& written, bool returned,
                           const std::string& target, source_span span) -> void {
        const auto* value = whole_expression(text.tree());
        if (value == nullptr || !typed_detail::number_literal(text.tree(), *value) || written.span.begin.line == 0) {
            return;
        }
        const auto* type = texts_.type_at(source_node(written.span, node_kind::type));
        if (type == nullptr) return;
        check_literal(text.tree(), *value, *type, written.text, target,
                      (returned ? "returning it as " : "passing it to ") + target, returned ? "return" : "pass",
                      span);
    }

    // `value`, converted to `target` of the type `type` spelled `spelling`
    // (to the type alone when `target` is empty, as by a call of the type),
    // as `doing` says and `verb` suggests: an integer literal, possibly
    // parenthesized or negated, whose value the target's integer type cannot
    // hold, which Cpp1's conversion would change, or a floating-point
    // literal, which initializing an integer from narrows, or whose magnitude
    // a floating-point target rounds to infinity. `bool` counts as an
    // unsigned 1-bit type, and a plain `char` holds what `i8` or `u8` holds.
    auto check_literal(const expression_text& text, const expression& value, const type_info& type,
                       const std::string& spelling, const std::string& target, const std::string& doing,
                       std::string_view verb, source_span span) -> void {
        if (!typed_detail::number_literal(text, value)) return;
        const auto& written = ungrouped(text.tokens, value);
        const auto negated = written.kind == expression_kind::prefix;
        const auto& literal = negated ? ungrouped(text.tokens, written.children.front()) : written;
        const auto& token = text.tokens[literal.first].text;
        const auto number = detail::integer_literal_value(token);
        const auto floating = detail::is_floating_literal(token) && !detail::has_user_defined_suffix(token);
        if ((!number && !floating) || type.bits == 0) return;
        const auto at = source_span{token_at(text, value.first, span).begin, token_at(text, value.last - 1, span).end};
        // The target and its type, or for a conversion, which has no target, the type.
        const auto of_type = [&](const std::string& name) {
            return target.empty() ? "type " + name : target + ", of type " + name;
        };
        const auto spelled_value = spelled(text, written);
        if (type.floating) {
            if (!floating) return;
            const auto range = floating_range_of(type.bits);
            if (floating_literal_magnitude(token) < range.overflow) return;
            report(narrowing_assignment_code, at,
                   "'" + spelled_value + "' does not fit in " + of_type(spelling) + " (greatest " + range.greatest +
                       "), which would make it infinite");
            return;
        }
        if (!type.integral) return;
        const auto is_signed = type.plain_char || (type.is_signed && !type.boolean);
        const auto bits = type.plain_char ? std::uint32_t{std::numeric_limits<unsigned char>::digits} : type.bits;
        // No `verb` for an enumeration, whose values have no truncated value.
        const auto suggestion = verb.empty() ? std::string{}
            : " - write 'unchecked_narrow<" + spelling + ">(" + spelled_value + ")' to " + std::string{verb} +
                " the truncated value";
        // A negative value of a 64-bit unsigned type has no range to show.
        if (floating || (negated && !is_signed && *number != 0 && bits >= max_integer_bits)) {
            report(narrowing_assignment_code, at,
                   "'" + spelled_value + (floating ? "' is floating-point, so " : "' is negative, so ") + doing +
                       (target.empty() ? " to " : ", of ") + (floating ? "integer" : "unsigned") + " type " +
                       spelling + (target.empty() ? "" : ",") + " narrows" + suggestion);
            return;
        }
        // The magnitudes of the least and greatest values of the target type.
        const auto magnitude = bits - (is_signed ? 1 : 0);
        const auto greatest = magnitude >= max_integer_bits ? UINT64_MAX : (std::uint64_t{1} << magnitude) - 1;
        const auto least = is_signed ? greatest + 1 : 0;
        if (negated ? *number <= least : *number <= (type.plain_char ? std::numeric_limits<unsigned char>::max() : greatest)) return;
        report(narrowing_assignment_code, at,
               "'" + spelled_value + "' does not fit in " + of_type(spelling) + " (" + (is_signed ? "-" : "") +
                   std::to_string(least) + " to " + std::to_string(greatest) +
                   (type.plain_char ? " or 0 to 255" : "") + ")" + suggestion);
    }
};

}  // namespace

auto check_operand_types(const check_input& input, std::vector<diagnostic>& diagnostics) -> void {
    if (input.types == nullptr) return;
    auto found = operand_checker{input}.check();
    diagnostics.insert(diagnostics.end(), std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
}

}  // namespace cppfrontier
