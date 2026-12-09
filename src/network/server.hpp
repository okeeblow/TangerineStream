#pragma once

#include "core/model.hpp"
#include "network/player_settings.hpp"
#include "network/managed_users.hpp"
#include <windows.h>
#include <winhttp.h>
#include <atomic>
#include <functional>
#include <memory>
#include <list>
#include <mutex>
#include <utility>

namespace tangerine {

using Parameters = std::vector<std::pair<std::string, std::string>>;

std::string md5(const std::string& value);
std::string queryString(const Parameters& parameters);
std::string jsonString(std::string_view value);
std::string navidromeLoginBody(std::string_view user, std::string_view password);

bool acceptsCodec(const InputExtensions& inputs, std::string_view codec);

constexpr unsigned originalSource = 1;
struct AudioStream {
    std::string url;
    unsigned choice; // One bit per candidate, for bounded decoder retries.
    std::string format; // Empty for the original; otherwise the output container's file extension.
};

struct CloseInternetHandle {
    void operator()(HINTERNET handle) const { WinHttpCloseHandle(handle); }
};
using InternetHandle = std::unique_ptr<void, CloseInternetHandle>;

class ServerApi;

struct SmartPlaylist {
    std::string name, rules, comment;
    bool publicPlaylist = false;
    bool autoImported = false;
};
struct ServerPlaylist {
    std::string id, name, owner;
};
struct PlaylistEntry {
    int position;
    std::string song, title, artist;
};
struct OrdinaryPlaylist {
    std::string id, name, revision;
    std::vector<PlaylistEntry> entries;
    std::string uploadedImage{};
};
enum class PlaylistEdit { create, rename, erase, remove, move };
struct PlaylistChange {
    PlaylistEdit action;
    std::string id, revision, name;
    int position = 0, destination = 0;
    std::string song{}, neighbor{};
};
SmartPlaylist parseSmartPlaylistFile(std::string contents, const std::string& filenameStem);

struct LibraryStatus {
    bool scanning = false;
    std::string scan;
};
enum class ScanCommand { status, quick, full };
struct ManagedShare {
    std::string id, description, contents, owner, expiresAt, url, updatedAt;
    bool downloadable = false;
    bool downloadsEnabled = false;
};
struct ScanProgress {
    bool running, canStart;
    int files, folders;
    std::string lastScan, error, scanType;
};
struct SavedPlayQueue {
    std::vector<Track> tracks;
    int currentIndex = -1, positionMs = 0;
};
struct JukeboxQueue {
    std::vector<Track> entries;
    int currentIndex = -1;
    bool playing = false;
    int volumePercent = 0;
    int positionSeconds = 0;
};
struct AlbumIndexPage {
    std::vector<std::pair<std::string, std::string>> albums; // ID and scanner import timestamp, newest first.
    int total = -1;
};
using ResourceChanges = std::map<std::string, std::set<std::string>>;
using EventReceiver = std::function<void(const ResourceChanges&)>;

class HttpClient {
public:
    using SoftwareObserver = std::function<void(const Server&, const std::string&)>;
    explicit HttpClient(SoftwareObserver observer = {}) : softwareObserver_(std::move(observer)) {}
    std::unique_ptr<ServerApi> connect(const Server& server);
private:
    SoftwareObserver softwareObserver_;
    friend class Response;
    std::shared_ptr<void> connection(const std::wstring& host, INTERNET_PORT port, bool secure);
    struct Origin {
        std::wstring host;
        INTERNET_PORT port;
        bool secure;
        std::shared_ptr<void> handle;
    };
    std::mutex mutex_;
    InternetHandle session_;
    std::list<Origin> origins_;
};

// The client outlives its requests. Each response keeps its origin handle alive during eviction.
class Response {
public:
    Response(HttpClient& http, const std::string& url, const wchar_t* method, const std::wstring& headers,
             const std::string& body = {});
    ~Response();
    Response(const Response&) = delete;
    Response& operator=(const Response&) = delete;

    std::string header(DWORD id) const;
    std::string header(const wchar_t* name) const;
    std::optional<bool> allowsMethod(std::string_view method) const;
    DWORD read(void* buffer, DWORD size);
    std::string text(std::size_t limit = 32 * MiB);
    DWORD status = 0;

private:
    std::shared_ptr<void> connection_;
    InternetHandle request_;
};

struct RadioStation {
    std::string name, streamUrl;
    std::wstring host;
};

class ServerApi {
public:
    virtual ~ServerApi() = default;
    virtual PlayerDirectory playerDirectory(PlayerAdminPage) { throw Error("Player management requires Navidrome."); }
    virtual void savePlayer(const RegisteredPlayer&, const RegisteredPlayer&) { throw Error("Player management requires Navidrome."); }
    virtual void removePlayer(const RegisteredPlayer&) { throw Error("Player management requires Navidrome."); }
    virtual std::string saveTranscoding(const TranscodingProfile&, const TranscodingProfile&) { throw Error("Transcoding profiles require Navidrome."); }
    virtual void removeTranscoding(const TranscodingProfile&) { throw Error("Transcoding profiles require Navidrome."); }
    virtual UserDirectory userDirectory() { throw Error("User management requires Navidrome."); }
    virtual std::string saveUser(const ManagedUser&, const std::string&) { throw Error("User management requires Navidrome."); }
    virtual void removeUser(const ManagedUser&) { throw Error("User management requires Navidrome."); }
    virtual void setUserLibraries(const ManagedUser&, const std::set<int>&) { throw Error("Library access requires Navidrome."); }
    virtual MusicLibraries musicLibraries() = 0;
    virtual std::vector<std::string> libraryAlbumIds(const std::string& library, int offset) = 0;
    virtual void ping() = 0;
    virtual std::vector<RadioStation> radioStations() = 0;
    virtual SavedPlayQueue savedQueue() = 0;
    virtual void saveQueue(const std::vector<std::string>& ids, int currentIndex, int positionMs) = 0;
    virtual bool hasJukeboxRole() = 0;
    virtual bool hasShareRole() = 0;
    virtual ScanProgress scanProgress(ScanCommand command) = 0;
    virtual std::vector<ManagedShare> managedShares() { throw Error("Share Management requires Navidrome."); }
    virtual void saveShare(const ManagedShare&) { throw Error("Share Management requires Navidrome."); }
    virtual void revokeShare(const ManagedShare&) { throw Error("Share Management requires Navidrome."); }
    virtual std::string createSharingLink(const std::string& id) = 0;
    virtual JukeboxQueue jukeboxQueue() = 0;
    virtual void addToJukebox(const std::vector<std::string>& ids) = 0;
    virtual void playJukebox(bool play) = 0;
    virtual void skipJukebox(int index) = 0;
    virtual void removeFromJukebox(int index) = 0;
    virtual void setJukeboxVolume(int percent) = 0;
    virtual std::string querySoftwareType() = 0;
    virtual LibraryStatus libraryStatus(const std::string& previousScan) = 0;
    virtual std::optional<AlbumIndexPage> albumIndex(int) { return {}; }
    virtual BrowsePage changedObject(BrowseKind collection, const std::string& id) = 0;
    virtual BrowsePage albumSongs(const std::string& id, int offset) {
        return browse({BrowseKind::albumTracks, id, {}}, {}, offset);
    }
    virtual bool listenForChanges(HANDLE, const EventReceiver&) { return false; }
    virtual BrowsePage browse(const BrowseLocation& location, const std::string& query, int offset) = 0;
    virtual void setPlaylistPublic(const std::string& id, bool visible) = 0;
    virtual std::vector<ServerPlaylist> editablePlaylists() { throw Error("Server playlist editing requires Navidrome."); }
    virtual OrdinaryPlaylist ordinaryPlaylist(const std::string&) { throw Error("Playlist editing requires Navidrome."); }
    virtual std::string importPlaylist(std::string, const std::string&) { throw Error("Playlist import requires Navidrome."); }
    virtual void setPlaylistImage(const std::string&, const std::string&, const std::optional<std::string>&) {
        throw Error("Playlist artwork requires Navidrome.");
    }
    virtual std::string editOrdinaryPlaylist(const PlaylistChange&) { throw Error("Playlist editing requires Navidrome."); }
    virtual std::vector<ServerPlaylist> playlistsContaining(const std::string&) { throw Error("Playlist lookup requires Navidrome."); }
    virtual size_t appendPlaylistTracks(const std::string&, const std::vector<std::string>&) {
        throw Error("Server playlist editing requires Navidrome.");
    }
    virtual std::vector<Track> missingTracks() { throw Error("Missing Tracks requires Navidrome."); }
    virtual void clearMissingTracks(const std::vector<std::string>&) { throw Error("Missing Tracks requires Navidrome."); }
    virtual SmartPlaylist smartPlaylist(const std::string&) {
        throw Error("The smart playlist editor requires Navidrome.");
    }
    virtual std::string saveSmartPlaylist(const std::string&, const SmartPlaylist&) {
        throw Error("The smart playlist editor requires Navidrome.");
    }
    virtual std::string cover(const LibraryItem& item, int size) = 0;
    virtual Lyrics lyrics(const Track& track) = 0;
    virtual AudioStream stream(const Track& track, const StreamQuality& quality,
                               const InputExtensions& inputs, unsigned excluded = 0) = 0;
    virtual void submitListens(const std::vector<PendingListen>& listens) = 0;
};

std::string normalizeUrl(std::string url);
bool sameServerEndpoint(const std::string& savedUrl, const std::string& editedUrl, bool allowHttpsUpgrade = true);

} // namespace tangerine
