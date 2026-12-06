#pragma once

#include "core/model.hpp"
#include <utility>
#include <optional>

namespace tangerine {

struct SortChoice {
    const char* key;
    const wchar_t* label;
    bool numeric = false;
    bool descending = false;
    unsigned shuffleSeed = 0;
};

const std::vector<SortChoice>& sortChoices(BrowseKind kind);
std::optional<std::int64_t> catalogTimestamp(std::string value);
const SortChoice& defaultSort(BrowseKind kind, bool showingTracks = false);
SortChoice savedSort(BrowseKind kind, std::string_view setting, SortChoice fallback);
std::pair<int, std::pair<int, int>> albumPosition(const Track& track);
std::string browseField(const Track& track, std::string_view key);
std::string browseField(const LibraryItem& item, std::string_view key);
std::vector<size_t> sortIndices(const std::vector<Track>& rows, const SortChoice& choice, bool descending,
                                const std::vector<int>* selectedRows = nullptr);
std::vector<size_t> sortIndices(const std::vector<LibraryItem>& rows, const SortChoice& choice, bool descending);
std::vector<size_t> sortRows(std::vector<Track>& rows, const SortChoice& choice, bool descending);
std::vector<size_t> sortRows(std::vector<LibraryItem>& rows, const SortChoice& choice, bool descending);

} // namespace tangerine
