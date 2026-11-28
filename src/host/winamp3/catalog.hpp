#pragma once

#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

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
void cacheAlbumSampler(const std::filesystem::path& profile, const std::atomic_bool& stopping,
                       std::vector<SamplerTrack>& tracks);

} // namespace tangerine::winamp3
