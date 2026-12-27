#include "fact_entries.hpp"

#include "../included_headers.hpp"
#include "source_words.hpp"

#include <algorithm>
#include <ranges>
#include <string_view>

namespace cppfrontier::lsp {

namespace {

auto passing_name(passing value) -> std::string_view {
    switch (value) {
    case passing::in: return "in";
    case passing::inout: return "inout";
    case passing::out: return "out";
    case passing::move: return "move";
    case passing::forward: return "forward";
    case passing::copy: return "copy";
    }
    return "";
}

class fact_reader final {
public:
    // `lines` holds the lines of each file: the document's, then each header's.
    fact_reader(const clang_facts& known, std::vector<const std::vector<std::string>*> lines, std::string document,
                std::vector<std::string> headers)
        : known_{known}, lines_{std::move(lines)}, document_{std::move(document)}, headers_{std::move(headers)} {}

    auto read() -> document_facts {
        auto result = std::vector<std::vector<fact_entry>>(lines_.size());
        for (const auto& node : known_.nodes()) {
            if (node.file >= lines_.size()) continue;
            if (auto entry = entry_of(node)) result[node.file].push_back(std::move(*entry));
        }
        return {std::move(result), std::move(classes_)};
    }

private:
    // The text of `node` in `context`, and what it refers to.
    auto describe(const cpp2_ref& node, context_id context) const -> std::pair<std::string, std::optional<decl_ref>> {
        const auto type = known_.type_of(node, context);
        if (node.kind == node_kind::call) {
            const auto callee = known_.callee(node, context);
            if (!callee) return {};
            auto text = known_.decl(callee->function).qualified_name + ": (";
            for (auto index = std::size_t{0}; index < callee->parameters.size(); ++index) {
                if (index > 0) text += ", ";
                text += std::string{passing_name(callee->parameters[index].how)} + " " +
                        known_.type(callee->parameters[index].type).cpp2;
            }
            text += ")";
            if (type) text += " -> " + known_.type(*type).cpp2;
            return {text, callee->function};
        }
        const auto declaration = known_.declaration(node, context);
        if (declaration) {
            auto text = known_.decl(*declaration).qualified_name;
            // Not a placeholder such as a member function's `<bound member function type>`.
            // Nor a type's own name.
            if (type && !known_.type(*type).cpp2.starts_with('<') && known_.type(*type).cpp2 != text) {
                text += ": " + known_.type(*type).cpp2;
            }
            return {text, declaration};
        }
        // A written type, such as `int`; a member's `.` has no text.
        const auto& bindings = known_.bindings(node);
        const auto written = std::ranges::all_of(bindings, [](const binding& value) {
            return value.source == binding_source::type;
        });
        if (type && written && node.kind != node_kind::member) return {known_.type(*type).cpp2, std::nullopt};
        return {};
    }

    auto called(const cpp2_ref& node, const callee_info& callee) const -> std::shared_ptr<const signature> {
        const auto& function = known_.decl(callee.function);
        const auto at = spelled(*lines_[node.file], node.span, unqualified(function.qualified_name), false).begin;
        // A function not a member called as one takes the object first.
        const auto ufcs = !function.parent && at.column > 1 && line_at(*lines_[node.file], at.line)[at.column - 2] == '.';
        auto& shared = called_[{callee.function, ufcs}];
        if (shared) return shared;
        auto parameters = std::vector<std::string>{};
        for (const auto& parameter : callee.parameters) {
            parameters.push_back(std::string{passing_name(parameter.how)} + " " + known_.type(parameter.type).cpp2);
        }
        const auto type = callee.constructor ? std::nullopt : known_.type_of(node, pattern_context);
        const auto result = type ? known_.type(*type).cpp2 : std::string{};
        shared = std::make_shared<const signature>(signature_with(function.qualified_name, parameters,
                                                                  result != "void" ? result : std::string{}, ufcs ? 1 : 0));
        return shared;
    }

    auto entry_of(const cpp2_ref& node) const -> std::optional<fact_entry> {
        switch (node.kind) {
        case node_kind::name:
        case node_kind::member:
        case node_kind::type:
        case node_kind::capture:
        case node_kind::call: break;
        default: return std::nullopt;
        }
        const auto& bindings = known_.bindings(node);
        auto entry = fact_entry{.span = node.span, .call = node.kind == node_kind::call};
        const auto declaration = std::ranges::any_of(bindings, [](const binding& value) {
            return value.source == binding_source::declaration;
        });
        auto [text, referred] = describe(node, pattern_context);
        const auto file = node.file;
        // A dependent name of a template's pattern: what each instantiation says.
        if (text.empty() || !known_.type_of(node, pattern_context)) {
            auto contexts = std::vector<context_id>{};
            for (const auto& value : bindings) {
                if (value.context != pattern_context && std::ranges::find(contexts, value.context) == contexts.end()) {
                    contexts.push_back(value.context);
                }
            }
            std::ranges::sort(contexts);
            for (const auto context : contexts) {
                auto [instantiated, found] = describe(node, context);
                if (instantiated.empty()) continue;
                if (!referred) referred = found;
                else if (found && *found != *referred) entry.several = true;
                if (!text.empty()) text += "\n";
                text += "in " + known_.context_name(context) + ": " + instantiated;
            }
        }
        if (text.empty()) return std::nullopt;
        entry.hover = std::move(text);
        if (referred) entry.target = target_of(known_.decl(*referred), file);
        const auto type = known_.type_of(node, pattern_context);
        const auto named = type ? known_.type(*type).declaration : std::optional<decl_ref>{};
        entry.foreign_type = !type || (named && !known_.decl(*named).cpp2);
        if (entry.call) {
            if (const auto callee = known_.callee(node, pattern_context)) entry.called = called(node, *callee);
        }
        if (type && !known_.type(*type).dependent) {
            auto& shared = types_[*type];
            if (!shared) shared = std::make_shared<const fact_type>(known_.type(*type).cpp2, known_.class_key(*type));
            entry.type = shared;
            if (!shared->class_key.empty() && file == 0) {
                classes_.try_emplace(shared->class_key, *type, entry.foreign_type);
            }
        }
        // A name declares what it binds when it is within the declaration.
        entry.declares = declaration && (!entry.target || (entry.target->path.empty() &&
            entry.target->span.begin <= entry.span.begin && entry.span.begin <= entry.target->span.end));
        entry.name = entry.target ? spelled(*lines_[file], entry.span, entry.target->name, !entry.call) : entry.span;
        return entry;
    }

    // The path of file `file`, as `entries` numbers them.
    auto path_of(std::uint32_t file) const -> const std::string& {
        return file == 0 ? document_ : headers_[file - 1];
    }

    // What `declaration` is to file `from`.
    auto target_of(const decl_info& declaration, std::uint32_t from) const -> std::optional<fact_target> {
        auto result = fact_target{.name = unqualified(declaration.qualified_name)};
        if (declaration.cpp2) {
            const auto file = declaration.cpp2->file;
            if (file > headers_.size() || (file == 0 && from != 0 && document_.empty())) return std::nullopt;
            if (file != from) result.path = path_of(file);
            result.span = declaration.cpp2->span;
            return result;
        }
        if (declaration.file.empty() || declaration.line == 0) return std::nullopt;
        result.path = canonical_path(declaration.file);
        if (result.path == path_of(from)) result.path.clear();
        result.span = {{declaration.line, 0}, {declaration.line, 0}};
        return result;
    }

    const clang_facts& known_;
    std::vector<const std::vector<std::string>*> lines_;
    std::string document_;
    // The canonical path of each lowered header.
    std::vector<std::string> headers_;
    mutable std::map<std::string, std::pair<type_ref, bool>> classes_;
    mutable std::map<type_ref, std::shared_ptr<const fact_type>> types_;
    mutable std::map<std::pair<decl_ref, bool>, std::shared_ptr<const signature>> called_;
};

}

auto moved(fact_entry value, const line_change& change) -> std::optional<fact_entry> {
    const auto span = moved(value.span, change);
    const auto name = moved(value.name, change);
    if (!span || !name) return std::nullopt;
    value.span = *span;
    value.name = *name;
    if (value.target && value.target->path.empty()) {
        const auto target = moved(value.target->span, change);
        if (!target) return std::nullopt;
        value.target->span = *target;
    }
    return value;
}

auto read_facts(const clang_facts& known, std::vector<const std::vector<std::string>*> lines,
                std::string document, std::vector<std::string> headers) -> document_facts {
    return fact_reader{known, std::move(lines), std::move(document), std::move(headers)}.read();
}

auto target_key(const fact_target& target, const std::string& document) -> std::string {
    return (target.path.empty() ? document : target.path) + ":" + std::to_string(target.span.begin.line) + ":" +
           target.name;
}

auto entry_at(const std::vector<fact_entry>& entries, source_position position) -> const fact_entry* {
    const fact_entry* result = nullptr;
    for (const auto& entry : entries) {
        if (position < entry.span.begin || entry.span.end < position) continue;
        if (result == nullptr || (result->call && !entry.call) ||
            (result->call == entry.call && result->span.begin <= entry.span.begin && entry.span.end <= result->span.end)) {
            result = &entry;
        }
    }
    // A qualifier of a qualified name, which Clang binds only as part of it.
    if (result != nullptr && !result->call && std::ranges::any_of(entries, [&](const fact_entry& other) {
            return &other != result && !other.call && result->span.begin <= other.span.begin &&
                   other.span.end <= result->span.end && other.span != result->span &&
                   (position < other.span.begin || other.span.end < position);
        })) {
        return nullptr;
    }
    return result;
}

auto signature_with(const std::string& name, const std::vector<std::string>& parameters, const std::string& result,
                    std::size_t skipped) -> signature {
    auto value = signature{.label = name + ": ("};
    for (auto index = std::size_t{0}; index < parameters.size(); ++index) {
        if (index > 0) value.label += ", ";
        const auto begin = value.label.size();
        value.label += parameters[index];
        if (index >= skipped) value.parameters.emplace_back(begin, value.label.size());
    }
    value.variadic = !value.parameters.empty() && parameters.back().find("...:") != std::string::npos;
    value.label += ")";
    if (!result.empty()) value.label += " -> " + result;
    return value;
}

}
