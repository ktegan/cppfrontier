#include "borrow_rules.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>

namespace cppfrontier {

namespace {

auto space(char value) -> bool { return std::isspace(static_cast<unsigned char>(value)) != 0; }

auto trimmed(std::string_view text) -> std::string_view {
    while (!text.empty() && space(text.front())) text.remove_prefix(1);
    while (!text.empty() && space(text.back())) text.remove_suffix(1);
    return text;
}

// The parts of `text` split at `separator`s outside brackets and quotes.
auto split(std::string_view text, bool (*separator)(char)) -> std::vector<std::string_view> {
    auto result = std::vector<std::string_view>{};
    auto depth = 0;
    auto quoted = false;
    auto begin = std::string_view::npos;
    for (auto at = std::size_t{0}; at <= text.size(); ++at) {
        if (at == text.size() || (depth == 0 && !quoted && separator(text[at]))) {
            if (begin != std::string_view::npos) result.push_back(trimmed(text.substr(begin, at - begin)));
            begin = std::string_view::npos;
            continue;
        }
        if (begin == std::string_view::npos && !space(text[at])) begin = at;
        if (text[at] == '"') quoted = !quoted;
        else if (quoted) continue;
        else if (text[at] == '(' || text[at] == '[' || text[at] == '<') ++depth;
        else if (text[at] == ')' || text[at] == ']' || text[at] == '>') --depth;
    }
    return result;
}

auto words(std::string_view text) { return split(text, space); }
auto items(std::string_view text) { return split(text, [](char value) { return value == ','; }); }

// The attributes of `text`, a sequence of attributes each possibly in `[[ ]]`.
auto attributes_of(std::string_view text) -> std::vector<std::string_view> {
    auto result = std::vector<std::string_view>{};
    for (const auto word : words(text)) {
        if (word.starts_with("[[") && word.ends_with("]]")) {
            for (const auto item : items(word.substr(2, word.size() - 4))) result.push_back(item);
        }
        else result.push_back(word);
    }
    return result;
}

auto defaults_path() -> std::filesystem::path { return CPPFRONTIER_BORROW_RULES; }

auto name_character(char value) -> bool { return std::isalnum(static_cast<unsigned char>(value)) != 0 || value == '_'; }

// In a rule's parameter type, a `_` that is not part of a name: any text.
constexpr auto any_text = '\x01';

// A parameter type as a rule writes it, as `rule_type` spells a type, with
// each `_` that is not part of a name as `any_text`.
auto pattern_of(std::string_view written) -> std::string {
    auto result = std::string{};
    for (auto at = std::size_t{0}; at < written.size(); ++at) {
        if (space(written[at])) continue;
        const auto alone = written[at] == '_' && (at == 0 || !name_character(written[at - 1])) &&
            (at + 1 == written.size() || !name_character(written[at + 1]));
        result += alone ? any_text : written[at];
    }
    return result;
}

// Whether the parameter type `type`, as `rule_type` spells it, matches `pattern`.
auto matches(std::string_view pattern, std::string_view type) -> bool {
    for (auto at = std::size_t{0}; at < pattern.size(); ++at) {
        if (pattern[at] == any_text) {
            for (auto from = std::size_t{0}; from <= type.size(); ++from) {
                if (matches(pattern.substr(at + 1), type.substr(from))) return true;
            }
            return false;
        }
        if (type.empty() || type.front() != pattern[at]) return false;
        type.remove_prefix(1);
    }
    return type.empty();
}

}

auto add_borrow_marking(std::string_view attribute, borrow_marks& marks) -> std::optional<std::string> {
    attribute = trimmed(attribute);
    const auto open = attribute.find('(');
    if (open != std::string_view::npos && !attribute.ends_with(')')) {
        return "unbalanced '" + std::string{attribute} + "'";
    }
    const auto name = trimmed(attribute.substr(0, open));
    auto argument = open == std::string_view::npos ? std::string_view{}
                                                   : trimmed(attribute.substr(open + 1, attribute.size() - open - 2));
    if (argument.size() >= 2 && argument.front() == '"' && argument.back() == '"') {
        argument = argument.substr(1, argument.size() - 2);
    }
    // `gsl::Owner(T)` and `gsl::Pointer(T)` name the element type, which a borrow does not need.
    if (name == borrow_attributes::owner) marks.kind = borrow_kind::owner;
    else if (name == borrow_attributes::pointer) marks.kind = borrow_kind::pointer;
    else if (name == borrow_attributes::value || name == borrow_attributes::lifetime_const ||
             name == borrow_attributes::invalidates || name == borrow_attributes::aliasing_index ||
             name == borrow_attributes::lifetime_bound || name == borrow_attributes::takes_ownership ||
             name == borrow_attributes::erases || name == borrow_attributes::runs ||
             name == borrow_attributes::finishes ||
             name == borrow_attributes::reinitializes_object || name == borrow_attributes::reinitializes) {
        if (open != std::string_view::npos) return "'" + std::string{name} + "' takes no argument";
        if (name == borrow_attributes::value) marks.kind = borrow_kind::value;
        else if (name == borrow_attributes::erases) marks.erases = true;
        else if (name == borrow_attributes::runs) marks.erases = marks.runs = true;
        else if (name == borrow_attributes::finishes) marks.finishes = true;
        else if (name == borrow_attributes::aliasing_index) marks.aliasing_index = true;
        else if (name == borrow_attributes::takes_ownership) marks.takes_ownership = true;
        else if (name == borrow_attributes::reinitializes_object) marks.reinitializes_this = true;
        else if (name == borrow_attributes::reinitializes) marks.reinitializes = true;
        else if (name == borrow_attributes::lifetime_const) marks.effect = borrow_effect::lifetime_const;
        else if (name == borrow_attributes::invalidates) marks.effect = borrow_effect::invalidates;
        else marks.this_bound = true;
    }
    else if (name == borrow_attributes::captured_by) {
        if (argument != "this") return "'clang::lifetime_capture_by' takes only this in a rule";
        marks.captures = true;
    }
    else if (name == borrow_attributes::lifetime_const_for) {
        if (argument == "addresses") marks.effect = borrow_effect::keeps_addresses;
        else if (argument == "handles") marks.effect = borrow_effect::keeps_handles;
        else return "'cpp2::lifetime_const' takes \"addresses\" or \"handles\"";
    }
    else if (name == borrow_attributes::stores) {
        if (argument == "none") marks.stores_nothing = true;
        else if (argument == "global") marks.stores_global = true;
        else return "'cpp2::stores' takes \"none\" or \"global\"";
    }
    else if (name == borrow_attributes::result) {
        if (argument == "positions") marks.result = borrow_result::positions;
        else if (argument == "addresses") marks.result = borrow_result::addresses;
        else if (argument == "none") marks.result = borrow_result::nothing;
        else return "'cpp2::result' takes \"positions\", \"addresses\" or \"none\"";
    }
    else return "unknown attribute '" + std::string{attribute} + "'";
    return std::nullopt;
}

auto rule_name(std::string_view qualified) -> std::string {
    auto result = std::string{};
    auto depth = 0;
    for (const auto value : qualified) {
        if (value == '<') ++depth;
        else if (value == '>') --depth;
        else if (depth == 0) result += value;
    }
    // `operator<` and `operator<=>` keep their own angle brackets.
    if (depth != 0) result = std::string{qualified};
    for (const auto inline_space : {"__cxx11::", "__1::", "__debug::", "_V2::"}) {
        for (auto at = result.find(inline_space); at != std::string::npos; at = result.find(inline_space)) {
            result.erase(at, std::string_view{inline_space}.size());
        }
    }
    return result;
}

auto rule_type(std::string_view spelled) -> std::string {
    auto result = std::string{};
    for (const auto value : spelled) {
        if (!space(value)) result += value;
    }
    return result;
}

auto borrow_rules::add(borrow_rule rule) -> void {
    const auto found = std::ranges::find_if(rules_, [&](const borrow_rule& other) {
        return other.name == rule.name && other.parameters == rule.parameters;
    });
    if (found != rules_.end()) *found = std::move(rule);
    else rules_.push_back(std::move(rule));
}

auto borrow_rules::find(std::string_view name, const std::vector<std::string>& parameters) const
    -> const borrow_rule* {
    const borrow_rule* any = nullptr;
    for (const auto& rule : rules_) {
        if (rule.name != name) continue;
        if (!rule.parameters) {
            any = &rule;
            continue;
        }
        if (rule.parameters->size() != parameters.size()) continue;
        auto all = true;
        for (auto index = std::size_t{0}; index < parameters.size() && all; ++index) {
            const auto& written = (*rule.parameters)[index];
            all = matches(written, rule_type(parameters[index]));
        }
        if (all) return &rule;
    }
    return any;
}

auto parse_borrow_rules(std::string_view text, std::string_view file, borrow_rules& rules)
    -> std::optional<std::string> {
    auto number = 0;
    while (!text.empty()) {
        const auto end = text.find('\n');
        auto line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        ++number;
        if (const auto comment = line.find('#'); comment != std::string_view::npos) line = line.substr(0, comment);
        line = trimmed(line);
        if (line.empty()) continue;
        const auto error = [&](std::string_view message) {
            return std::string{file} + ":" + std::to_string(number) + ": " + std::string{message};
        };
        // The declaration ends at its parameter list or the first space;
        // `operator()` keeps its parentheses.
        auto at = std::size_t{0};
        while (at < line.size() && !space(line[at]) &&
               (line[at] != '(' || (line.substr(0, at).ends_with("operator") && line.substr(at).starts_with("()")))) {
            at += line[at] == '(' ? 2 : 1;
        }
        auto rule = borrow_rule{rule_name(line.substr(0, at)), std::nullopt, {}};
        if (at < line.size() && line[at] == '(') {
            auto depth = 0;
            auto close = at;
            for (; close < line.size(); ++close) {
                if (line[close] == '(') ++depth;
                else if (line[close] == ')' && --depth == 0) break;
            }
            if (close == line.size()) return error("unbalanced parameter list");
            rule.parameters.emplace();
            for (auto parameter : items(line.substr(at + 1, close - at - 1))) {
                // `[[clang::lifetimebound]] T`, `[[cpp2::takes_ownership]] T`,
                // `[[cpp2::reinitializes]] T`, `[[clang::lifetime_capture_by(this)]] T`.
                if (parameter.starts_with("[[")) {
                    const auto attributes_end = parameter.find("]]");
                    if (attributes_end == std::string_view::npos) return error("unbalanced '[['");
                    for (const auto attribute : items(parameter.substr(2, attributes_end - 2))) {
                        const auto index = rule.parameters->size();
                        if (attribute == borrow_attributes::lifetime_bound) rule.marks.bound.push_back(index);
                        else if (attribute == borrow_attributes::takes_ownership) rule.marks.owning.push_back(index);
                        else if (attribute == borrow_attributes::reinitializes) rule.marks.reinitialized.push_back(index);
                        else if (rule_type(attribute) == "clang::lifetime_capture_by(this)") {
                            rule.marks.captured.push_back(index);
                        }
                        else {
                            return error("a parameter takes only 'clang::lifetimebound', "
                                         "'clang::lifetime_capture_by(this)', 'cpp2::takes_ownership' or "
                                         "'cpp2::reinitializes'");
                        }
                    }
                    parameter = trimmed(parameter.substr(attributes_end + 2));
                }
                rule.parameters->push_back(pattern_of(parameter));
            }
            at = close + 1;
        }
        const auto attributes = attributes_of(line.substr(at));
        if (attributes.empty() && rule.marks.bound.empty() && rule.marks.owning.empty() &&
            rule.marks.captured.empty() && rule.marks.reinitialized.empty()) {
            return error("a rule needs an attribute");
        }
        for (const auto attribute : attributes) {
            if (auto failed = add_borrow_marking(attribute, rule.marks)) return error(*failed);
        }
        if (rule.marks.takes_ownership) return error("'cpp2::takes_ownership' marks a parameter");
        if (rule.marks.reinitializes) return error("'cpp2::reinitializes' marks a parameter");
        rules.add(std::move(rule));
    }
    return std::nullopt;
}

auto load_borrow_rules(bool defaults, const std::vector<std::string>& files) -> loaded_borrow_rules {
    auto paths = std::vector<std::filesystem::path>{};
    if (defaults) paths.push_back(defaults_path());
    for (const auto& file : files) paths.emplace_back(file);
    auto key = std::string{};
    for (const auto& path : paths) {
        auto failed = std::error_code{};
        const auto time = std::filesystem::last_write_time(path, failed);
        key += path.string() + '\n' + std::to_string(failed ? 0 : time.time_since_epoch().count()) + '\n';
    }
    static auto mutex = std::mutex{};
    static auto loaded = std::map<std::string, loaded_borrow_rules>{};
    const auto lock = std::scoped_lock{mutex};
    if (const auto found = loaded.find(key); found != loaded.end()) return found->second;
    auto rules = std::make_shared<borrow_rules>();
    auto result = loaded_borrow_rules{};
    for (const auto& path : paths) {
        auto input = std::ifstream{path, std::ios::binary};
        if (!input) {
            result.error = path.string() + ": cannot read the borrow rules";
            break;
        }
        auto text = std::ostringstream{};
        text << input.rdbuf();
        if (auto failed = parse_borrow_rules(text.str(), path.string(), *rules)) {
            result.error = std::move(*failed);
            break;
        }
    }
    if (result.error.empty()) result.rules = std::move(rules);
    return loaded.emplace(std::move(key), std::move(result)).first->second;
}

}
