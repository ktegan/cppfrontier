#include "phrasing.hpp"

#include "delete_through_base.hpp"
#include "trait_phrasing.hpp"

#include <clang/Basic/DiagnosticIDs.h>
#include <clang/Basic/DiagnosticSema.h>

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <regex>
#include <set>

#include <cppfrontier/type.hpp>

namespace cppfrontier {

auto note_with(const clang_report_group& group, std::initializer_list<unsigned> ids) -> const clang_report* {
    const auto found = std::ranges::find_if(group.notes, [&](const clang_report& note) {
        return std::ranges::find(ids, note.id) != ids.end();
    });
    return found != group.notes.end() ? &*found : nullptr;
}

auto quoted(const std::string& message, std::size_t n) -> std::string {
    auto at = std::size_t{0};
    for (std::size_t index = 0;; ++index) {
        const auto open = message.find('\'', at);
        if (open == std::string::npos) return {};
        const auto close = message.find('\'', open + 1);
        if (close == std::string::npos) return {};
        if (index == n) return message.substr(open + 1, close - open - 1);
        at = close + 1;
    }
}

auto quoted_names(const std::vector<std::string>& names) -> std::string {
    auto result = std::string{};
    for (std::size_t index = 0; index < names.size(); ++index) {
        if (index > 0) result += index + 1 == names.size() ? " or " : ", ";
        result += "'" + names[index] + "'";
    }
    return result;
}

namespace {

using clang::DiagnosticIDs;
using clang::DiagnosticsEngine;
namespace diag = clang::diag;

auto argument(const clang_report& report, std::size_t index) -> std::string {
    return index < report.arguments.size() ? report.arguments[index] : std::string{};
}

// The `index`th argument as Clang's message shows it: `'N'`, `namespace 'N'`.
auto shown(const clang_report& report, std::size_t index) -> std::string {
    return index < report.spelled.size() ? report.spelled[index] : std::string{};
}

// The index of the call's argument that a note counts from 1 in its argument
// `ordinal`, or 0 for the object, which its argument `object` says.
auto argument_index(const clang_report& note, std::size_t object, std::size_t ordinal) -> unsigned {
    return argument(note, object) == "0" ? static_cast<unsigned>(std::stoul(argument(note, ordinal)) - 1) : 0;
}

// Why a candidate that does not take the number of arguments given does not.
struct arity_mismatch final {
    // "at least ", "at most " or empty, and the number.
    std::string bound;
    std::string count;
    std::string given;
};

auto arity_of(const clang_report& note) -> std::optional<arity_mismatch> {
    // The note for one named parameter has its name in place of the number.
    const auto one = note.id == diag::note_ovl_candidate_arity_one;
    if (!one && note.id != diag::note_ovl_candidate_arity) return std::nullopt;
    const auto kind = argument(note, 3);
    return arity_mismatch{kind == "0" ? "at least " : kind == "1" ? "at most " : "",
                          one ? "1" : argument(note, 4), argument(note, 5)};
}

// The message for a returned `std::unexpected<X>`, `from`, that does not
// convert to the `std::expected<T, E>` `to`; empty for other types.
auto returned_error(std::string_view from, std::string_view to) -> std::string {
    constexpr auto unexpected = std::string_view{"std::unexpected<"};
    if (!from.starts_with(unexpected) || !to.starts_with("std::expected<")) return {};
    auto depth = 0;
    auto comma = std::string_view::npos;
    for (auto at = std::size_t{0}; at < to.size(); ++at) {
        if (to[at] == '<' || to[at] == '(') ++depth;
        else if (to[at] == '>' || to[at] == ')') --depth;
        else if (to[at] == ',' && depth == 1) comma = at;
    }
    if (comma == std::string_view::npos) return {};
    from = from.substr(unexpected.size(), from.size() - unexpected.size() - 1);
    to = to.substr(comma + 2, to.size() - comma - 3);
    return "the error type '" + std::string{from} + "' does not convert to '" + std::string{to} +
        "', the error type of this function";
}

auto plural(const std::string& count, std::string_view noun) -> std::string {
    return count + " " + std::string{noun} + (count == "1" ? "" : "s");
}

auto joined(const std::vector<std::string>& values) -> std::string {
    auto text = std::string{};
    for (const auto& value : values) text += (text.empty() ? "" : ", ") + value;
    return text;
}

// The instantiation note of the runtime function `name` (qualified), or null.
auto instantiation_of(const clang_report_group& group, std::string_view name) -> const clang_report* {
    for (const auto& note : group.notes) {
        if (note.id == diag::note_function_template_spec_here && note.function == name) return &note;
    }
    return nullptr;
}

// A failed `static_assert(c, "cpp2:<code>: text")` of the runtime.
auto runtime_assertion(const clang_report_group& group, std::string_view code, std::string text) -> phrased {
    auto result = phrased{.code = std::string{code}};
    if (code == "ufcs-no-viable" || code == "inout-last-use") {
        // The kind `ufcs_local<"f">` in the condition names the function.
        const auto& condition = argument(group.primary, 0);
        auto name = std::string{"$NAME"};
        if (const auto open = condition.find("{\""); open != std::string::npos) {
            if (const auto close = condition.find("\"}", open); close != std::string::npos) {
                name = condition.substr(open + 2, close - open - 2);
            }
        }
        const auto* receiver = instantiation_of(group, "cpp2::ufcs_receiver::operator()");
        if (code == "inout-last-use") {
            result.message = "'" + name + "' takes its object only as an lvalue, such as an 'inout' parameter, "
                "but this is the object's definite last use, so the value the call leaves in it is never used - "
                "to discard it, add '_ = obj;' after the call";
            return result;
        }
        result.message = "no '" + name + "' can be called as 'obj." + name + "(...)' or '" + name + "(obj, ...)'";
        if (receiver != nullptr && receiver->class_types.size() > 1) {
            result.message += ", where the object is '" + receiver->class_types[1] + "' and the arguments are " +
                (receiver->types.empty() ? std::string{"none"} : "(" + joined(receiver->types) + ")");
        }
        return result;
    }
    if (code == "mixed-sign-comparison") {
        // `cmp_less(a, b)` checks the types of `a < b` with `cmp_mixed_signedness_check<A, B>`.
        static constexpr auto comparisons = std::array<std::pair<std::string_view, std::string_view>, 4>{
            {{"cmp_less", "<"}, {"cmp_less_eq", "<="}, {"cmp_greater", ">"}, {"cmp_greater_eq", ">="}}};
        const auto* types = instantiation_of(group, "cpp2::cmp_mixed_signedness_check");
        for (const auto& [name, op] : comparisons) {
            const auto function = "cpp2::" + std::string{name};
            if (types == nullptr || types->types.size() != 2 ||
                (instantiation_of(group, function) == nullptr &&
                 instantiation_of(group, function + "_literal") == nullptr)) {
                continue;
            }
            result.message = "comparing " + types->types[0] + " with " + types->types[1] + " by '" + std::string{op} +
                "' is a mixed signed/unsigned comparison, which is unsafe - use 'as' to change the signedness of "
                "one operand, or unchecked_" + std::string{name} + " to opt out";
            return result;
        }
    }
    if (code.starts_with("as-")) {
        const auto* cast = instantiation_of(group, "cpp2::as_");
        if (cast == nullptr) cast = instantiation_of(group, "cpp2::as");
        if (cast != nullptr && cast->types.size() >= 2) {
            if (code == "as-no-conversion") {
                result.message = "no 'as' conversion from '" + cast->types[1] + "' to '" + cast->types[0] + "'";
                return result;
            }
            result.message = text + " (from '" + cast->types[1] + "' to '" + cast->types[0] + "')";
            return result;
        }
    }
    result.message = std::move(text);
    return result;
}

auto narrowing(const clang_report_group& group, node_kind) -> phrased {
    const auto from = argument(group.primary, 0);
    const auto to = argument(group.primary, 1);
    if (group.primary.id == diag::ext_init_list_constant_narrowing) {
        return {.code = "narrowing-conversion",
                .message = "the value " + from + " does not fit in '" + to + "'; write 'unchecked_narrow<" + to +
                    ">(...)' or change a type"};
    }
    return {.code = "narrowing-conversion",
            .message = "initializing '" + to + "' from '" + from + "' narrows; write 'unchecked_narrow<" + to +
                ">(...)' or change a type"};
}

// The codes of the runtime's assertions, which begin their messages with
// `cpp2:<code>: ` (runtime/README.md).
const auto runtime_codes = std::set<std::string, std::less<>>{
    "abstract-base-assignment", "as-bool-integer", "as-bool-pointer", "as-expected-value",
    "as-narrowing", "as-no-conversion", "as-optional-value", "as-raw-pointer-ownership",
    "as-unsafe-pointer", "as-variant-alternative", "bool-ordering", "comprehension-guard",
    "dangling-reference", "downcast-not-polymorphic", "downcast-without-rtti", "gcc-version",
    "incompatible-comparison", "inout-last-use", "int-to-string-base", "is-value-incomparable",
    "mixed-sign-comparison", "move-argument-held", "move-only-held", "reference-without-initializer",
    "ufcs-no-viable"};

auto static_assertion(const clang_report_group& group, node_kind) -> phrased {
    const auto& message = group.primary.message;
    static const auto coded = std::regex{R"(cpp2:([a-z0-9]+(-[a-z0-9]+)*): )"};
    auto match = std::smatch{};
    if (std::regex_search(message, match, coded) && runtime_codes.contains(match[1].str())) {
        return runtime_assertion(group, match[1].str(), message.substr(match.position(0) + match.length(0)));
    }
    // The translator's or the program's own assertion: its message, if any.
    const auto text = group.primary.id == diag::err_static_assert_requirement_failed
        ? argument(group.primary, 2) : argument(group.primary, 1);
    if (!text.empty()) {
        if (auto repeated = trait_phrasing::repeated_implementation(group, text)) return *std::move(repeated);
        return {.code = "static-assertion", .message = "static assertion failed: " + text, .notes_explain = true};
    }
    return {.code = "static-assertion", .message = message, .clang_text = true, .notes_explain = true};
}

// `group` with the notes only on the candidates that the translated file or a
// lowered header declares, if any: argument-dependent lookup may also find
// others, as `std::apply` for the program's own `apply`.
auto own_candidates(const clang_report_group& group) -> clang_report_group {
    const auto own = [](const clang_report& note) { return note.offset || note.header; };
    if (std::ranges::none_of(group.notes, [&](const auto& note) { return candidate_note(note.id) && own(note); })) {
        return group;
    }
    auto result = clang_report_group{group.primary, {}};
    // The notes after a candidate's say why it does not apply.
    auto kept = true;
    for (const auto& note : group.notes) {
        if (candidate_note(note.id)) kept = own(note);
        if (kept) result.notes.push_back(note);
    }
    return result;
}

auto unsatisfied_constraint(unsigned id) -> bool {
    switch (id) {
    case diag::note_atomic_constraint_evaluated_to_false:
    case diag::note_atomic_constraint_evaluated_to_false_elaborated:
    case diag::note_concept_specialization_constraint_evaluated_to_false:
    case diag::note_single_arg_concept_specialization_constraint_evaluated_to_false:
    case diag::note_expr_requirement_constraints_not_satisfied_simple:
        return true;
    default: return false;
    }
}

// Why a constraint is not satisfied, as Clang's notes say.
auto unsatisfied(const clang_report_group& group) -> std::string {
    auto first = std::string{};
    for (const auto& note : group.notes) {
        if (unsatisfied_constraint(note.id)) {
            const auto text = note.message.starts_with("because ") ? note.message.substr(8) : note.message;
            if (first.empty()) first = text;
            if (auto trait = trait_phrasing::unimplemented(group, text)) return *std::move(trait);
        }
    }
    return first.empty() ? "a constraint is not satisfied" : first;
}

auto no_viable_call(const clang_report_group& all, node_kind) -> phrased {
    const auto group = own_candidates(all);
    const auto name = argument(group.primary, 0);
    // The count is wrong when no candidate takes this many arguments.
    auto counts = std::vector<std::string>{};
    auto passed = std::string{};
    auto counted = true;
    for (const auto& note : group.notes) {
        if (const auto arity = arity_of(note)) {
            const auto count = arity->bound + arity->count;
            if (std::ranges::find(counts, count) == counts.end()) counts.push_back(count);
            passed = arity->given;
        }
        else if (candidate_note(note.id)) counted = false;
    }
    if (counted && !counts.empty()) {
        std::ranges::sort(counts);
        auto takes = std::string{};
        for (const auto& count : counts) takes += (takes.empty() ? "" : " or ") + count;
        return {.code = "argument-count",
                .message = "'" + name + "' takes " + takes + (counts.back().ends_with(" 1") || counts.back() == "1"
                        ? " argument" : " arguments") + ", but this call passes " + passed};
    }
    if (const auto* note = note_with(group, {diag::note_ovl_candidate_bad_value_category});
        note != nullptr && argument(*note, 5) == "0") {
        const auto index = argument_index(*note, 3, 4);
        return {.code = "argument-not-lvalue",
                .message = "argument " + std::to_string(index + 1) + " of '" + name +
                    "' must be an lvalue: its parameter is 'inout' or 'out'",
                .at = phrased::place::argument, .argument = index};
    }
    if (const auto* note = note_with(group, {diag::note_ovl_candidate_bad_cvr})) {
        const auto index = static_cast<unsigned>(std::stoul(argument(*note, 5)) - 1);
        return {.code = "argument-const",
                .message = "argument " + std::to_string(index + 1) + " of '" + name +
                    "' is const, and its parameter is 'inout' or 'out'",
                .at = phrased::place::argument, .argument = index};
    }
    if (note_with(group, {diag::note_ovl_candidate_constraints_not_satisfied,
                          diag::note_ovl_candidate_unsatisfied_constraints,
                          diag::note_ovl_surrogate_constraints_not_satisfied})) {
        return {.code = "constraint-not-satisfied",
                .message = "no '" + name + "' accepts these arguments: " + unsatisfied(group)};
    }
    if (const auto* note = note_with(group, {diag::note_ovl_candidate_bad_conv})) {
        const auto index = argument_index(*note, 5, 6);
        if (std::ranges::find(note->out_types, 4u) != note->out_types.end()) {
            return {.code = "unmarked-out-argument",
                    .message = "argument " + std::to_string(index + 1) + " of '" + name +
                        "' is passed to an 'out' parameter, which sets it - write 'out' before it",
                    .at = phrased::place::argument, .argument = index};
        }
        if (std::ranges::find(note->out_types, 3u) != note->out_types.end()) {
            return {.code = "out-argument",
                    .message = "argument " + std::to_string(index + 1) + " of '" + name +
                        "' is written 'out', and its parameter is not 'out' - remove the 'out'",
                    .at = phrased::place::argument, .argument = index};
        }
        return {.code = "argument-conversion",
                .message = "argument " + std::to_string(index + 1) + " of '" + name + "' has type " +
                    shown(*note, 3) + ", which does not convert to " + shown(*note, 4),
                .at = phrased::place::argument, .argument = index};
    }
    return {.code = "no-viable-call", .message = "no '" + name + "' can be called with these arguments"};
}

auto as_reported(const clang_report_group& group) -> phrased {
    return {.code = "compiler-error", .message = group.primary.message, .clang_text = true, .notes_explain = true};
}

using phrase_function = std::function<phrased(const clang_report_group&, node_kind)>;

// Keyed by the primary diagnostic; an entry may read the notes and the kind of node.
auto table() -> const std::map<unsigned, phrase_function>& {
    static const auto entries = std::map<unsigned, phrase_function>{
        {diag::err_ovl_no_viable_function_in_call, no_viable_call},
        {diag::err_template_arg_must_be_type_suggest, [](const clang_report_group&, node_kind) -> phrased {
            return {.code = "template-argument-not-type",
                    .message = "this template argument must be a type, and a member of a template parameter is read "
                               "as a value - write 'type' before it, as in 'std::vector<type T::value_type>'"};
        }},
        {diag::err_redefinition, [](const clang_report_group& group, node_kind) {
            return trait_phrasing::redefined_implementation(group).value_or(as_reported(group));
        }},
        {diag::err_constraint_depends_on_self, [](const clang_report_group& group, node_kind) {
            return trait_phrasing::recursive_implementation(group).value_or(as_reported(group));
        }},
        {diag::err_ovl_no_viable_object_call, [](const clang_report_group& group, node_kind) -> phrased {
            // A namespace-scope UFCS call, which has no static assertion.
            if (group.primary.function == "cpp2::ufcs_receiver" && group.primary.class_types.size() > 1) {
                return {.code = "ufcs-no-viable",
                        .message = "no '$NAME' can be called as 'obj.$NAME(...)' or '$NAME(obj, ...)', where the object is '" +
                            group.primary.class_types[1] + "'"};
            }
            return {.code = "no-viable-call", .message = "no '$NAME' can be called with these arguments"};
        }},
        {diag::err_ovl_ambiguous_call, [](const clang_report_group& group, node_kind) -> phrased {
            auto count = 0;
            for (const auto& note : group.notes) count += candidate_note(note.id) ? 1 : 0;
            return {.code = "ambiguous-call",
                    .message = "call to " + shown(group.primary, 0) + " is ambiguous: " +
                        std::to_string(count) + " overloads match equally well"};
        }},
        {diag::err_ovl_deleted_init, [](const clang_report_group& group, node_kind) -> phrased {
            return {.code = "deleted-copy",
                    .message = shown(group.primary, 0) +
                        " cannot be copied: its copy constructor is deleted; to move it instead, write 'move'",
                    .at = phrased::place::range};
        }},
        {diag::err_ovl_deleted_call, [](const clang_report_group& group, node_kind) -> phrased {
            return {.code = "deleted-function", .message = shown(group.primary, 1) + " is deleted"};
        }},
        {diag::err_ovl_deleted_oper, [](const clang_report_group& group, node_kind) -> phrased {
            const auto operation = argument(group.primary, 0);
            return {.code = "deleted-function",
                    .message = "operator '" + operation + "' is deleted for these operands" +
                        (operation == "=" ? std::string{"; there is no assignment from this value, or it can only be "
                                                        "moved, as 'move x' or a last use is"}
                                          : std::string{})};
        }},
        {diag::err_ovl_no_viable_oper, [](const clang_report_group& group, node_kind) -> phrased {
            if (argument(group.primary, 0) != "=") return as_reported(group);
            return {.code = "no-assignment",
                    .message = "the type of this object has no '=' that takes this value; to assign a new object "
                               "that a constructor makes from it, name the type, as 'x = T(v)'; a list of one element is '(v,)'"};
        }},
        {diag::err_no_member, [](const clang_report_group& group, node_kind) -> phrased {
            return {.code = "no-member",
                    .message = shown(group.primary, 1) + " has no member " + shown(group.primary, 0)};
        }},
        {diag::err_typecheck_member_reference_struct_union, [](const clang_report_group& group, node_kind) -> phrased {
            return {.code = "no-member", .message = shown(group.primary, 0) + " is not a class, so it has no members"};
        }},
        {diag::err_no_member_suggest, [](const clang_report_group& group, node_kind) -> phrased {
            return {.code = "no-member",
                    .message = shown(group.primary, 1) + " has no member " + shown(group.primary, 0) +
                        "; did you mean " + shown(group.primary, 3) + "?"};
        }},
        {diag::err_undeclared_var_use, [](const clang_report_group& group, node_kind) -> phrased {
            return {.code = "undeclared-name", .message = shown(group.primary, 0) + " is not declared"};
        }},
        {diag::err_undeclared_use_suggest, [](const clang_report_group& group, node_kind) -> phrased {
            return {.code = "undeclared-name",
                    .message = shown(group.primary, 0) + " is not declared; did you mean " +
                        shown(group.primary, 1) + "?"};
        }},
        {diag::err_init_conversion_failed, [](const clang_report_group& group, node_kind) -> phrased {
            return {.code = "no-conversion", .message = group.primary.message, .clang_text = true, .notes_explain = true};
        }},
        {diag::err_typecheck_nonviable_condition, [](const clang_report_group& group, node_kind) -> phrased {
            if (argument(group.primary, 0) == "1") {
                const auto error = returned_error(argument(group.primary, 1), argument(group.primary, 2));
                if (!error.empty()) return {.code = "return-conversion", .message = error};
                return {.code = "return-conversion",
                        .message = "cannot return " + shown(group.primary, 1) +
                            " from a function whose return type is " + shown(group.primary, 2)};
            }
            return {.code = "no-conversion",
                    .message = "no conversion from " + shown(group.primary, 1) + " to " +
                        shown(group.primary, 2)};
        }},
        {diag::err_ovl_no_viable_member_function_in_call, no_viable_call},
        {diag::err_ovl_no_viable_function_in_init, [](const clang_report_group& group, node_kind) -> phrased {
            // The counts, when every candidate takes another number of arguments.
            auto takes = std::set<std::string>{};
            auto given = std::string{};
            auto other = false;
            for (const auto& note : group.notes) {
                if (const auto arity = arity_of(note)) {
                    takes.insert(arity->bound + plural(arity->count, "argument"));
                    given = arity->given;
                }
                else if (candidate_note(note.id)) other = true;
            }
            if (!given.empty() && !other) {
                auto list = std::string{};
                for (const auto& value : takes) list += (list.empty() ? "" : " or ") + value;
                return {.code = "constructor-arguments",
                        .message = shown(group.primary, 0) + " cannot be constructed from " +
                            plural(given, "argument") + "; its constructors take " + list};
            }
            return {.code = "constructor-arguments",
                    .message = "no constructor of " + shown(group.primary, 0) + " accepts these arguments"};
        }},
        {diag::err_typecheck_invalid_operands, [](const clang_report_group& group, node_kind) -> phrased {
            return {.code = "invalid-operands",
                    .message = "no operator takes operands of types " + shown(group.primary, 0) + " and " +
                        shown(group.primary, 1)};
        }},
        {diag::err_override_exception_spec, [](const clang_report_group&, node_kind) -> phrased {
            return {.code = "override-noexcept",
                    .message = "this overrides a noexcept function, so it must be declared 'noexcept' after its "
                               "parameters, which experiment 'checked-noexcept' adds"};
        }},
        {diag::err_typecheck_assign_const, [](const clang_report_group& group, node_kind) -> phrased {
            // The runtime returns the element that a subscript names.
            const auto name = quoted(group.primary.message);
            return {.code = "assign-to-const",
                    .message = "cannot assign to " + (name.starts_with("assert_in_bounds") ? "this element" : "'" + name + "'") +
                        ": it is const",
                    .at = phrased::place::range};
        }},
        {diag::ext_init_list_type_narrowing, narrowing},
        {diag::ext_init_list_variable_narrowing, narrowing},
        {diag::ext_init_list_constant_narrowing, narrowing},
        {diag::err_template_arg_list_constraints_not_satisfied, [](const clang_report_group& group, node_kind) -> phrased {
            return {.code = "constraint-not-satisfied",
                    .message = "'" + argument(group.primary, 1) + "' cannot have these template arguments: " +
                        unsatisfied(group)};
        }},
        {diag::err_static_assert_failed, static_assertion},
        {diag::err_static_assert_requirement_failed, static_assertion},
    };
    return entries;
}

// The code of the translator's own report (as `delete_through_base`), whose
// message is `cpp2:<code>: <message>`, or empty.
auto translator_code(const clang_report& report) -> std::string_view {
    const auto message = std::string_view{report.message};
    if (!DiagnosticIDs::IsCustomDiag(report.id) || !message.starts_with("cpp2:")) return {};
    const auto colon = message.find(": ");
    return colon == std::string_view::npos ? std::string_view{} : message.substr(5, colon - 5);
}

}

auto phrase(const clang_report_group& group, node_kind kind) -> phrased {
    if (const auto found = table().find(group.primary.id); found != table().end()) {
        return found->second(group, kind);
    }
    if (const auto code = translator_code(group.primary); !code.empty()) {
        return {.code = std::string{code},
                .message = group.primary.message.substr(std::string_view{"cpp2:: "}.size() + code.size())};
    }
    const auto warning = group.primary.level == DiagnosticsEngine::Warning;
    return {.code = warning ? "compiler-warning" : "compiler-error", .message = group.primary.message,
            .clang_text = true, .notes_explain = true};
}

auto call_failure(const clang_report_group& all) -> std::string {
    if (all.primary.id != diag::err_ovl_no_viable_function_in_call &&
        all.primary.id != diag::err_ovl_no_viable_member_function_in_call) {
        return {};
    }
    const auto group = own_candidates(all);
    const auto whole = no_viable_call(group, node_kind::generated);
    if (whole.code == "argument-count") return whole.message;
    // Each candidate's notes: its own, and those after it.
    auto candidates = std::vector<clang_report_group>{};
    for (const auto& note : group.notes) {
        if (candidate_note(note.id)) candidates.push_back({group.primary, {}});
        if (!candidates.empty()) candidates.back().notes.push_back(note);
    }
    const auto same = std::ranges::all_of(candidates, [&](const clang_report_group& candidate) {
        const auto reason = no_viable_call(candidate, node_kind::generated);
        return reason.code != "no-viable-call" && reason.message == whole.message;
    });
    return same && !candidates.empty() ? whole.message : std::string{};
}

auto undefined_behavior(const clang_report& report) -> bool {
    switch (report.id) {
    // A function that no path returns a value from; one that only some paths
    // do not ("in all control paths") may be ended by a call that does not
    // return, so it is left to `missing-return`.
    case diag::warn_falloff_nonvoid: return argument(report, 1) == "0";
    case diag::warn_call_to_pure_virtual_member_function_from_ctor_dtor:
    case diag::warn_shift_negative:
    case diag::warn_shift_gt_typewidth:
    case diag::warn_remainder_division_by_zero:
    case diag::warn_uninit_self_reference_in_init:
    case diag::warn_uninit_self_reference_in_reference_init:
    case diag::warn_array_index_exceeds_bounds:
    case diag::warn_array_index_precedes_bounds:
    case diag::warn_binding_null_to_reference:
    case diag::warn_ret_stack_addr_ref:
        return true;
    default: return translator_code(report) == delete_through_base_code;
    }
}

auto context_note(unsigned id) -> bool {
    switch (id) {
    case diag::note_template_class_instantiation_here:
    case diag::note_template_member_class_here:
    case diag::note_function_template_spec_here:
    case diag::note_template_member_function_here:
    case diag::note_template_static_data_member_def_here:
    case diag::note_template_type_alias_instantiation_here:
    case diag::note_template_exception_spec_instantiation_here:
    case diag::note_template_nsdmi_here:
    case diag::note_template_default_arg_checking:
    case diag::note_in_declaration_of_implicit_special_member:
    case diag::note_function_template_deduction_instantiation_here:
    case diag::note_template_requirement_instantiation_here:
    case diag::note_checking_constraints_for_function_here:
    case diag::note_checking_constraints_for_template_id_here:
    case diag::note_constraint_substitution_here:
    case diag::note_init_list_narrowing_silence:
        return true;
    default: return false;
    }
}

auto changes_const_object(const clang_report_group& group) -> bool {
    if (group.primary.id == diag::err_member_function_call_bad_cvr) return true;
    return note_with(group, {diag::note_ovl_candidate_bad_cvr_this}) != nullptr &&
        std::ranges::none_of(group.notes, [](const clang_report& note) {
            return candidate_note(note.id) && note.id != diag::note_ovl_candidate_bad_cvr_this;
        });
}

auto declaration_note(unsigned id) -> bool {
    switch (id) {
    case diag::note_declared_at:
    case diag::note_previous_decl:
    case diag::note_entity_declared_at:
    case diag::note_callee_decl:
    case diag::note_member_declared_at:
    case diag::note_previous_definition:
    case diag::note_typecheck_assign_const:
        return true;
    default: return false;
    }
}

namespace {

// The IDs of Clang's semantic diagnostics whose names `accept` takes.
template <typename Accept>
auto ids_named(const Accept& accept) -> std::set<unsigned> {
    auto ids = std::set<unsigned>{};
#define DIAG(ENUM, ...) \
    if (accept(std::string_view{#ENUM})) ids.insert(diag::ENUM);
#include <clang/Basic/DiagnosticSemaKinds.inc>
#undef DIAG
    return ids;
}

}

auto candidate_note(unsigned id) -> bool {
    static const auto candidates = ids_named([](std::string_view name) { return name.starts_with("note_ovl_candidate"); });
    return candidates.contains(id);
}

auto rule_of(const clang_report& report) -> clang_rule {
    // -Wconstant-conversion and the like, and -Wdangling.
    static const auto conversions = ids_named([](std::string_view name) { return name.starts_with("warn_impcast_"); });
    static const auto dangling = ids_named([](std::string_view name) {
        return name.starts_with("warn_") && name.find("dangling") != std::string_view::npos;
    });
    switch (report.id) {
    case diag::err_typecheck_nonviable_condition: {
        // The early return of a `?` returns one of these types.
        const auto type = argument(report, 1);
        return argument(report, 0) == "1" && (type == "std::nullopt_t" || type.starts_with("std::unexpected<"))
            ? clang_rule::empty_return : clang_rule::other;
    }
    case diag::ext_init_list_type_narrowing:
    case diag::ext_init_list_variable_narrowing:
    case diag::ext_init_list_constant_narrowing:
    case diag::warn_float_overflow:
    case diag::warn_float_underflow: return clang_rule::narrowing;
    case diag::warn_stringcompare:
    case diag::warn_array_comparison:
    case diag::warn_depr_array_comparison:
    case diag::warn_array_comparison_cxx26: return clang_rule::address_comparison;
    case diag::warn_unused_result: return clang_rule::ignored_result;
    case diag::warn_shift_negative:
    case diag::warn_shift_gt_typewidth: return clang_rule::shift_count;
    case diag::warn_remainder_division_by_zero: return clang_rule::division_by_zero;
    case diag::warn_call_to_pure_virtual_member_function_from_ctor_dtor: return clang_rule::pure_virtual_call;
    case diag::warn_ret_local_temp_addr_ref:
    case diag::warn_ret_stack_addr_ref: return clang_rule::returned_address;
    default: break;
    }
    if (conversions.contains(report.id)) return clang_rule::narrowing;
    return dangling.contains(report.id) ? clang_rule::dangling : clang_rule::other;
}

}
