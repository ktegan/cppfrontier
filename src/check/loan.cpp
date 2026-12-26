#include "loan.hpp"

#include <algorithm>
#include <cstddef>

namespace cppfrontier::safety_detail {

namespace {

// Whether a member path continues `path` without a `.`.
auto continues(std::string_view path) -> bool { return path.empty() || path.back() == '/' || path.back() == ']'; }

// The bit of `loan::handled` for `level`, and those of every level.
constexpr auto handled_at(int level) -> std::uint8_t { return static_cast<std::uint8_t>(1U << (level - 1)); }
constexpr auto handled_levels = static_cast<std::uint8_t>((1U << deepest) - 1);

}

auto add(loans& to, const loans& from) -> void {
    for (const auto& value : from) {
        const auto found = std::ranges::find(to, value);
        if (found == to.end()) to.push_back(value);
        else {
            found->kept = found->kept && value.kept;
            found->returned = found->kept && (found->returned || value.returned);
            found->stored = found->kept && (found->stored || value.stored);
        }
    }
}

auto owned(const loans& values, bool position, std::string_view index, bool handle) -> loans {
    auto result = loans{};
    for (auto value : values) {
        if (value.level < deepest) {
            ++value.level;
            value.path += '/';
            value.path += index;
            if (handle) value.handled |= handled_at(value.level);
        }
        value.position = position;
        add(result, {value});
    }
    return result;
}

auto member_of(const loans& values, const std::string& member) -> loans {
    auto result = loans{};
    for (auto value : values) {
        if (value.level < deepest) value.path += (continues(value.path) ? "" : ".") + member;
        add(result, {value});
    }
    return result;
}

auto within_loan(loan base, const loan& value) -> loan {
    if (!value.path.empty() && value.path.front() != '/' && !continues(base.path)) {
        base.path += '.';
    }
    if (base.level < deepest) base.path += value.path;
    base.handled = static_cast<std::uint8_t>((base.handled | (value.handled << base.level)) & handled_levels);
    base.level = static_cast<std::uint8_t>(base.level + value.level);
    if (base.level > deepest) {
        // Kept to the deepest level's owner.
        auto cut = std::size_t{0};
        for (auto count = 0; count < deepest; ++count) cut = base.path.find('/', cut) + 1;
        base.path.resize(cut);
        base.level = deepest;
    }
    base.position = base.position || value.position;
    base.placed = base.placed || value.placed;
    if (base.captured == loan::capture::none) base.captured = value.captured;
    if (base.view == nullptr) base.view = value.view;
    base.kept = base.kept || value.kept;
    base.returned = base.returned || value.returned;
    base.stored = base.stored || value.stored;
    base.frame = base.frame || value.frame;
    base.running = base.running || value.running;
    return base;
}

auto overlaps(std::string_view left, std::string_view right) -> bool {
    const auto index = [](std::string_view& part) {
        if (part.empty() || part.front() != '[') return std::string_view{};
        const auto found = part.substr(0, part.find(']') + 1);
        part.remove_prefix(found.size());
        return found;
    };
    const auto within = [](std::string_view inner, std::string_view outer) {
        return inner.starts_with(outer) && (inner.size() == outer.size() || inner[outer.size()] == '.');
    };
    while (true) {
        const auto left_end = left.find('/');
        const auto right_end = right.find('/');
        auto left_part = left.substr(0, left_end);
        auto right_part = right.substr(0, right_end);
        const auto left_index = index(left_part);
        const auto right_index = index(right_part);
        if (!left_index.empty() && !right_index.empty() && left_index != right_index) return false;
        if (!left_part.empty() && !right_part.empty() && !within(left_part, right_part) && !within(right_part, left_part)) {
            return false;
        }
        if (left_end == std::string_view::npos || right_end == std::string_view::npos) return true;
        left.remove_prefix(left_end + 1);
        right.remove_prefix(right_end + 1);
    }
}

}
