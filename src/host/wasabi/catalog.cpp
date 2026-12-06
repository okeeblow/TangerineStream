#include "catalog.hpp"
#include "catalog/browse.hpp"
#include "network/server.hpp"
#include "storage/store.hpp"

#include <algorithm>
#include <cwchar>
#include <fstream>
#include <limits>

namespace tangerine::wasabi {
namespace {
namespace fs = std::filesystem;
constexpr size_t tracksPerAlbum = 4;

std::wstring filenamePart(const std::string& text) {
    auto part = wide(text);
    for (auto& c : part) {
        if (c < 32 || std::wcschr(L"<>:\"/\\|?*", c)) c = L'_';
    }
    if (part.size() > 60) {
        part.resize(60);
        if (part.back() >= 0xd800 && part.back() <= 0xdbff) part.pop_back();
    }
    const auto end = part.find_last_not_of(L". ");
    return end == std::wstring::npos ? L"Untitled" : part.substr(0, end + 1);
}

bool cached(const fs::path& file) {
    return fs::is_regular_file(file) && fs::file_size(file) > 0;
}

void cacheMp3(HttpClient& http, ServerApi& api, const Track& track, const fs::path& file,
              const std::atomic_bool& stopping) {
    if (cached(file)) return;
    const auto stream = api.stream(track, {"mp3", 192}, {"mp3"});
    Response audio(http, stream.url, L"GET", L"");
    const auto type = audio.header(WINHTTP_QUERY_CONTENT_TYPE);
    if (audio.status != 200 || !_strnicmp(type.c_str(), "text/", 5) ||
        !_strnicmp(type.c_str(), "application/json", 16) || !_strnicmp(type.c_str(), "application/xml", 15))
        throw Error("The server did not return audio.");

    fs::create_directories(file.parent_path());
    // Reserve a short sibling so a playable path still fits while downloading.
    wchar_t temporaryName[MAX_PATH];
    if (!GetTempFileNameW(file.parent_path().c_str(), L"tgs", 0, temporaryName))
        throw Error("Could not create a temporary file in the album folder.");
    const fs::path partial(temporaryName);
    try {
        std::ofstream output(partial, std::ios::binary);
        output.exceptions(std::ios::badbit | std::ios::failbit);
        char buffer[65536];
        std::uint64_t bytes = 0;
        while (!stopping) {
            const auto count = audio.read(buffer, sizeof(buffer));
            if (!count) break;
            output.write(buffer, count);
            bytes += count;
        }
        output.close();
        const auto length = audio.header(WINHTTP_QUERY_CONTENT_LENGTH);
        if (stopping || bytes == 0 || (!length.empty() && std::stoull(length) != bytes))
            throw Error("The MP3 download ended early.");
        fs::rename(partial, file);
    } catch (...) {
        std::error_code ignored;
        fs::remove(partial, ignored);
        if (!cached(file)) throw;
    }
}
} // namespace

void cacheAlbumSampler(Store& store, Id server, const std::filesystem::path& musicDirectory,
                       std::vector<std::string> albums, const std::atomic_bool& stopping,
                       std::vector<SamplerTrack>& tracks) {
    HttpClient http([&](const Server& account, const std::string& type) {
        store.rememberServerSoftware(account, type);
    });
    auto profile = store.server(server);
    auto api = http.connect(profile);
    auto metadata = [&](const BrowseLocation& location) {
        if (store.hasBrowseList(server, location) || !store.networkAvailable(server))
            return store.cachedPage(server, location, {}, 0);
        const auto current = store.server(server);
        if (current.connectionRevision != profile.connectionRevision) {
            profile = current;
            api = http.connect(profile);
        }
        return fetchCatalogPage(store, *api, server, location);
    };
    if (albums.empty()) {
        const auto page = metadata({BrowseKind::albums, {}, {}});
        for (const auto& item : page.items) {
            if (!item.target.id.empty()) albums.push_back(item.target.id);
            if (albums.size() == 3) break;
        }
    }
    for (const auto& albumId : albums) {
        if (stopping) break;
        const auto album = metadata({BrowseKind::albumTracks, albumId, {}});
        const auto count = std::min(tracksPerAlbum, album.tracks.size());
        for (size_t i = 0; i < count && !stopping; ++i) {
            const auto& track = album.tracks[i];
            const auto& artist = track.albumArtist.empty() ? track.artist : track.albumArtist;
            const auto folder = filenamePart(artist) + L" - " + filenamePart(track.album);
            const auto filename = std::to_wstring(track.playingTrack()) + L" - " + filenamePart(track.title) +
                                  L" [" + wide(md5(track.id).substr(0, 8)) + L"].mp3";
            const auto file = musicDirectory / folder / filename;
            cacheMp3(http, *api, track, file, stopping);
            const auto durationMs = std::clamp<std::int64_t>(std::int64_t(track.duration) * 1000, 0,
                                                            std::numeric_limits<int>::max());
            // Both players restore local playlist entries with the file: prefix.
            tracks.push_back({"file:" + utf8(file.wstring()), track.title, track.artist, track.album,
                              track.playingTrack(), static_cast<int>(durationMs)});
        }
    }
}
} // namespace tangerine::wasabi
