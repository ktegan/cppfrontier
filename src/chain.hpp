#pragma once

#include <algorithm>
#include <vector>

// The links of a chain being followed, as an alias to the alias it names,
// to stop where one repeats: a chain that loops, as `A: type == B;
// B: type == A;`, ends at its first repeated link.

namespace cppfrontier {

template <typename T>
class chain final {
public:
    // Adds `link`, or returns false when the chain already has it.
    [[nodiscard]] auto add(const T& link) -> bool {
        if (std::ranges::find(links_, link) != links_.end()) return false;
        links_.push_back(link);
        return true;
    }

    [[nodiscard]] auto links() const -> const std::vector<T>& { return links_; }

    // `link` added for a scope, as a recursive step: `entered` is false when
    // the chain already had it.
    class step final {
    public:
        step(chain& path, const T& link) : path_{path}, entered_{path.add(link)} {}
        step(const step&) = delete;
        auto operator=(const step&) -> step& = delete;
        ~step() {
            if (entered_) path_.links_.pop_back();
        }
        [[nodiscard]] auto entered() const -> bool { return entered_; }

    private:
        chain& path_;
        bool entered_;
    };

private:
    std::vector<T> links_;
};

}
