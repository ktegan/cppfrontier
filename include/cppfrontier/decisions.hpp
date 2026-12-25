#pragma once

#include <cppfrontier/lowered.hpp>

#include <cstdint>
#include <set>

namespace cppfrontier {

// Lowering choices that depend on what a callee is, which only a compile of
// the lowered program can tell (decisions 43, 46 and 48). The first round lowers
// with none: every definite last use is moved, and a function expression
// whose body only may change a capture is not `mutable`. Each later round
// lowers with the choices the rounds before it found; the last round the
// bound allows lowers `at_bound`.
class decisions final {
public:
    // Whether the definite last use `last_use` is passed without a move.
    [[nodiscard]] auto keep_unmoved(const cpp2_ref& last_use) const -> bool {
        return at_bound_ || unmoved_.contains(last_use);
    }
    auto unmove(const cpp2_ref& last_use) -> void { unmoved_.insert(last_use); }
    // Moves `last_use` again, once, to see whether another last use of its call is why it failed.
    auto retry(const cpp2_ref& last_use) -> void {
        unmoved_.erase(last_use);
        retried_.insert(last_use);
    }
    [[nodiscard]] auto retried(const cpp2_ref& last_use) const -> bool { return retried_.contains(last_use); }
    // Whether the function expression `lambda`, as its declaration's node, is `mutable`.
    [[nodiscard]] auto keep_mutable(const cpp2_ref& lambda) const -> bool {
        return mutable_.contains(lambda);
    }
    auto make_mutable(const cpp2_ref& lambda) -> void { mutable_.insert(lambda); }
    // At the decision round's bound, every definite last use is unmoved and
    // every function expression whose body may change a capture is `mutable`.
    [[nodiscard]] auto at_bound() const -> bool { return at_bound_; }
    auto reach_bound() -> void { at_bound_ = true; }
    [[nodiscard]] auto empty() const -> bool {
        return unmoved_.empty() && mutable_.empty() && !at_bound_;
    }
    [[nodiscard]] auto unmoved() const -> const std::set<cpp2_ref>& { return unmoved_; }
    [[nodiscard]] auto mutable_lambdas() const -> const std::set<cpp2_ref>& { return mutable_; }
    // The decisions about file `file` of a unit, numbered as file 0, as that
    // file's own translation numbers its nodes.
    [[nodiscard]] auto of_file(std::uint32_t file) const -> decisions {
        auto result = decisions{};
        result.at_bound_ = at_bound_;
        for (auto use : unmoved_) {
            if (use.file != file) continue;
            use.file = 0;
            result.unmove(use);
        }
        for (auto use : retried_) {
            if (use.file != file) continue;
            use.file = 0;
            result.retried_.insert(use);
        }
        for (auto lambda : mutable_) {
            if (lambda.file != file) continue;
            lambda.file = 0;
            result.make_mutable(lambda);
        }
        return result;
    }
    // Adds the decisions of file `file`'s own translation, which `of_file` gives.
    auto add_file(std::uint32_t file, const decisions& own) -> void {
        for (auto use : own.unmoved_) {
            use.file = file;
            unmove(use);
        }
        for (auto use : own.retried_) {
            use.file = file;
            retried_.insert(use);
        }
        for (auto lambda : own.mutable_) {
            lambda.file = file;
            make_mutable(lambda);
        }
    }
    auto operator==(const decisions&) const -> bool = default;

private:
    std::set<cpp2_ref> unmoved_;
    std::set<cpp2_ref> retried_;
    std::set<cpp2_ref> mutable_;
    bool at_bound_ = false;
};

}
