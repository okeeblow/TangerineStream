#pragma once

#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace tangerine {

using Id = std::int64_t;
constexpr std::int64_t MiB = 1024 * 1024;
constexpr int pageSize = 100;
constexpr auto metadataRecheckInterval = std::chrono::milliseconds(std::chrono::hours(24)) * 333 / 100; // 3.33 days
constexpr auto metadataRetryInterval = std::chrono::milliseconds(std::chrono::hours(6));

inline bool metadataCheckDue(std::int64_t nextCheckMs, std::int64_t now) {
    return nextCheckMs <= now || nextCheckMs > now + metadataRecheckInterval.count();
}

using InputExtensions = std::set<std::string, std::less<>>;
bool acceptsExtension(const InputExtensions& inputs, std::string suffix);

struct StreamQuality {
    std::string format = "auto";
    int kbps = 0;
};

using MusicLibraries = std::map<std::string, std::string>; // Remote ID to display name within an account.

struct Server {
    Id id = 0;
    std::string name;
    std::string url;
    std::string user;
    std::string password;
    bool cacheFavorites = false;
    StreamQuality unmetered{};
    StreamQuality metered{"mp3", 192};
    bool upgradeFavorites = false;
    std::string softwareType;
    std::int64_t connectionRevision = 0;
    std::int64_t nextSoftwareCheckMs = 0;
    std::int64_t nextEventCheckMs = 0;

    MusicLibraries libraries{};

    bool isNavidrome() const { return _stricmp(softwareType.c_str(), "navidrome") == 0; }

    void fillMissingName() {
        if (name.find_first_not_of(" \t\r\n") == std::string::npos) name = user + " @ " + url;
    }
};

using SortTags = std::map<std::string, std::string, std::less<>>;
std::string encodeSortTags(const SortTags& tags);
SortTags decodeSortTags(const std::string& text);

using TagValues = std::map<std::string, std::vector<std::string>, std::less<>>;
struct CustomTagFields {
    std::set<std::string> tracks, albums;
};

inline bool customTagField(std::string_view key) {
    return key.size() > 4 && key.substr(0, 4) == "tag:";
}

struct MediaMetadata {
    SortTags tags;
    std::optional<double> ratingFraction;
    TagValues customTags{};
    bool missing = false;
};

std::string encodeMediaMetadata(const MediaMetadata& metadata);
MediaMetadata decodeMediaMetadata(const std::string& text);
std::string decimalText(double value);

struct Track {
    Id key = 0;
    Id server = 0;
    std::string id;
    std::string title;
    std::string artist;
    std::string album;
    std::string suffix;
    std::string mime;
    int duration = 0;
    bool pinned = false;
    bool favorite = false;
    std::int64_t bytes = 0;
    std::string coverId, albumId, artistId, albumArtistId, albumArtist, genre;
    int discNumber = 0, trackNumber = 0, year = 0;
    MediaMetadata metadata{};
    // Empty for an original file. Source tags always describe the server's library.
    std::string cachedFormat{};
    bool discInTrackNumber = false;
    int playingDisc() const { return discInTrackNumber ? trackNumber / 100 : discNumber; }
    int playingTrack() const { return discInTrackNumber ? trackNumber % 100 : trackNumber; }
};

// These values are also stored in the catalog database.
enum class BrowseKind {
    albums, genres, albumArtists, artists, folders, playlists, favorites, tracks, offline,
    genreAlbums, artistAlbums, folderIndex, directory, albumTracks, playlistTracks, song, radio
};

struct BrowseLocation {
    BrowseKind kind;
    std::string id;
    std::string title;
    Id server = 0;
    std::string library{};
};

inline std::string albumLocationId(const std::string& id, const std::string& title, const std::string& credit) {
    return id.empty() ? '\x1f' + title + '\x1f' + credit : id;
}

inline BrowseLocation trackAlbum(const Track& song) {
    return {BrowseKind::albumTracks, albumLocationId(song.albumId, song.album,
        song.albumArtist.empty() ? song.artist : song.albumArtist), song.album, song.server};
}

inline bool localLocation(const BrowseLocation& location) {
    return !location.id.empty() && location.id.front() == '\x1f';
}

struct LibraryItem {
    BrowseLocation target;
    std::string subtitle;
    std::string coverId;
    int songCount = -1;
    std::int64_t duration = 0;
    MediaMetadata metadata{};
};

struct BrowsePage {
    std::vector<LibraryItem> items;
    std::vector<Track> tracks;
    std::vector<Track> relatedTracks;
    bool more = false;
};

struct Lyrics {
    std::string plain;
    // Original OpenSubsonic lyrics response, including offsets and any line or cue timing.
    std::string structured;
};

inline bool trackView(BrowseKind kind) {
    return kind == BrowseKind::tracks || kind == BrowseKind::offline ||
        kind == BrowseKind::albumTracks || kind == BrowseKind::playlistTracks ||
        kind == BrowseKind::song;
}

struct PendingListen {
    Id queueKey;
    std::string remoteTrackId;
    std::int64_t listenedAtMs;
};

class Error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class ConnectionError : public Error {
public:
    using Error::Error;
};

class CatalogMismatch : public Error {
public:
    using Error::Error;
};

std::wstring wide(std::string_view value);
struct SearchScope {
    Id server;
    std::string library, label;

    std::wstring menuLabel() const {
        return library.empty() ? wide(label) : L"    \u2022  " + wide(label);
    }
};

inline std::vector<SearchScope> searchScopes(const std::vector<Server>& servers, bool includeLibraries = true) {
    std::vector<SearchScope> scopes;
    for (const auto& server : servers) {
        scopes.push_back({server.id, {}, server.name});
        if (includeLibraries && server.libraries.size() > 1)
            for (const auto& [id, name] : server.libraries) scopes.push_back({server.id, id, name});
    }
    return scopes;
}
std::string utf8(std::wstring_view value);
bool matches(std::wstring_view text, std::wstring_view query);
bool matches(const std::string& value, const std::wstring& query);
std::string playlistTitle(const Track& track);
inline const wchar_t* artworkExtension(std::string_view data) {
    if (data.substr(0, 3) == "\xff\xd8\xff") return L"jpg";
    if (data.substr(0, 8) == "\x89PNG\r\n\x1a\n") return L"png";
    if (data.substr(0, 6) == "GIF87a" || data.substr(0, 6) == "GIF89a") return L"gif";
    if (data.substr(0, 2) == "BM") return L"bmp";
    if (data.size() >= 12 && data.substr(0, 4) == "RIFF" && data.substr(8, 4) == "WEBP") return L"webp";
    return nullptr;
}
std::string randomHex();
std::int64_t nowMs();

} // namespace tangerine
