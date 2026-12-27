#pragma once

#include <cppfrontier/lowered.hpp>

#include <clang/Basic/SourceManager.h>

#include <cstdint>
#include <map>
#include <optional>
#include <vector>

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
    // The innermost range at `location`'s expansion, or null if it is in no lowered file.
    [[nodiscard]] auto range_at(clang::SourceLocation location) -> const lowered_range*;
    // Whether `location`'s expansion is in a lowered file.
    [[nodiscard]] auto contains(clang::SourceLocation location) -> bool {
        return file_of(sources_.getFileID(sources_.getExpansionLoc(location))).has_value();
    }

private:
    const clang::SourceManager& sources_;
    const lowered_unit& lowered_;
    std::map<clang::FileID, std::optional<std::uint32_t>> files_;
};

// Offsets in the lowered files of a unit read as one text: the translated file,
// then each lowered header.
class unit_offsets final {
public:
    unit_offsets(const clang::SourceManager& sources, const lowered_unit& lowered);

    // Where the lowered file `file` begins in the whole, if it is one.
    [[nodiscard]] auto base_of(clang::FileID file) -> std::optional<std::uint32_t>;
    // The offset of `location`, if a lowered file has it.
    [[nodiscard]] auto offset(clang::SourceLocation location) -> std::optional<std::uint32_t>;

private:
    const clang::SourceManager& sources_;
    unit_sources files_;
    // Where each header begins in the whole.
    std::vector<std::uint32_t> bases_;
};

}
