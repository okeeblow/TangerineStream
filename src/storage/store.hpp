#pragma once

#include "storage/connection_backup.hpp"
#include <windows.h>
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <set>

struct sqlite3;
struct sqlite3_stmt;

namespace tangerine {

class Statement;

std::string artworkKey(const LibraryItem& item);

struct CoverRecheck {
    std::int64_t retryAtMs;
    std::int64_t connectionRevision;
    int requestedEdgePx;
    int cachedEdgePx;
};

struct CachedArtwork {
    std::string data;
    int requestedMaxEdgePx = 0;
    int cachedLongestEdgePx = 0; // Zero until the cached image has been measured.
    std::int64_t nextCheckMs = 0;

    bool canReuseFor(int targetEdgePx) const {
        if (cachedLongestEdgePx >= targetEdgePx || requestedMaxEdgePx >= targetEdgePx) return true;
        // Stop asking for larger covers once the server returns its limit. Allow one pixel for rounding.
        return cachedLongestEdgePx > 0 && requestedMaxEdgePx - cachedLongestEdgePx > 1;
    }
};

enum class ServerRecovery { none, automatic, confirmed };

class Store {
public:
    static constexpr wchar_t separateLibraryDirectory[] = L"Separate library";
    explicit Store(const std::filesystem::path& directory, ServerRecovery recovery = ServerRecovery::none);
    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    std::vector<Server> servers();
    Server server(Id id);
    bool updateLibraries(const Server& account, const MusicLibraries& accessible);
    std::vector<std::string> librariesToFilter(Id server, bool unindexedOnly = false);
    void indexLibrary(const Server& account, const std::string& library, const std::set<std::string>& albums);
    void expireLibraries(std::int64_t now);
    bool rememberServerSoftware(const Server& account, const std::string& softwareType);
    void scheduleSoftwareCheck(const Server& account, std::int64_t nextCheckMs);
    void scheduleEventCheck(const Server& account, std::int64_t nextCheckMs);
    void saveProfiles(std::vector<Server>& profiles, int rollingMiB, bool sharedRoot,
                      const std::vector<Id>& removed = {}, const LibraryPreferences* library = nullptr);
    LibraryPreferences libraryPreferences();
    bool sharedRoot();
    bool hasVisitedBranch(Id server, const std::string& library = {});
    void rememberBranchVisit(Id server, const std::string& library = {});
    int rollingMiB();
    std::string playbackSecret();
    int playbackPort();
    bool textCatalog();
    SortTags viewSettings(BrowseKind kind);
    void saveViewSettings(BrowseKind kind, const SortTags& values);
    std::string inputLayout();
    void saveInputLayout(const std::string& layout);
    int coverSize();
    void saveCoverSize(int size);
    std::string browseOrder(BrowseKind kind);
    void saveBrowseOrder(BrowseKind kind, const std::string& value);
    bool offlineMode();
    void setOfflineMode(bool offline);
    bool networkAvailable(Id server);
    bool connectionRetryDue(Id server);
    void connectionFailed(Id server);
    void connectionRestored(Id server);

    void rememberPage(Id server, const BrowseLocation& location, bool unfiltered,
                      int offset, BrowsePage& page);
    BrowsePage cachedPage(Id server, const BrowseLocation& location, const std::string& query, int offset);
    BrowsePage browseList(Id server, const BrowseLocation& location, const std::string& query,
                          bool* serverHasDiscNumbers = nullptr, CustomTagFields* customTags = nullptr);
    bool hasBrowseList(Id server, const BrowseLocation& location);
    bool playlistRefreshOnAccess(Id server, const BrowseLocation& location);
    std::filesystem::path databasePath() const { return cache_.parent_path() / L"library.sqlite3"; }
    Track track(Id key);
    std::string albumCover(Id server, const std::string& albumId);
    CachedArtwork artwork(Id server, const LibraryItem& item);
    void discardArtwork(Id server, const LibraryItem& item);
    bool stageCover(const Track& track, const LibraryItem& song, const LibraryItem& album);
    void activeCover(Id key);
    Track activeCoverTrack();
    void recordCachedCoverEdge(Id server, const LibraryItem& item, int requestedMaxEdgePx, int cachedLongestEdgePx);
    std::optional<CoverRecheck> claimCoverRecheck(const Server& account, const LibraryItem& item);
    std::string saveArtwork(Id server, const LibraryItem& item, int requestedMaxEdgePx, int cachedLongestEdgePx,
                            std::string data, const CoverRecheck* recheck = nullptr);
    std::optional<Lyrics> lyrics(Id key, bool* checkDue = nullptr);
    std::int64_t claimLyricsCheck(Id key, bool recheckCached);
    void retryMissingLyricsAfterReconnect(Id key, std::int64_t retryAtMs);
    bool saveLyrics(const Server& account, Id key, std::int64_t retryAtMs, const Lyrics& lyrics);
    void pin(const std::vector<Track>& tracks, bool permanent);
    void syncFavorites(Id server, const std::vector<Track>& tracks);
    std::vector<Track> pendingPins(Id server, bool upgradeFavorites, const InputExtensions& inputs);
    void postponePin(Id key);

    HANDLE openCached(Id key, std::filesystem::path& path);
    std::filesystem::path partialPath(Id key) const;
    bool reserve(Id key, std::int64_t bytes, bool upgrade);
    bool growReservation(Id key, std::int64_t bytes);
    bool publish(Id key, std::int64_t bytes, const std::string& format, std::filesystem::path& file,
                 HANDLE* playbackLease = nullptr);
    void release(Id key);
    void touch(Id key);
    void trim();

    void enqueueListen(const Track& track, std::int64_t listenedAtMs);
    std::vector<PendingListen> nextListenBatch(Id server);
    void acknowledgeListens(const std::vector<PendingListen>& listens);
    std::int64_t pendingListenCount(Id server);

private:
    Statement prepare(const char* sql);
    void closeDatabase();
    void rememberUnlocked(std::vector<Track>& tracks);
    void rememberCatalog(Id server, const BrowseLocation& location, bool unfiltered,
                         int offset, const BrowsePage& page);
    std::string setting(const char* key);
    void setSetting(const char* key, const std::string& value);
    MusicLibraries loadLibraries(Id server);
    Server loadServer(Id id);
    Id saveProfile(const Server& server);
    Track loadTrack(Id key, bool configuredOnly = false);
    std::filesystem::path audioPath(const Track& track) const;
    void reconcile();
    bool trimUnlocked(std::int64_t incoming);

    std::filesystem::path cache_;
    HANDLE lockFile_ = INVALID_HANDLE_VALUE;
    sqlite3* db_ = nullptr;
    std::map<std::string, sqlite3_stmt*, std::less<>> statements_;
    std::mutex mutex_;
    std::set<Id> configured_;
    std::map<Id, std::int64_t> downloads_;
    std::map<Id, std::chrono::steady_clock::time_point> retryConnection_;
    std::int64_t budget_ = 0;
    std::optional<std::int64_t> artworkBytes_;
    bool offline_ = false;
    Id activeCover_ = 0;
};

} // namespace tangerine
