#include "printed_source.hpp"

#include <cppfrontier/pipeline.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <string_view>
#include <utility>
#include <vector>

namespace cppfrontier {

namespace {

// The position `offset` bytes into `text`, which is written at `from`.
auto advance(source_position from, std::string_view text, std::size_t offset) -> source_position {
    for (std::size_t index = 0; index < offset; ++index) {
        if (text[index] == '\n') from = {from.line + 1, 1};
        else ++from.column;
    }
    return from;
}

// The word that ends `text` and its offset, ignoring trailing whitespace.
auto last_word(std::string_view text) -> std::pair<std::string_view, std::size_t> {
    const auto is_word = [](char value) {
        return std::isalnum(static_cast<unsigned char>(value)) != 0 || value == '_';
    };
    auto end = text.size();
    while (end > 0 && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) --end;
    auto begin = end;
    while (begin > 0 && is_word(text[begin - 1])) --begin;
    return {text.substr(begin, end - begin), begin};
}

// Where the access and `virtual` a metafunction gave a written `member` go in
// its source, with their text.
auto changed_specifiers(const source_text& source, const ir_declaration& member)
    -> std::vector<std::pair<source_position, std::string>> {
    auto result = std::vector<std::pair<source_position, std::string>>{};
    if (member.is_generated) return result;
    const auto written = source.text_between(member.span.begin, member.span.end);
    if (member.access != access_kind::default_access && !written.starts_with("public") &&
        !written.starts_with("protected") && !written.starts_with("private")) {
        result.emplace_back(member.span.begin,
                            member.access == access_kind::public_access      ? "public "
                                : member.access == access_kind::protected_access ? "protected "
                                                                                 : "private ");
    }
    if (member.kind != declaration_kind::function || member.parameters.empty() ||
        member.parameters.front().this_specifier == virtual_specifier::none) {
        return result;
    }
    const auto before = source.text_between(member.span.begin,
                                            member.parameters.front().name_span.begin);
    auto [word, offset] = last_word(before);
    if (word == "in" || word == "inout" || word == "out" || word == "move" || word == "copy" ||
        word == "forward") {
        word = last_word(std::string_view{before}.substr(0, offset)).first;
    }
    else {
        offset = before.size();
    }
    if (word != "virtual" && word != "override" && word != "final") {
        result.emplace_back(advance(member.span.begin, before, offset), "virtual ");
    }
    return result;
}

auto changed_source(const source_text& source, const ir_declaration& declaration) -> std::string {
    auto inserted = std::vector<std::pair<source_position, std::string>>{};
    // A member a metafunction replaced is left out, up to its end.
    auto skips = std::map<std::pair<std::uint32_t, std::uint32_t>, source_position>{};
    const auto key = [](source_position position) {
        return std::pair{position.line, position.column};
    };
    const auto collect = [&](const auto& self, const ir_declaration& type) -> void {
        // A member without a place is written before the type's closing brace.
        const auto text = source.text_between(type.span.begin, type.span.end);
        const auto close = text.rfind('}');
        const auto& printed = type.printed.value_or(ir_declaration::print_data{});
        for (const auto& member : printed.generated) {
            if (member.before) inserted.emplace_back(*member.before, member.text + "\n");
            else if (close != std::string::npos) {
                inserted.emplace_back(advance(type.span.begin, text, close),
                                      "\n" + member.text + "\n");
            }
        }
        for (const auto& span : printed.replaced) {
            inserted.emplace_back(span.begin, "");
            skips[{span.begin.line, span.begin.column}] = span.end;
        }
        for (const auto& member : type.members) {
            // A generated member is written where its type is.
            if (key(member.span.begin) <= key(type.span.begin)) continue;
            for (auto& specifier : changed_specifiers(source, member)) {
                inserted.push_back(std::move(specifier));
            }
            if (member.kind == declaration_kind::type && !member.is_generated) {
                self(self, member);
            }
        }
    };
    collect(collect, declaration);
    std::stable_sort(inserted.begin(), inserted.end(), [&](const auto& left, const auto& right) {
        return key(left.first) < key(right.first);
    });
    auto result = std::string{};
    auto from = declaration.span.begin;
    for (const auto& [position, text] : inserted) {
        if (key(position) < key(from)) {
            result += text;
            continue;
        }
        result += source.text_between(from, position) + text;
        const auto skip = text.empty() ? skips.find(key(position)) : skips.end();
        from = skip != skips.end() ? skip->second : position;
    }
    return result + source.text_between(from, declaration.span.end);
}

}

auto printed_source(const source_text& source, const ir_declaration& declaration) -> std::string {
    const auto text = changed_source(source, declaration);
    const auto printed = pretty_print_declaration(text);
    return printed ? *printed + "\n" : "\n" + text + "\n";
}

}
