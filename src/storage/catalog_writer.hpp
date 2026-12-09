#pragma once

#include "core/model.hpp"
#include <filesystem>

struct sqlite3;

namespace tangerine {

void refreshAlbumNumbering(sqlite3* db, std::int64_t server, const std::string* album = nullptr);

using AlbumVersions = std::map<std::string, std::string, std::less<>>;
enum class CatalogUpdate { replaceList, replaceObjects, replaceAlbumSongs };

struct CatalogCheck {
    std::int64_t checkedMs = 0;
    std::string scan;
    int metadataRevision = 0;
};

// Revision 1 indexed custom tags; revision 2 also records native missing-file flags.
constexpr int nativeMetadataRevision = 2;

// One writer per sync worker. Pages accumulate in private SQLite temp tables.
// Network requests never hold a write transaction on the listener's library.
class CatalogWriter {
public:
    explicit CatalogWriter(const std::filesystem::path& database);
    ~CatalogWriter();
    CatalogWriter(const CatalogWriter&) = delete;
    CatalogWriter& operator=(const CatalogWriter&) = delete;
    CatalogCheck lastCheck(Id server, const BrowseLocation& location);
    AlbumVersions albumVersions(Id server);
    bool libraryEmpty(Id server);
    std::vector<std::string> stalePlaylists(Id server);
    void begin();
    void append(const BrowseLocation& location, const BrowsePage& page);
    void affected(const std::string& id);
    bool publish(const Server& profile, const BrowseLocation& location, CatalogUpdate mode,
                 const std::string& scan, const AlbumVersions* versions = nullptr, bool onlyIfMissing = false);
    std::pair<bool, bool> publishLibrary(const Server& profile, const BrowsePage& albums,
        const AlbumVersions& versions, const std::set<std::string>& removed, const std::string& scan, bool complete);
private:
    bool writeList(const Server& profile, const BrowseLocation& location, CatalogUpdate mode,
                   const std::string& scan, const AlbumVersions* versions, bool onlyIfMissing);
    sqlite3* db_ = nullptr;
    std::int64_t position_ = 0;
};

} // namespace tangerine
