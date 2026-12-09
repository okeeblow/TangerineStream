#include "storage/catalog_writer.hpp"
#include "storage/sqlite_statement.hpp"

namespace tangerine {
namespace {

constexpr auto songs = static_cast<int>(BrowseKind::song);
constexpr auto tracks = static_cast<int>(BrowseKind::tracks);
constexpr char metadata[] = "title,artist,album,suffix,mime,duration_seconds,cover_id,album_id,artist_id,"
    "album_artist_id,album_artist,genre,disc_number,track_number,year,sort_tags";

void execute(sqlite3* db, const char* sql) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK) databaseError(db);
}

} // namespace

void refreshAlbumNumbering(sqlite3* db, std::int64_t server, const std::string* album) {
    const std::string scope = album ? " WHERE server=? AND numbering_album=?" : " WHERE server=?";
    auto update = [&](const std::string& sql) {
        Statement statement(db,(sql+scope).c_str());
        statement.bind(server);
        if (album) statement.bind(*album);
        statement.run();
    };
    update("DELETE FROM albums_starting_at_101");
    update("INSERT INTO albums_starting_at_101 SELECT * FROM complete_albums_starting_at_101");
}

CatalogWriter::CatalogWriter(const std::filesystem::path& path) {
    try {
        if (sqlite3_open_v2(utf8(path.wstring()).c_str(), &db_, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK)
            databaseError(db_);
        sqlite3_busy_timeout(db_, 5000);
        execute(db_, "PRAGMA foreign_keys=ON; PRAGMA temp_store=FILE;"
            "CREATE TEMP TABLE incoming_tracks AS SELECT remote_id,title,artist,album,suffix,mime,duration_seconds,"
            "cover_id,album_id,artist_id,album_artist_id,album_artist,genre,disc_number,track_number,year,sort_tags"
            " FROM tracks WHERE 0;"
            "CREATE UNIQUE INDEX temp.incoming_track_id ON incoming_tracks(remote_id);"
            "CREATE TEMP TABLE incoming_entries(kind INTEGER,id TEXT,slot INTEGER,title TEXT,subtitle TEXT,"
            "cover_id TEXT,songs INTEGER,duration_seconds INTEGER,sort_tags TEXT,PRIMARY KEY(kind,id,slot)) WITHOUT ROWID;"
            "CREATE TEMP TABLE affected_ids(id TEXT PRIMARY KEY) WITHOUT ROWID;");
    } catch (...) {
        sqlite3_close(db_);
        throw;
    }
}

CatalogWriter::~CatalogWriter() { sqlite3_close(db_); }

CatalogCheck CatalogWriter::lastCheck(Id server, const BrowseLocation& location) {
    Statement check(db_, "SELECT checked_at_ms,scan,metadata_revision FROM catalog_lists WHERE server=? AND parent_kind=? AND parent_id=?");
    check.bind(server).bind(static_cast<int>(location.kind)).bind(location.id);
    return check.row() ? CatalogCheck{check.integer(0), check.text(1), static_cast<int>(check.integer(2))} : CatalogCheck{};
}

AlbumVersions CatalogWriter::albumVersions(Id server) {
    AlbumVersions result;
    Statement rows(db_, "SELECT id,imported FROM catalog_album_versions WHERE server=?");
    rows.bind(server);
    while (rows.row()) result.emplace(rows.text(0), rows.text(1));
    return result;
}

bool CatalogWriter::libraryEmpty(Id server) {
    Statement rows(db_, "SELECT 1 FROM catalog WHERE server=? AND parent_kind IN (?,?) AND parent_id='' LIMIT 1");
    rows.bind(server).bind(static_cast<int>(BrowseKind::albums)).bind(tracks);
    return !rows.row();
}

std::vector<std::string> CatalogWriter::stalePlaylists(Id server) {
    Statement rows(db_, "SELECT parent_id FROM catalog_lists WHERE server=? AND parent_kind=? AND checked_at_ms=1");
    rows.bind(server).bind(static_cast<int>(BrowseKind::playlistTracks));
    std::vector<std::string> result;
    while (rows.row()) result.push_back(rows.text(0));
    return result;
}

void CatalogWriter::begin() {
    execute(db_, "DELETE FROM incoming_tracks; DELETE FROM incoming_entries; DELETE FROM affected_ids;");
    position_ = 0;
}

void CatalogWriter::affected(const std::string& id) {
    Statement(db_, "INSERT OR IGNORE INTO affected_ids VALUES(?)").bind(id).run();
}

void CatalogWriter::append(const BrowseLocation& location, const BrowsePage& page) {
    execute(db_, "SAVEPOINT stage_page");
    try {
        Statement trackRow(db_, "INSERT OR REPLACE INTO incoming_tracks VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
        Statement entry(db_, "INSERT INTO incoming_entries VALUES(?,?,?,?,?,?,?,?,?)");
        auto stageTrack = [&](const Track& t) {
            trackRow.bind(t.id).bind(t.title).bind(t.artist).bind(t.album).bind(t.suffix).bind(t.mime)
                .bind(t.duration).bind(t.coverId).bind(t.albumId).bind(t.artistId).bind(t.albumArtistId)
                .bind(t.albumArtist).bind(t.genre).bind(t.discNumber).bind(t.trackNumber).bind(t.year)
                .bind(encodeMediaMetadata(t.metadata)).run();
            trackRow.rewind();
        };
        for (const auto& t : page.relatedTracks) stageTrack(t);
        for (const auto& t : page.tracks) {
            stageTrack(t);
            const auto slot = location.kind == BrowseKind::playlistTracks ? position_++ : 0;
            entry.bind(songs).bind(t.id).bind(slot).bind(t.title).bind(t.artist).bind(t.coverId)
                .bind(-1).bind(0).bind(std::string{}).run();
            entry.rewind();
        }
        for (const auto& item : page.items) {
            entry.bind(static_cast<int>(item.target.kind)).bind(item.target.id).bind(0).bind(item.target.title)
                .bind(item.subtitle).bind(item.coverId).bind(item.songCount).bind(item.duration)
                .bind(encodeMediaMetadata(item.metadata)).run();
            entry.rewind();
        }
        execute(db_, "RELEASE stage_page");
    } catch (...) {
        sqlite3_exec(db_, "ROLLBACK TO stage_page; RELEASE stage_page", nullptr, nullptr, nullptr);
        throw;
    }
}

bool CatalogWriter::publish(const Server& profile, const BrowseLocation& location, CatalogUpdate mode,
                            const std::string& scan, const AlbumVersions* versions, bool onlyIfMissing) {
    Transaction commit(db_);
    const auto changed = writeList(profile, location, mode, scan, versions, onlyIfMissing);
    commit.commit();
    return changed;
}

std::pair<bool, bool> CatalogWriter::publishLibrary(const Server& profile, const BrowsePage& albums,
        const AlbumVersions& versions, const std::set<std::string>& removed, const std::string& scan, bool complete) {
    Transaction commit(db_);
    const auto songsChanged = writeList(profile, {BrowseKind::tracks, {}, {}},
        complete ? CatalogUpdate::replaceList : CatalogUpdate::replaceAlbumSongs, scan, &versions, false);
    begin();
    const BrowseLocation list{BrowseKind::albums, {}, {}};
    append(list, albums);
    for (const auto& id : removed) affected(id);
    const auto albumsChanged = writeList(profile, list,
        complete ? CatalogUpdate::replaceList : CatalogUpdate::replaceObjects, scan, nullptr, false);
    commit.commit();
    return {albumsChanged, songsChanged};
}

bool CatalogWriter::writeList(const Server& profile, const BrowseLocation& location, CatalogUpdate mode,
                              const std::string& scan, const AlbumVersions* versions, bool onlyIfMissing) {
    const Id server = profile.id;
    const int kind = static_cast<int>(location.kind);
    Statement account(db_, "SELECT 1 FROM servers WHERE id=? AND url=? AND user=? AND connection_revision=? AND configured=1");
    account.bind(server).bind(profile.url).bind(profile.user).bind(profile.connectionRevision);
    if (!account.row()) throw Error("The library account changed during synchronization.");
    const auto previous = lastCheck(server, location);
    bool changed = !previous.checkedMs;
    if (onlyIfMissing && !changed) return false;

    std::set<std::string> changedAlbums;
    const bool partialSongs = kind == tracks && mode != CatalogUpdate::replaceList;
    auto collectAlbums = [&](const char* predicate) {
        const std::string sql = std::string("SELECT DISTINCT numbering_album FROM tracks WHERE server=? AND ") + predicate;
        Statement albums(db_,sql.c_str());
        albums.bind(server);
        while (albums.row()) changedAlbums.insert(albums.text(0));
    };
    if (partialSongs) {
        // A deletion or move can change the first track of the old release.
        collectAlbums(mode == CatalogUpdate::replaceAlbumSongs ? "album_id IN affected_ids" : "remote_id IN affected_ids");
        collectAlbums("remote_id IN (SELECT remote_id FROM incoming_tracks)");
    }

    const auto playlistTracks = static_cast<int>(BrowseKind::playlistTracks);
    if (location.kind == BrowseKind::playlists) {
        // Servers expose playlist edits through the header's change date and track count.
        Statement(db_, "UPDATE catalog_lists SET checked_at_ms=1 WHERE server=? AND parent_kind=? AND parent_id IN"
            " (SELECT i.id FROM incoming_entries i JOIN catalog c ON c.server=? AND c.parent_kind=? AND c.parent_id=''"
            " AND (c.kind,c.id)=(i.kind,i.id) LEFT JOIN catalog_totals t ON (t.server,t.kind,t.id)=(c.server,c.kind,c.id)"
            " WHERE (i.sort_tags,i.songs) IS NOT (c.sort_tags,coalesce(t.songs,-1)))")
            .bind(server).bind(playlistTracks).bind(server).bind(kind).run();
    }

    if (profile.isNavidrome()) {
        // Native album and song updates include the library even when only one object changed.
        Statement(db_, "INSERT OR REPLACE INTO library_albums(server,album_id,library_id)"
            " SELECT ?,i.album,l.library_id FROM (SELECT album_id AS album,sort_tags FROM incoming_tracks"
            " UNION ALL SELECT id,sort_tags FROM incoming_entries WHERE kind=13) i"
            " JOIN server_libraries l ON l.server=? AND l.lost_at_ms=0"
            " AND l.library_id=CAST(json_extract(nullif(i.sort_tags,''),'$.libraryId') AS TEXT) WHERE i.album<>''")
            .bind(server).bind(server).run();
    }
    // Remove membership before updating tracks. A track may have moved between albums.
    std::string prune = "DELETE FROM catalog WHERE server=? AND parent_kind=? AND parent_id=? ";
    if (mode == CatalogUpdate::replaceAlbumSongs)
        prune += "AND track_key IN (SELECT key FROM tracks WHERE server=? AND album_id IN affected_ids) ";
    if (mode == CatalogUpdate::replaceObjects) prune += "AND id IN affected_ids ";
    prune += "AND NOT EXISTS (SELECT 1 FROM incoming_entries i WHERE (i.kind,i.id,i.slot)=(catalog.kind,catalog.id,catalog.slot))";
    if (profile.isNavidrome()) {
        prune += " AND NOT EXISTS (SELECT 1 FROM library_albums a JOIN server_libraries l USING(server,library_id)"
            " WHERE a.server=catalog.server AND l.lost_at_ms<>0 AND a.album_id=CASE"
            " WHEN catalog.kind=13 THEN catalog.id WHEN catalog.kind=15 THEN"
            " (SELECT album_id FROM tracks WHERE key=catalog.track_key) END)";
    }
    Statement removed(db_, prune.c_str());
    removed.bind(server).bind(kind).bind(location.id);
    if (mode == CatalogUpdate::replaceAlbumSongs) removed.bind(server);
    removed.run();
    changed |= sqlite3_changes(db_) != 0;

    // Cached originals still need the decoder information for the file on disk.
    Statement(db_, "UPDATE incoming_tracks AS i SET (suffix,mime)=(SELECT suffix,mime FROM tracks t"
        " WHERE t.server=? AND t.remote_id=i.remote_id) WHERE remote_id IN (SELECT remote_id FROM tracks"
        " WHERE server=? AND bytes>0 AND cached_format='')").bind(server).bind(server).run();
    static const auto mergeTracks = std::string("INSERT INTO tracks(key,server,remote_id,") + metadata +
        ") SELECT (SELECT key FROM next_track_key)+row_number() OVER ()-1, changed.* FROM (SELECT ?,remote_id," + metadata + " FROM incoming_tracks i WHERE ? OR NOT EXISTS"
        " (SELECT 1 FROM catalog c WHERE c.server=? AND c.parent_kind=? AND c.parent_id='' AND c.kind=?"
        " AND c.id=i.remote_id AND c.slot=0) EXCEPT SELECT server,remote_id," + metadata +
        " FROM tracks WHERE server=? AND remote_id IN (SELECT remote_id FROM incoming_tracks)) changed WHERE 1"
        " ON CONFLICT(server,remote_id) DO UPDATE SET (" + metadata + ")=(excluded.title,excluded.artist,"
        "excluded.album,excluded.suffix,excluded.mime,excluded.duration_seconds,excluded.cover_id,excluded.album_id,"
        "excluded.artist_id,excluded.album_artist_id,excluded.album_artist,excluded.genre,excluded.disc_number,"
        "excluded.track_number,excluded.year,excluded.sort_tags)";
    Statement(db_, mergeTracks.c_str()).bind(server).bind(kind == tracks).bind(server).bind(tracks)
        .bind(songs).bind(server).run();
    changed |= sqlite3_changes(db_) != 0;
    Statement(db_, "INSERT INTO catalog(server,parent_kind,parent_id,kind,id,slot,title,subtitle,cover_id,track_key,sort_tags)"
        " SELECT ?,?,?,i.kind,i.id,i.slot,i.title,i.subtitle,i.cover_id,coalesce(t.key,0),i.sort_tags FROM incoming_entries i"
        " LEFT JOIN tracks t ON i.kind=? AND t.server=? AND t.remote_id=i.id WHERE 1"
        " ON CONFLICT(server,parent_kind,parent_id,kind,id,slot) DO UPDATE SET (title,subtitle,cover_id,track_key,sort_tags)="
        "(excluded.title,excluded.subtitle,excluded.cover_id,excluded.track_key,excluded.sort_tags)"
        " WHERE (title,subtitle,cover_id,track_key,sort_tags) IS NOT"
        " (excluded.title,excluded.subtitle,excluded.cover_id,excluded.track_key,excluded.sort_tags)")
        .bind(server).bind(kind).bind(location.id).bind(songs).bind(server).run();
    changed |= sqlite3_changes(db_) != 0;
    Statement(db_, "INSERT INTO catalog_totals SELECT ?,kind,id,songs,duration_seconds FROM incoming_entries"
        " WHERE songs>=0 OR duration_seconds>0 ON CONFLICT(server,kind,id) DO UPDATE SET songs=excluded.songs,duration_seconds=excluded.duration_seconds"
        " WHERE (songs,duration_seconds) IS NOT (excluded.songs,excluded.duration_seconds)").bind(server).run();
    changed |= sqlite3_changes(db_) != 0;
    if (location.kind == BrowseKind::playlistTracks) {
        // A smart playlist's header can still describe its previous evaluation.
        Statement(db_, "INSERT INTO catalog_totals SELECT ?,?,?,count(*),"
            " CASE WHEN min(t.duration_seconds)>0 THEN sum(t.duration_seconds) ELSE 0 END"
            " FROM incoming_entries e JOIN incoming_tracks t ON t.remote_id=e.id WHERE e.kind=?"
            " ON CONFLICT(server,kind,id) DO UPDATE SET songs=excluded.songs,duration_seconds=excluded.duration_seconds"
            " WHERE (songs,duration_seconds) IS NOT (excluded.songs,excluded.duration_seconds)")
            .bind(server).bind(kind).bind(location.id).bind(songs).run();
        changed |= sqlite3_changes(db_) != 0;
    }
    if (location.kind == BrowseKind::playlists) {
        constexpr char missing[] = " WHERE server=? AND parent_kind=? AND parent_id NOT IN"
            " (SELECT id FROM catalog WHERE server=? AND parent_kind=? AND parent_id='')";
        for (const char* table : {"catalog", "catalog_lists"})
            Statement(db_, (std::string("DELETE FROM ") + table + missing).c_str())
                .bind(server).bind(playlistTracks).bind(server).bind(kind).run();
    }
    if (versions) {
        if (mode == CatalogUpdate::replaceList)
            Statement(db_, "DELETE FROM catalog_album_versions WHERE server=?").bind(server).run();
        else
            Statement(db_, "DELETE FROM catalog_album_versions WHERE server=? AND id IN affected_ids").bind(server).run();
        Statement version(db_, "INSERT INTO catalog_album_versions VALUES(?,?,?)");
        for (const auto& [id, imported] : *versions) {
            version.bind(server).bind(id).bind(imported).run();
            version.rewind();
        }
    }
    Statement(db_, "INSERT OR REPLACE INTO catalog_lists VALUES(?,?,?,?,?,?)")
        .bind(server).bind(kind).bind(location.id).bind(nowMs()).bind(scan)
        .bind(profile.isNavidrome() && mode == CatalogUpdate::replaceList ? nativeMetadataRevision : previous.metadataRevision).run();
    if (changed && partialSongs) {
        collectAlbums("remote_id IN (SELECT remote_id FROM incoming_tracks)");
        for (const auto& album : changedAlbums) if (!album.empty()) refreshAlbumNumbering(db_, server, &album);
    } else if (changed && kind == tracks) refreshAlbumNumbering(db_, server);
    if (changed && location.kind == BrowseKind::albumTracks) refreshAlbumNumbering(db_, server, &location.id);
    return changed;
}

} // namespace tangerine
