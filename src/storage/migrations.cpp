#include "storage/migrations.hpp"
#include "storage/sqlite_statement.hpp"
#include <iterator>

namespace tangerine {

namespace {

bool hasColumn(sqlite3* db, const char* table, const char* column) {
    return sqlite3_table_column_metadata(db, "main", table, column, nullptr, nullptr, nullptr, nullptr, nullptr) == SQLITE_OK;
}

void upgradeStoredUnits(sqlite3* db) {
    struct Column { const char* table; const char* oldName; const char* name; };
    constexpr Column columns[] = {
        {"tracks", "duration", "duration_seconds"}, {"tracks", "last_use", "last_used_at_ms"},
        {"tracks", "retry_at", "retry_at_ms"}, {"catalog_totals", "duration", "duration_seconds"},
        {"artwork", "last_use", "last_used_at_ms"}, {"playlist_covers", "last_use", "last_used_at_ms"},
        {"lyrics", "checked", "checked_at_ms"}, {"catalog_lists", "checked_ms", "checked_at_ms"}
    };
    for (const auto& column : columns) {
        if (!hasColumn(db, column.table, column.oldName)) continue;
        auto sql = std::string("ALTER TABLE ") + column.table + " RENAME COLUMN " + column.oldName + " TO " + column.name;
        Statement(db, sql.c_str()).run();
    }

    Statement(db, "UPDATE settings SET name='cover_size_px' WHERE name='cover_size'").run();
    struct Field { const char* oldName; const char* name; bool audioTag = false; };
    constexpr Field fields[] = {
        {"bitRate", "bit_rate_kbps", true}, {"sampleRate", "sample_rate_hz", true}, {"bitDepth", "bits_per_sample", true},
        {"duration", "duration_seconds"}, {"rating", "rating_fraction"}, {"split", "split_percentage"}
    };
    // Saved view settings contain field IDs as keys, comma-separated columns and signed sort orders.
    Statement views(db, "SELECT name,value FROM settings WHERE name GLOB 'library_view_*' OR name GLOB 'browse_order_*'");
    while (views.row()) {
        const auto saved = views.text(1);
        std::string result;
        for (std::size_t i = 0; i < saved.size();) {
            const auto start = i;
            while (i < saved.size() && ((saved[i] >= 'a' && saved[i] <= 'z') ||
                   (saved[i] >= 'A' && saved[i] <= 'Z') || (saved[i] >= '0' && saved[i] <= '9') || saved[i] == '_')) ++i;
            if (i == start) { result += saved[i++]; continue; }
            auto token = saved.substr(start, i - start);
            for (const auto& field : fields)
                if (token == field.oldName) { token = field.name; break; }
            result += token;
        }
        if (result != saved) Statement(db, "UPDATE settings SET value=? WHERE name=?").bind(result).bind(views.text(0)).run();
    }
    for (const char* table : {"tracks", "catalog"}) {
        if (!hasColumn(db, table, "sort_tags")) continue;
        const auto update = std::string("UPDATE ") + table + " SET sort_tags=";
        for (const auto& field : fields) {
            if (!field.audioTag) continue;
            const auto sql = update + "json_remove(json_set(sort_tags,?,json_extract(sort_tags,?)),?)"
                                      " WHERE sort_tags<>'' AND json_type(sort_tags,?) IS NOT NULL";
            const auto from = std::string("$.") + field.oldName;
            Statement(db, sql.c_str()).bind(std::string("$.") + field.name).bind(from).bind(from).bind(from).run();
        }
        const auto sql = update +
            "CASE WHEN CAST(json_extract(sort_tags,'$.rating') AS REAL)>0"
            " AND CAST(json_extract(sort_tags,'$.rating') AS REAL)<=5 THEN"
            " json_set(json_remove(sort_tags,'$.rating'),'$.rating_fraction',CAST(json_extract(sort_tags,'$.rating') AS REAL)/5.0)"
            " ELSE json_remove(sort_tags,'$.rating') END WHERE sort_tags<>'' AND json_type(sort_tags,'$.rating') IS NOT NULL";
        Statement(db, sql.c_str()).run();
    }
}

} // namespace

void migrateLibrary(sqlite3* db) {
    static constexpr const char* migrations[] = {
#include "migrations.inc"
    };
    Transaction transaction(db);
    Statement version(db, "PRAGMA user_version");
    if (!version.row()) databaseError(db);
    auto schema = version.integer(0);
    version.run();
    const auto latest = static_cast<std::int64_t>(std::size(migrations));
    if (schema > latest)
        throw NewerLibrary("A newer version of Tangerine Stream saved this library.");
    if (schema < 0)
        throw Error("Unsupported library database version " + std::to_string(schema) +
                    ". This plug-in supports versions 0 through " + std::to_string(latest) + ".");
    if (hasColumn(db, "tracks", "duration")) {
        upgradeStoredUnits(db);
        // The first preview of schema 11 scheduled only event notifications.
        if (schema == 11) {
            if (!hasColumn(db, "artwork", "next_check_ms"))
                Statement(db, "ALTER TABLE artwork ADD COLUMN next_check_ms INTEGER NOT NULL DEFAULT 0").run();
            if (!hasColumn(db, "lyrics", "retry_at_ms"))
                Statement(db, "ALTER TABLE lyrics ADD COLUMN retry_at_ms INTEGER NOT NULL DEFAULT 0").run();
        }
    }
    // Keep covers already cached by preview builds that used the original column names.
    if (schema >= 6 && schema <= 8) {
        auto renameArtworkColumn = [db](const char* previous, const char* current) {
            if (sqlite3_table_column_metadata(db, "main", "artwork", previous, nullptr, nullptr,
                                              nullptr, nullptr, nullptr) != SQLITE_OK) return;
            const auto sql = std::string("ALTER TABLE artwork RENAME COLUMN ") + previous + " TO " + current;
            Statement(db, sql.c_str()).run();
        };
        renameArtworkColumn("requested_size", "requested_max_edge_px");
        renameArtworkColumn("pixel_size", "cached_longest_edge_px");
    }
    for (; schema < latest; ++schema) {
        if (sqlite3_exec(db, migrations[schema], nullptr, nullptr, nullptr) != SQLITE_OK)
            throw Error("Library database migration " + std::to_string(schema + 1) +
                        " failed: " + sqlite3_errmsg(db));
        auto update = "PRAGMA user_version=" + std::to_string(schema + 1);
        Statement(db, update.c_str()).run();
    }
    transaction.commit();
}

} // namespace tangerine
