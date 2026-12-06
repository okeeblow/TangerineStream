#include "storage/migrations.hpp"
#include "storage/sqlite_statement.hpp"
#include <iterator>
#include <map>
#include <memory>
#include <tuple>

namespace tangerine {

namespace {

constexpr const char* migrations[] = {
#include "migrations.inc"
};

// Ignore rows, DDL formatting, and historical changes to preference defaults.
// Include generated columns, which PRAGMA table_info omits.
using Columns = std::map<std::string, std::string>;
using LibrarySchema = std::map<std::tuple<std::string, std::string, std::string>, Columns>;

LibrarySchema readSchema(sqlite3* db) {
    LibrarySchema schema;
    Statement rows(db, "SELECT s.type,s.name,s.tbl_name,c.name,c.type||':'||c.pk||':'||c.hidden||':'||c.[notnull]"
                       " FROM main.sqlite_schema s LEFT JOIN pragma_table_xinfo("
                       " CASE WHEN s.type IN ('table','view') THEN s.name END,'main') c ON true"
                       " WHERE s.name NOT GLOB 'sqlite_*'");
    while (rows.row()) {
        auto& columns = schema[{rows.text(0), rows.text(1), rows.text(2)}];
        const auto column = rows.text(3);
        if (!column.empty()) columns.emplace(column, rows.text(4));
    }
    return schema;
}

LibrarySchema expectedSchema(size_t version) {
    sqlite3* db = nullptr;
    const int status = sqlite3_open(":memory:", &db);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> reference(db, sqlite3_close);
    if (status != SQLITE_OK) databaseError(db);
    for (size_t step = 0; step < version; ++step)
        if (sqlite3_exec(db, migrations[step], nullptr, nullptr, nullptr) != SQLITE_OK) databaseError(db);
    return readSchema(db);
}

void checkSchema(sqlite3* db) {
    static const auto required = expectedSchema(std::size(migrations));
    const auto actual = readSchema(db);
    for (const auto& [object, columns] : required) {
        const auto& [kind, name, table] = object;
        const auto found = actual.find(object);
        if (found == actual.end())
            incompatibleSchema("Missing " + kind + " " + name + " on " + table);
        for (const auto& [field, type] : columns) {
            const auto column = found->second.find(field);
            if (column == found->second.end() || column->second != type)
                incompatibleSchema("Incompatible column " + name + "." + field);
        }
    }
}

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

void migrateLibrary(sqlite3* db) try {
    Transaction transaction(db);
    Statement version(db, "PRAGMA user_version");
    if (!version.row()) databaseError(db);
    auto schema = version.integer(0);
    version.run();
    const auto latest = static_cast<std::int64_t>(std::size(migrations));
    if (schema > latest)
        throw NewerLibrary("A newer version of Tangerine Stream saved this library.");
    if (schema < 0)
        incompatibleSchema("Unsupported library database version " + std::to_string(schema));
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
    // Album numbering shipped in preview databases as 013 and 014 before
    // the two data-only migrations ahead of it were removed.
    if ((schema == 13 || schema == 14) && !hasColumn(db, "servers", "filter_libraries")) {
        static const auto albumNumbering = expectedSchema(12);
        if (readSchema(db) == albumNumbering) schema = 12;
    }
    for (; schema < latest; ++schema) {
        const int status = sqlite3_exec(db, migrations[schema], nullptr, nullptr, nullptr);
        if (status != SQLITE_OK) databaseError(db);
        auto update = "PRAGMA user_version=" + std::to_string(schema + 1);
        Statement(db, update.c_str()).run();
    }
    checkSchema(db);
    transaction.commit();
} catch (const DatabaseError& error) {
    if (error.result == SQLITE_ERROR || error.result == SQLITE_SCHEMA)
        incompatibleSchema("Could not apply or verify the library schema");
    throw;
}

} // namespace tangerine
