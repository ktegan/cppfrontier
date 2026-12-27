#pragma once

#include <cppfrontier/ir.hpp>
#include <cppfrontier/token.hpp>

#include <cstdint>
#include <optional>
#include <algorithm>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <string>
#include <vector>

#include "scope_model.hpp"

namespace cppfrontier {

// An operator function that source text may call: its name, as `operator+`,
// and, when the type of each operand is known, the Cpp2 types among them,
// whose member operators and the free operators that take one may be called.
struct operator_call final {
    std::string name;
    std::vector<const scope_model::entry*> types;
    bool known = false;
};

// The operator functions the source tokens `tokens`, in source order, of one
// declaration may call. Each operator applied to operands of fundamental or
// pointer type calls none. An operand's type is known for a literal, `this`,
// an object or parameter of a declared type, a data member `x.m` of such an
// object, and a construction `T(...)`; other operands, and results of
// operator functions, are of unknown type. A construction, `T(...)` or
// `x: T = v`, calls `operator=` of `T`; a call or index of an object calls
// `operator()` or `operator[]`; `!=` also calls `operator==` and a relation
// `operator<=>`; a range `for` calls `begin`, `end` and the iterator's
// operators; a written operator name calls that operator.
[[nodiscard]] auto operator_calls(const scope_model& scopes, std::span<const token* const> tokens)
    -> std::vector<operator_call>;

// The operator functions of a program, and those a call may call: any of
// its name when the operands' types, and their bases, are not all known;
// else the members of those types, and the free functions with a parameter
// of one of them or of a type not known here.
// An argument of a call: a value of fundamental or pointer type, of the
// fundamental type `spelling` when that is known, as for a literal; an
// object of the Cpp2 type `type`, that type and no specialization of a
// template when `exact`; or a value of unknown type.
struct call_argument final {
    enum class kind_t : std::uint8_t { fundamental, object, unknown };
    kind_t kind = kind_t::unknown;
    const scope_model::entry* type = nullptr;
    std::string spelling;
    bool exact = false;
};

// A call `f(...)` of a function by its name, or `x.f(...)`, without template
// arguments: where the name is, and its arguments; with `spread`, the last
// expands a pack, `xs...`, which passes any number of arguments; for
// `x.f(...)`, the receiver `x`, which `f(x, ...)` takes first.
struct function_call final {
    source_position name;
    std::vector<call_argument> arguments;
    bool spread = false;
    std::optional<call_argument> receiver;

    // Whether argument-dependent lookup may find functions for it: an
    // argument may be of class or enumeration type, or a pointer.
    [[nodiscard]] auto associates() const -> bool {
        return spread || std::ranges::any_of(arguments, [](const call_argument& value) {
            return value.kind != call_argument::kind_t::fundamental || value.spelling.empty();
        });
    }
};

// The calls by name and the member calls `x.f(...)` in the source tokens
// `tokens` of one declaration.
[[nodiscard]] auto function_calls(const scope_model& scopes, std::span<const token* const> tokens)
    -> std::vector<function_call>;

// The overloads of a function that a call by name may select, of those its
// name finds: those that take its number of arguments and whose parameters
// its arguments may initialize, which an argument of fundamental type or of
// a Cpp2 type cannot for a parameter of another Cpp2 type that is not its
// base and has no `implicit` constructor, nor one of Cpp2 type for a
// parameter of fundamental type; and of those, the function that is no
// template and takes each argument as its exact type, `in`, `in_ref` or
// `copy`, when there is one. A type with a base not declared here may
// convert or be converted to any type.
class call_overloads final {
public:
    call_overloads(const ir_program& program, const scope_model& scopes);

    [[nodiscard]] auto select(const function_call& call,
                              std::vector<const ir_declaration*> candidates) const
        -> std::vector<const ir_declaration*>;
    // Those that take its number of arguments and that its arguments may
    // initialize, of some functions of its name that may join its overload set.
    [[nodiscard]] auto viable(const function_call& call,
                              std::vector<const ir_declaration*> candidates) const
        -> std::vector<const ir_declaration*>;
    // Functions by the type of their first parameter when it is a type that
    // converts from no other, so that a call whose first argument has such a
    // type tries only those that may take it.
    struct overload_index final {
        std::vector<const ir_declaration*> other;
        std::unordered_map<const scope_model::entry*, std::vector<const ir_declaration*>> by_type;
        // Those whose first parameter is of a fundamental type.
        std::vector<const ir_declaration*> fundamental;
    };
    [[nodiscard]] auto index(std::span<const ir_declaration* const> functions) const -> overload_index;
    // `select` of the functions of `index`.
    [[nodiscard]] auto select(const function_call& call, const overload_index& index) const
        -> std::vector<const ir_declaration*>;

private:
    const scope_model& scopes_;
    // The types that may convert from another: with an `implicit`
    // constructor, a using-declaration, or a base not declared here.
    std::unordered_set<const scope_model::entry*> converting_;
    // Whether an argument of `from` may initialize a parameter of `to`.
    [[nodiscard]] auto converts(const call_argument& from, const call_argument& to) const -> bool;
    // The parameters of `function` other than `this`, each with its type as an argument's.
    [[nodiscard]] auto parameters(const ir_declaration& function) const
        -> std::vector<std::pair<const parameter*, call_argument>>;
};

class operator_functions final {
public:
    operator_functions(const ir_program& program, const scope_model& scopes);

    [[nodiscard]] auto candidates(const operator_call& call) const
        -> std::vector<const ir_declaration*>;
    // Whether a call may call any of the functions of its name, as its
    // operands' types or their bases are not all known.
    [[nodiscard]] auto calls_any(const operator_call& call) const -> bool;
    // The functions named `name`.
    [[nodiscard]] auto named(const std::string& name) const -> const std::vector<const ir_declaration*>&;

private:
    const scope_model& scopes_;
    // The operands' types with their bases; none unless all are known and
    // declared here, not depending on a template parameter.
    [[nodiscard]] auto operand_types(const operator_call& call) const
        -> std::optional<std::vector<const scope_model::entry*>>;
    using key = std::pair<const scope_model::entry*, std::string>;
    struct key_hash final {
        auto operator()(const key& value) const noexcept -> std::size_t {
            return std::hash<const void*>{}(value.first) ^ std::hash<std::string>{}(value.second);
        }
    };
    // By name: all, and the free functions with a parameter of a type not
    // known here; by type and name: the members and the other free functions.
    std::unordered_map<std::string, std::vector<const ir_declaration*>> all_;
    std::unordered_map<std::string, std::vector<const ir_declaration*>> any_type_;
    std::unordered_map<key, std::vector<const ir_declaration*>, key_hash> of_type_;
};

}
