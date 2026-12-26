#include "unit_sources.hpp"

#include <clang/Basic/FileManager.h>

namespace cppfrontier {

using namespace clang;

auto unit_sources::file_of(FileID file) -> std::optional<std::uint32_t> {
    if (file.isInvalid()) return std::nullopt;
    if (file == sources_.getMainFileID() || file == sources_.getPreambleFileID()) return 0;
    if (lowered_.headers.empty()) return std::nullopt;
    const auto [at, added] = files_.try_emplace(file);
    if (!added) return at->second;
    const auto entry = sources_.getFileEntryRefForID(file);
    if (!entry) return std::nullopt;
    for (std::uint32_t index = 0; index < lowered_.headers.size(); ++index) {
        const auto header = sources_.getFileManager().getOptionalFileRef(lowered_.headers[index].path);
        if (header && &header->getFileEntry() == &entry->getFileEntry()) {
            at->second = index + 1;
            break;
        }
    }
    return at->second;
}

auto unit_sources::found(std::uint32_t file) const -> FileID {
    for (const auto& [id, value] : files_) {
        if (value == file) return id;
    }
    return {};
}

auto unit_sources::range_at(SourceLocation location) -> const lowered_range* {
    const auto [file, offset] = sources_.getDecomposedExpansionLoc(location);
    const auto index = file_of(file);
    if (!index) return nullptr;
    return (*index == 0 ? lowered_.main : lowered_.headers[*index - 1]).innermost(offset);
}

unit_offsets::unit_offsets(const SourceManager& sources, const lowered_unit& lowered)
    : sources_{sources}, files_{sources, lowered} {
    auto base = static_cast<std::uint32_t>(lowered.main.text.size());
    for (const auto& header : lowered.headers) {
        bases_.push_back(base);
        base += static_cast<std::uint32_t>(header.text.size());
    }
}

auto unit_offsets::base_of(FileID file) -> std::optional<std::uint32_t> {
    const auto unit_file = files_.file_of(file);
    if (!unit_file) return std::nullopt;
    return *unit_file == 0 ? 0 : bases_[*unit_file - 1];
}

auto unit_offsets::offset(SourceLocation location) -> std::optional<std::uint32_t> {
    if (location.isInvalid()) return std::nullopt;
    const auto [file, at] = sources_.getDecomposedLoc(sources_.getFileLoc(location));
    const auto base = base_of(file);
    if (!base) return std::nullopt;
    return *base + at;
}

}
