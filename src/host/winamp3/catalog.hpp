#pragma once
#include "core/model.hpp"

#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

namespace tangerine { class Store; }

namespace tangerine::winamp3 {

struct SamplerTrack {
    std::string playstring;
    std::string title;
    std::string artist;
    std::string album;
    int trackNumber;
    int durationMs;
};

// Append only completed downloads. The host can publish these if a later track fails.
void cacheAlbumSampler(Store& store, Id server, const std::filesystem::path& musicDirectory,
                       std::vector<std::string> albums, const std::atomic_bool& stopping,
                       std::vector<SamplerTrack>& tracks);

} // namespace tangerine::winamp3
