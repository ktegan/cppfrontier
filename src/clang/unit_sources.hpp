#pragma once

#include <cppfrontier/lowered.hpp>

#include <clang/Basic/SourceManager.h>

#include <cstdint>
#include <map>
#include <optional>

namespace cppfrontier {

// Which lowered file of a unit each file of its parse is.
class unit_sources final {
public:
    unit_sources(const clang::SourceManager& sources, const lowered_unit& lowered)
        : sources_{sources}, lowered_{lowered} {}

    // 0 for the translated file, or a preamble's part of it, which is a file
    // of its own, and n for lowered header n - 1.
    [[nodiscard]] auto file_of(clang::FileID file) -> std::optional<std::uint32_t>;
    // The file of the parse that `file_of` found to be `file`, or an invalid one.
    [[nodiscard]] auto found(std::uint32_t file) const -> clang::FileID;
    // Whether `location`'s expansion is in a lowered file.
    [[nodiscard]] auto contains(clang::SourceLocation location) -> bool {
        return file_of(sources_.getFileID(sources_.getExpansionLoc(location))).has_value();
    }

private:
    const clang::SourceManager& sources_;
    const lowered_unit& lowered_;
    std::map<clang::FileID, std::optional<std::uint32_t>> files_;
};

}
