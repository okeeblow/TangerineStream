#include "storage/store.hpp"
#include "storage/sqlite_statement.hpp"

namespace tangerine {

MusicLibraries Store::loadLibraries(Id server) {
    MusicLibraries libraries;
    auto rows = prepare("SELECT library_id,name FROM server_libraries WHERE server=? AND lost_at_ms=0");
    rows.bind(server);
    while (rows.row()) libraries.emplace(rows.text(0), rows.text(1));
    return libraries;
}

bool Store::updateLibraries(const Server& account, const MusicLibraries& accessible) {
    std::scoped_lock lock(mutex_);
    Transaction transaction(db_);
    auto profile = prepare("SELECT filter_libraries FROM servers WHERE id=? AND configured=1 AND connection_revision=?");
    profile.bind(account.id).bind(account.connectionRevision);
    if (!profile.row()) throw Error("The account changed while checking its libraries.");
    auto previous = loadLibraries(account.id);
    // An upgraded profile may contain music that the account can no longer list.
    auto legacy = prepare("SELECT 1 FROM tracks WHERE server=?1 UNION ALL SELECT 1 FROM catalog WHERE server=?1 LIMIT 1");
    const bool existingCatalog = previous.empty() && !profile.integer(0) && legacy.bind(account.id).row();
    const bool restrict = existingCatalog || accessible.size() != 1 ||
        (!previous.empty() && !accessible.count(previous.begin()->first));
    if (previous == accessible && (!restrict || profile.integer(0))) return false;

    bool membershipChanged = previous.size() != accessible.size();
    for (const auto& [id, name] : previous) {
        if (accessible.count(id)) continue;
        membershipChanged = true;
        prepare("UPDATE server_libraries SET lost_at_ms=?,indexed=0 WHERE server=? AND library_id=? AND lost_at_ms=0")
            .bind(nowMs()).bind(account.id).bind(id).run();
    }
    for (const auto& [id, name] : accessible)
        prepare("INSERT INTO server_libraries(server,library_id,name) VALUES(?,?,?)"
            " ON CONFLICT(server,library_id) DO UPDATE SET name=excluded.name,lost_at_ms=0")
            .bind(account.id).bind(id).bind(name).run();

    if (!profile.integer(0) && previous.size() == 1 && membershipChanged) {
        // Older single-library catalogs and OpenSubsonic responses lack a library ID.
        auto assign = prepare("INSERT OR IGNORE INTO library_albums SELECT ?,album,? FROM"
            " (SELECT album_id AS album FROM tracks WHERE server=? AND album_id<>'' UNION"
            " SELECT id FROM catalog WHERE server=? AND kind=13)");
        assign.bind(account.id).bind(previous.begin()->first).bind(account.id).bind(account.id).run();
    }
    if (restrict)
        prepare("UPDATE servers SET filter_libraries=1 WHERE id=?").bind(account.id).run();
    if (membershipChanged || accessible.empty()) {
        prepare("UPDATE catalog_lists SET scan='',checked_at_ms=1 WHERE server=?").bind(account.id).run();
    }
    transaction.commit();
    return true;
}

std::vector<std::string> Store::librariesToFilter(Id server, bool unindexedOnly) {
    std::scoped_lock lock(mutex_);
    std::vector<std::string> ids;
    auto rows = prepare("SELECT library_id FROM server_libraries JOIN servers ON servers.id=server"
        " WHERE server=? AND filter_libraries AND lost_at_ms=0 AND (NOT ? OR indexed=0)");
    rows.bind(server).bind(unindexedOnly);
    while (rows.row()) ids.push_back(rows.text(0));
    return ids;
}

void Store::indexLibrary(const Server& account, const std::string& library, const std::set<std::string>& albums) {
    std::scoped_lock lock(mutex_);
    Transaction transaction(db_);
    auto check = prepare("SELECT 1 FROM server_libraries JOIN servers ON servers.id=server WHERE server=?"
        " AND library_id=? AND lost_at_ms=0 AND configured=1 AND connection_revision=?");
    if (!check.bind(account.id).bind(library).bind(account.connectionRevision).row())
        throw Error("The library changed while indexing its albums.");
    // A disappearing album can signal a concurrent permission change. Keep its owner
    // until expiry or a positive observation in a different library.
    auto assign = prepare("INSERT OR REPLACE INTO library_albums VALUES(?,?,?)");
    for (const auto& id : albums) {
        assign.bind(account.id).bind(id).bind(library).run();
        assign.rewind();
    }
    prepare("UPDATE server_libraries SET indexed=1 WHERE server=? AND library_id=?").bind(account.id).bind(library).run();
    transaction.commit();
}

void Store::expireLibraries(std::int64_t now) {
    std::scoped_lock lock(mutex_);
    const auto cutoff = now - metadataRecheckInterval.count();
    auto due = prepare("SELECT 1 FROM server_libraries WHERE lost_at_ms BETWEEN 1 AND ? LIMIT 1");
    if (!due.bind(cutoff).row()) return;
    due.run();
    Transaction transaction(db_);
    auto rows = prepare("SELECT server,library_id FROM server_libraries WHERE lost_at_ms BETWEEN 1 AND ?");
    rows.bind(cutoff);
    std::vector<std::pair<Id,std::string>> expired;
    while (rows.row()) expired.emplace_back(rows.integer(0),rows.text(1));
    std::vector<std::filesystem::path> files;
    for (const auto& [server,library] : expired) {
        const std::string albums = "(SELECT album_id FROM library_albums WHERE server=?1 AND library_id=?2)";
        const auto tracks = "(SELECT key FROM tracks WHERE server=?1 AND album_id IN " + albums + ")";
        auto query = [&](const std::string& sql) {
            prepare(sql.c_str()).bind(server).bind(library).run();
        };
        auto cached = prepare(("SELECT key FROM tracks WHERE server=?1 AND bytes>0 AND album_id IN "+albums).c_str());
        cached.bind(server).bind(library);
        while (cached.row()) files.push_back(audioPath(loadTrack(cached.integer(0))));
        auto covers = prepare(("SELECT track,ext FROM playlist_covers WHERE track IN "+tracks).c_str());
        covers.bind(server).bind(library);
        while (covers.row()) {
            const auto ext = covers.text(1);
            if (ext=="jpg" || ext=="png" || ext=="gif" || ext=="bmp" || ext=="webp")
                files.push_back(cache_.parent_path()/L"items"/std::to_wstring(covers.integer(0))/(L"cover."+wide(ext)));
        }
        const auto songs = "(SELECT remote_id FROM tracks WHERE key IN "+tracks+")";
        // Artwork can be shared by albums. Keep a cover while any surviving row references it.
        query("DELETE FROM artwork WHERE server=?1 AND cover_key IN ("
            "SELECT 'cover:'||cover_id FROM tracks WHERE key IN "+tracks+" AND cover_id<>'' UNION "
            "SELECT 'cover:'||cover_id FROM catalog WHERE server=?1 AND kind=13 AND id IN "+albums+" AND cover_id<>''"
            " UNION SELECT '13:'||album_id FROM library_albums WHERE server=?1 AND library_id=?2"
            " UNION SELECT '15:'||remote_id FROM tracks WHERE key IN "+tracks+")"
            " AND cover_key NOT IN (SELECT 'cover:'||cover_id FROM tracks WHERE server=?1 AND key NOT IN "+tracks+
            " AND cover_id<>'' UNION SELECT 'cover:'||cover_id FROM catalog WHERE server=?1 AND cover_id<>''"
            " AND NOT (kind=13 AND id IN "+albums+") AND NOT (kind=15 AND id IN "+songs+"))");
        artworkBytes_.reset();
        query("DELETE FROM catalog WHERE server=?1 AND (track_key IN "+tracks+
            " OR (kind IN (12,13) AND id IN "+albums+") OR (parent_kind IN (12,13) AND parent_id IN "+albums+
            ") OR (parent_kind=15 AND parent_id IN "+songs+") OR (kind=11 AND id=?2) OR (parent_kind=11 AND parent_id=?2))");
        query("DELETE FROM catalog_lists WHERE server=?1 AND ((parent_kind IN (12,13) AND parent_id IN "+albums+
            ") OR (parent_kind=15 AND parent_id IN "+songs+") OR (parent_kind=11 AND parent_id=?2))");
        query("DELETE FROM catalog_totals WHERE server=?1 AND ((kind IN (12,13) AND id IN "+albums+
            ") OR (kind=15 AND id IN "+songs+"))");
        query("DELETE FROM albums_starting_at_101 WHERE server=?1 AND numbering_album IN "+albums);
        query("DELETE FROM catalog_album_versions WHERE server=?1 AND id IN "+albums);
        query("DELETE FROM lyrics WHERE track IN "+tracks);
        query("DELETE FROM playlist_covers WHERE track IN "+tracks);
        query("INSERT OR IGNORE INTO retired_track_keys SELECT max(key) FROM tracks WHERE key IN "+tracks+" HAVING count(*)>0");
        query("DELETE FROM tracks WHERE server=?1 AND album_id IN "+albums);
        query("DELETE FROM server_libraries WHERE server=?1 AND library_id=?2");
    }
    prepare("DELETE FROM retired_track_keys WHERE highest_key<(SELECT max(highest_key) FROM retired_track_keys)").run();
    transaction.commit();
    for (const auto& file : files) DeleteFileW(file.c_str());
}

} // namespace tangerine
