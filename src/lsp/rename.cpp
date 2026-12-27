#include "rename.hpp"

#include <cppfrontier/pipeline.hpp>
#include <cppfrontier/token.hpp>

#include "../included_headers.hpp"
#include "../metafunction_names.hpp"
#include "../name_spelling.hpp"
#include "../scope_model.hpp"
#include "source_words.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <ranges>
#include <set>
#include <tuple>
#include <utility>

namespace cppfrontier::lsp {

namespace {

// Where a declaration's name is: the file that declares it, by its canonical
// path (an untitled document's URI), and the name's first character.
struct declaration_place final {
    std::string file;
    source_position at;
    auto operator==(const declaration_place&) const -> bool = default;
};

// Whether offset `at` of a string literal's `text` is inside an interpolation `(...)$`.
auto interpolated(std::string_view text, std::size_t at) -> bool {
    for (auto close = text.find(")$"); close != std::string_view::npos; close = text.find(")$", close + 2)) {
        auto depth = 0;
        for (auto open = close; open-- > 0;) {
            if (text[open] == ')') ++depth;
            else if (text[open] == '(' && depth-- == 0) {
                if (open < at && at < close) return true;
                break;
            }
        }
    }
    return false;
}

auto use_of(const searched_file& file, source_position position) -> word_use {
    const auto index = static_cast<std::size_t>(position.line) - 1;
    if (index >= file.categories.size()) return word_use::text;
    const auto category = file.categories[index].category;
    if (category == source_category::cpp1 || category == source_category::preprocessor) {
        return cpp1_use(line_at(file.lines, position.line), position.column - 1);
    }
    if (category != source_category::cpp2) return word_use::text;
    // The innermost token: a function expression's follow the token that names it.
    const token* inner = nullptr;
    for (const auto& value : file.translation->tokens) {
        if (value.span.begin <= position && position < value.span.end &&
            (inner == nullptr || inner->span.begin < value.span.begin || value.span.end < inner->span.end)) {
            inner = &value;
        }
    }
    if (inner == nullptr) return word_use::text;
    const auto& found = *inner;
    switch (found.kind) {
    case token_kind::identifier:
    case token_kind::pointer_dereference: return word_use::code;
    case token_kind::keyword: return word_use::keyword;
    case token_kind::string_literal:
        return found.span.begin.line == position.line &&
                       interpolated(found.text, position.column - found.span.begin.column)
                   ? word_use::code
                   : word_use::text;
    default: return word_use::text;
    }
}

// The columns [begin, end) of the word around 1-based `column` of `line`, or
// of the word that ends there.
auto word_around(std::string_view line, std::uint32_t column)
    -> std::optional<std::pair<std::uint32_t, std::uint32_t>> {
    auto at = std::min<std::size_t>(column == 0 ? 0 : column - 1, line.size());
    if ((at == line.size() || !word_character(line[at])) && at > 0 && word_character(line[at - 1])) --at;
    if (at == line.size() || !word_character(line[at])) return std::nullopt;
    auto begin = at;
    while (begin > 0 && word_character(line[begin - 1])) --begin;
    auto end = at;
    while (end < line.size() && word_character(line[end])) ++end;
    return std::pair{static_cast<std::uint32_t>(begin + 1), static_cast<std::uint32_t>(end + 1)};
}

// Why `name` cannot name a declaration, or empty when it can.
auto new_name_error(std::string_view name) -> std::string {
    const auto quoted = "'" + std::string{name} + "'";
    if (name.empty() || std::isdigit(static_cast<unsigned char>(name.front())) != 0 ||
        !std::ranges::all_of(name, word_character)) {
        return quoted + " is not an identifier";
    }
    if (is_cpp2_keyword(name) || is_cpp1_reserved_name(name) ||
        std::ranges::find(cpp2_contextual_words, name) != std::end(cpp2_contextual_words)) {
        return quoted + " is a keyword";
    }
    if (name == "_") return "'_' declares no name";
    // Reserved for the implementation, and for the translator's own names.
    if (name.find("__") != std::string_view::npos ||
        (name.size() > 1 && name[0] == '_' && std::isupper(static_cast<unsigned char>(name[1])) != 0)) {
        return quoted + " is reserved for the implementation";
    }
    return {};
}

// The file a line `#include "path"` or `#include <path>` names, by its file name.
auto included_name(std::string_view line) -> std::optional<std::string> {
    line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
    if (!line.starts_with('#')) return std::nullopt;
    line.remove_prefix(1);
    line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
    if (!drop_prefix(line, "include")) return std::nullopt;
    line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
    if (line.empty() || (line.front() != '"' && line.front() != '<')) return std::nullopt;
    const auto close = line.find(line.front() == '"' ? '"' : '>', 1);
    if (close == std::string_view::npos) return std::nullopt;
    return std::filesystem::path{std::string{line.substr(1, close - 1)}}.filename().string();
}

// The `.cpp2` and `.h2` files under `root`, but in a directory whose name
// begins with `.`, that include the header at canonical `header`, directly or
// through other headers, as the file names they include say; but those in
// `searched`.
auto including_files(const std::string& root, const std::string& header, const std::set<std::string>& searched)
    -> std::vector<std::string> {
    namespace fs = std::filesystem;
    struct file final {
        std::string path;
        std::vector<std::string> includes;
        bool includes_header = false;
    };
    auto files = std::vector<file>{};
    auto error = std::error_code{};
    for (auto at = fs::recursive_directory_iterator{root, fs::directory_options::skip_permission_denied, error};
         !error && at != fs::recursive_directory_iterator{}; at.increment(error)) {
        if (at->is_directory(error)) {
            if (at->path().filename().string().starts_with('.')) at.disable_recursion_pending();
            continue;
        }
        if (at->path().extension() != source_extension && at->path().extension() != header_extension) continue;
        auto value = file{.path = canonical_path(at->path().string()), .includes = {}};
        auto input = std::ifstream{at->path(), std::ios::binary};
        for (auto line = std::string{}; std::getline(input, line);) {
            if (auto name = included_name(line)) value.includes.push_back(std::move(*name));
        }
        files.push_back(std::move(value));
    }
    auto names = std::set<std::string>{fs::path{header}.filename().string()};
    for (auto changed = true; changed;) {
        changed = false;
        for (auto& value : files) {
            if (value.includes_header || value.path == header ||
                std::ranges::none_of(value.includes, [&](const std::string& name) { return names.contains(name); })) {
                continue;
            }
            value.includes_header = changed = true;
            if (value.path.ends_with(header_extension)) names.insert(fs::path{value.path}.filename().string());
        }
    }
    auto result = std::vector<std::string>{};
    for (const auto& value : files) {
        if (value.includes_header && !searched.contains(value.path)) result.push_back(value.path);
    }
    std::ranges::sort(result);
    return result;
}

// The innermost declaration among `declarations` and their members whose span holds `position`.
auto declaration_around(const std::vector<ir_declaration>& declarations, source_position position)
    -> const ir_declaration* {
    for (const auto& value : declarations) {
        if (value.is_generated || position < value.span.begin || value.span.end < position) continue;
        const auto* inner = declaration_around(value.members, position);
        return inner != nullptr ? inner : &value;
    }
    return nullptr;
}

// Whether a member function `virtual`, `override` or `final` named `name` is among `declarations`.
auto declares_virtual(const std::vector<ir_declaration>& declarations, std::string_view name) -> bool {
    return std::ranges::any_of(declarations, [&](const ir_declaration& value) {
        const auto specified = value.kind == declaration_kind::function && value.name == name &&
                               !value.parameters.empty() &&
                               value.parameters.front().this_specifier != virtual_specifier::none;
        return specified || declares_virtual(value.members, name);
    });
}

// The metafunctions whose members a rename keeps: they neither make members
// of names derived from a member's nor match members by name.
constexpr std::string_view renamable_metafunctions[] = {
    metafunction_name::value, metafunction_name::weakly_ordered_value,
    metafunction_name::partially_ordered_value, metafunction_name::ordered,
    metafunction_name::weakly_ordered, metafunction_name::partially_ordered,
    metafunction_name::basic_value, metafunction_name::copyable,
    metafunction_name::copy_constructible, metafunction_name::hashable,
    metafunction_name::struct_type, metafunction_name::noncopyable,
    metafunction_name::cpp1_rule_of_zero, metafunction_name::print, metafunction_name::enum_type,
    metafunction_name::flag_enum};

// Whether the name at `place` of `file`, whose line is `text`, is called by
// UFCS, `x.name(...)`, on an object whose type is not known, or is a class
// that Cpp2 code does not declare.
auto ufcs_object_unknown(const searched_file& file, std::string_view text, source_position place) -> bool {
    auto before = text.substr(0, place.column - 1);
    while (!before.empty() && (before.back() == ' ' || before.back() == '\t')) before.remove_suffix(1);
    if (!before.ends_with('.') || before.ends_with("..")) return false;
    const auto dot = static_cast<std::uint32_t>(before.size());
    // The object: the outermost entry that ends at the `.`.
    const fact_entry* object = nullptr;
    for (const auto& value : *file.facts) {
        if (value.span.end.line == place.line && value.span.end.column == dot &&
            (object == nullptr || value.span.begin < object->span.begin)) {
            object = &value;
        }
    }
    return object == nullptr || object->foreign_type;
}

// One rename, whose steps each return why it cannot be made, or nothing.
class renaming final {
public:
    explicit renaming(const rename_request& request) : request_{request}, files_{request.files} {}

    auto run() -> rename_response {
        using step = std::string (renaming::*)();
        for (const auto next : {step{&renaming::find_target}, step{&renaming::check_declaration},
                                step{&renaming::check_includers}, step{&renaming::collect_edits},
                                step{&renaming::check_other_spellings}, step{&renaming::check_new_name}}) {
            if (auto error = (this->*next)(); !error.empty()) {
                return {.error = std::move(error), .span = result_.span, .name = result_.name, .edits = {}, .note = {}};
            }
        }
        return std::move(result_);
    }

private:
    // Finds the name at the position, and the declaration it declares or refers to.
    auto find_target() -> std::string {
        const auto& here = request_.here;
        const auto line = line_at(here.lines, request_.position.line);
        const auto word = word_around(line, request_.position.column);
        if (!word) return "No name is at this position";
        const auto at = source_position{request_.position.line, word->first};
        name_ = std::string{line.substr(word->first - 1, word->second - word->first)};
        quoted_ = "'" + name_ + "'";
        result_.span = {at, {at.line, word->second}};
        result_.name = name_;
        switch (use_of(here, at)) {
        case word_use::keyword: return quoted_ + " is a keyword";
        case word_use::cpp1: return quoted_ + " is on a Cpp1 line, whose names rename does not resolve";
        case word_use::text: return quoted_ + " is in a comment or a string, not a name";
        case word_use::code: break;
        }
        if (here.facts == nullptr) {
            return "The document " + here.unbound + ", so what its names refer to is not known";
        }
        const auto target = declaration_of(here, at);
        if (!target) return "What " + quoted_ + " declares or refers to is not known";
        target_ = *target;
        const auto declaring = std::ranges::find_if(files_, [&](const searched_file& file) {
            return file.key() == target_.file;
        });
        if (declaring == files_.end()) {
            return quoted_ + " is declared in " + target_.file +
                ", which is not an open document or a .h2 header that one includes";
        }
        declaring_ = &*declaring;
        return {};
    }

    // Finds the declaration in the source, and checks that its name is
    // written only where it is used.
    auto check_declaration() -> std::string {
        const auto category = target_.at.line <= declaring_->categories.size()
            ? declaring_->categories[target_.at.line - 1].category : source_category::empty;
        if (category != source_category::cpp2) return quoted_ + " is declared on a Cpp1 line";
        const auto& program = declaring_->translation->program;
        const auto symbol = std::ranges::find_if(program.symbols, [&](const cppfrontier::symbol& value) {
            return !value.included && value.name == name_ &&
                   name_place(declaring_->lines, value.span.begin, name_) == target_.at;
        });
        const auto spelled = word_at(line_at(declaring_->lines, target_.at.line), target_.at.column) == name_;
        if (!spelled || (symbol != program.symbols.end() && symbol->generated)) {
            return quoted_ + " is generated by a metafunction or the translator, not declared in the source";
        }
        if (symbol == program.symbols.end()) return "The declaration of " + quoted_ + " is not known";
        // A member a metafunction replaces has no declaration of its own, only its type's.
        declared_ = find_declaration(program.declarations, symbol->id);
        const auto* owner = find_declaration(program.declarations, symbol->parent);
        const auto in_type = owner != nullptr && owner->kind == declaration_kind::type;
        if (in_type) {
            for (const auto& applied : owner->metafunctions) {
                if (std::ranges::find(renamable_metafunctions, applied.name) == std::end(renamable_metafunctions)) {
                    return quoted_ + " is a member of a type that @" + applied.name +
                        " applies to, which may make or match members by its name";
                }
            }
        }
        const auto& entries = scopes_.emplace(program).entries();
        const auto found = std::ranges::find(entries, symbol->id, &scope_model::entry::symbol);
        entry_ = found != entries.end() ? &*found : nullptr;
        if (entry_ == nullptr && !in_type) return "The declaration of " + quoted_ + " is not known";
        const auto function = declared_ != nullptr && declared_->kind == declaration_kind::function;
        free_function_ = function && !in_type;
        if (function && in_type) {
            const auto owner_entry = std::ranges::find(entries, owner->symbol, &scope_model::entry::symbol);
            const auto has_base = owner_entry != entries.end() && !owner_entry->bases.empty();
            if (has_base || std::ranges::any_of(files_, [&](const searched_file& file) {
                    return declares_virtual(file.translation->program.declarations, name_);
                })) {
                return quoted_ + " is a member function that may override, or be overridden by, "
                                 "functions of its name in other types";
            }
        }
        return {};
    }

    // Checks that each file of the workspace that may include the declaring
    // header is searched.
    auto check_includers() -> std::string {
        if (!target_.file.ends_with(header_extension)) return {};
        if (request_.workspace.empty()) {
            return quoted_ + " is declared in a header, and without a workspace folder the files "
                             "that include it are not known";
        }
        auto searched = std::set<std::string>{};
        for (const auto& file : files_) searched.insert(file.key());
        const auto others = including_files(request_.workspace, target_.file, searched);
        if (others.empty()) return {};
        return quoted_ + " is declared in a header that " + others.front() +
            (others.size() > 1 ? " and " + std::to_string(others.size() - 1) + " other files" : "") +
            " include, which rename searches only once open";
    }

    // Calls `visit(line, place)` where `word` is written in `file`,
    // until it returns an error.
    static auto each_word(const searched_file& file, std::string_view word, auto&& visit) -> std::string {
        for (std::uint32_t number = 1; number <= file.lines.size(); ++number) {
            const auto line = std::string_view{file.lines[number - 1]};
            for (const auto column : word_columns(line, word)) {
                if (auto error = visit(line, source_position{number, column}); !error.empty()) return error;
            }
        }
        return {};
    }

    // Finds each name that refers to the declaration.
    auto collect_edits() -> std::string {
        for (const auto& file : files_) {
            for (const auto& value : file.translation->tokens) {
                if (value.escaped_identifier && value.text == name_) {
                    return file.place(escaped_name(name_), value.span.begin) +
                        " names it escaped, which rename does not rewrite";
                }
            }
            auto error = each_word(file, name_, [&](std::string_view line, source_position place) -> std::string {
                switch (use_of(file, place)) {
                case word_use::keyword:
                case word_use::text: return {};
                case word_use::cpp1:
                    return file.place(name_, place) + " is on a Cpp1 line, whose names rename does not resolve";
                case word_use::code: break;
                }
                if (file.facts == nullptr) {
                    return file.place(name_, place) + " is in a file that " + file.unbound +
                        ", so what it refers to is not known";
                }
                const auto refers = declaration_of(file, place);
                if (!refers) return "What " + file.place(name_, place) + " refers to is not known";
                if (*refers != target_) return {};
                // A UFCS call `x.f()` of a function calls a member `f` of
                // the object's type in its place.
                if (free_function_ && !ufcs_unknown_ && ufcs_object_unknown(file, line, place)) {
                    ufcs_unknown_ = file.place(name_, place);
                }
                result_.edits.push_back({file.uri, file.open ? std::string{} : file.path,
                                         {place, {place.line, place.column + static_cast<std::uint32_t>(name_.size())}}});
                return {};
            });
            if (!error.empty()) return error;
        }
        std::ranges::sort(result_.edits, {}, [](const location_response& value) {
            return std::tuple{value.uri, value.span.begin};
        });
        return {};
    }

    // Checks that no reference spells the name otherwise, as a generated accessor's does.
    auto check_other_spellings() -> std::string {
        for (const auto& file : files_) {
            if (file.facts == nullptr) continue;
            for (const auto& value : *file.facts) {
                if (!value.target ||
                    (value.target->path.empty() ? file.key() : value.target->path) != target_.file) {
                    continue;
                }
                const auto& span = value.target->span;
                if (span.begin.column == 0 ? span.begin.line != target_.at.line
                                           : target_.at < span.begin || span.end < target_.at) {
                    continue;
                }
                const auto at = value.name.begin;
                if (declaration_of(file, at) != target_) continue;
                if (std::ranges::none_of(result_.edits, [&](const location_response& edit) {
                        return edit.uri == file.uri && edit.span.begin == at;
                    })) {
                    return file.place(file.lines.empty() ? std::string_view{name_}
                                                         : word_at(line_at(file.lines, at.line), at.column), at) +
                        " refers to it by another name, which rename does not rewrite";
                }
            }
        }
        return {};
    }

    // Checks that the new name is not written where the renamed declaration
    // could change what it refers to: in the declaration around a local, and
    // anywhere for another declaration.
    auto check_new_name() -> std::string {
        if (!request_.new_name || *request_.new_name == name_) return {};
        const auto new_name = *request_.new_name;
        if (auto error = new_name_error(new_name); !error.empty()) return error;
        using kind = scope_model::entry_kind;
        const auto local = entry_ != nullptr &&
            (entry_->kind == kind::parameter || entry_->kind == kind::statement_parameter ||
             entry_->kind == kind::template_parameter ||
             (scopes_->kind_of(entry_->scope) != scope_model::scope_kind::namespace_scope &&
              scopes_->kind_of(entry_->scope) != scope_model::scope_kind::type));
        const auto* around = local
            ? declaration_around(declaring_->translation->program.declarations, target_.at) : nullptr;
        if (around == declared_) around = nullptr;
        for (const auto& file : files_) {
            if (around != nullptr && &file != declaring_) continue;
            auto error = each_word(file, new_name, [&](std::string_view, source_position place) -> std::string {
                const auto use = use_of(file, place);
                if (use != word_use::code && use != word_use::cpp1) return {};
                if (around != nullptr && (place < around->span.begin || around->span.end < place)) return {};
                return file.place(new_name, place) + " is already written where the renamed " + quoted_ +
                    " could change what it refers to";
            });
            if (!error.empty()) return error;
        }
        if (ufcs_unknown_) {
            return *ufcs_unknown_ + " is a UFCS call on an object whose type's members are not known here, "
                                    "which a member of the new name would take";
        }
        if (entry_ != nullptr && entry_->kind == kind::function) {
            if (const auto others = scopes_->overloads(*entry_).size() - 1; others > 0) {
                result_.note = "Renamed only the " + quoted_ + " this name refers to; " + std::to_string(others) +
                    (others == 1 ? " other overload keeps" : " other overloads keep") + " the name";
            }
        }
        return {};
    }

    // The declaration the name at `position` of `file` declares or refers to.
    [[nodiscard]] auto declaration_of(const searched_file& file, source_position position) const
        -> std::optional<declaration_place> {
        const auto* entry = entry_at(*file.facts, position);
        // A template's name whose instantiations refer to different declarations.
        if (entry != nullptr && entry->several) return std::nullopt;
        const auto& program = file.translation->program;
        const auto found = definition(file.lines, program, file.bound, *file.facts, position, request_.header_text);
        if (found.found) {
            if (!found.path.empty()) return declaration_place{found.path, found.span.begin};
            const auto name = word_at(line_at(file.lines, position.line), position.column);
            return declaration_place{file.key(), name_place(file.lines, found.span.begin, name)};
        }
        const auto declares =
            std::ranges::any_of(file.bound, [&](const auto& value) {
                return value.first.begin == position && !value.second;
            }) ||
            (entry != nullptr && entry->declares && entry->name.begin == position) ||
            std::ranges::any_of(program.symbols, [&](const symbol& value) {
                return !value.generated && !value.included &&
                       name_place(file.lines, value.span.begin, value.name) == position;
            });
        if (declares) return declaration_place{file.key(), position};
        return std::nullopt;
    }

    const rename_request& request_;
    const std::vector<searched_file>& files_;
    rename_response result_;
    std::string name_;
    std::string quoted_;
    // Where the name's declaration is, and the file that holds it.
    declaration_place target_;
    const searched_file* declaring_ = nullptr;
    // The declaration, when the program has one of its own, and its entry.
    const ir_declaration* declared_ = nullptr;
    std::optional<scope_model> scopes_;
    const scope_model::entry* entry_ = nullptr;
    bool free_function_ = false;
    // A UFCS call of the function on an object whose type's members are not known.
    std::optional<std::string> ufcs_unknown_;
};

}

auto rename(const rename_request& request) -> rename_response { return renaming{request}.run(); }

}
