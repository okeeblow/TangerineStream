#include "storage/store.hpp"
#include "catalog/year_tag.hpp"
#include "storage/migrations.hpp"
#include "storage/catalog_writer.hpp"
#include "storage/sqlite_statement.hpp"
#include "network/server.hpp"
#include "tangerine_product.h"

#include <sqlite3.h>
#include <wincrypt.h>
#include <algorithm>
#include <charconv>
#include <set>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>

namespace tangerine {
namespace {

constexpr int defaultBudget = 1024;
constexpr std::int64_t artworkBudget = 128 * MiB;

constexpr char trackColumns[] =
    "key,server,remote_id,title,artist,album,suffix,mime,duration_seconds,pinned,favorite,bytes,"
    "cover_id,album_id,artist_id,album_artist_id,album_artist,genre,disc_number,track_number,year,sort_tags,cached_format,disc_in_track";

// Windows linguistic search can equate text with different Unicode spellings.
constexpr char linguisticRows[] =
    "title GLOB '*[^ -~]*' OR artist GLOB '*[^ -~]*' OR album GLOB '*[^ -~]*'";

void sqliteContains(sqlite3_context* context, int, sqlite3_value** args) {
    auto text = static_cast<const wchar_t*>(sqlite3_value_text16(args[0]));
    auto query = static_cast<const wchar_t*>(sqlite3_value_text16(args[1]));
    if (!text || !query) { sqlite3_result_error_nomem(context); return; }
    const auto length = static_cast<std::size_t>(sqlite3_value_bytes16(args[1])) / sizeof(wchar_t);
    sqlite3_result_int(context, matches(std::wstring_view{text}, std::wstring_view{query, length}));
}

std::string trigramPhrase(const std::string& query) {
    if (query.size() < 3 || !std::all_of(query.begin(), query.end(),
        [](unsigned char ch) { return ch >= 0x20 && ch <= 0x7e; })) return {};
    std::string phrase = "\"";
    for (char ch : query) {
        if (ch == '"') phrase += '"';
        phrase += ch;
    }
    return phrase + '"';
}

Track getTrack(const Statement& statement) {
    Track track{statement.integer(0), statement.integer(1), statement.text(2), statement.text(3),
            statement.text(4), statement.text(5), statement.text(6), statement.text(7),
            static_cast<int>(statement.integer(8)), statement.integer(9) != 0,
            statement.integer(10) != 0, statement.integer(11), statement.text(12), statement.text(13),
            statement.text(14), statement.text(15), statement.text(16), statement.text(17),
            static_cast<int>(statement.integer(18)), static_cast<int>(statement.integer(19)),
            static_cast<int>(statement.integer(20)), decodeMediaMetadata(statement.text(21)), statement.text(22),
            statement.integer(23) != 0};
    if (!track.year) {
        auto year = track.metadata.tags.find("year");
        if (year != track.metadata.tags.end()) track.year = firstTagYear(year->second);
    }
    return track;
}

std::string protect(std::string password) {
    DATA_BLOB input{static_cast<DWORD>(password.size()), reinterpret_cast<BYTE*>(password.data())};
    DATA_BLOB output{};
    if (!CryptProtectData(&input, TS_PRODUCT_NAME_W, nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &output))
        throw Error("Windows could not protect the saved password.");
    std::string result;
    constexpr char digits[] = "0123456789abcdef";
    for (DWORD i = 0; i < output.cbData; ++i) {
        result += digits[output.pbData[i] >> 4];
        result += digits[output.pbData[i] & 15];
    }
    LocalFree(output.pbData);
    return result;
}

std::string unprotect(const std::string& data) {
    if (data.size() % 2) throw Error("Set the password again for this server.");
    std::string bytes;
    for (std::size_t i = 0; i + 1 < data.size(); i += 2) {
        unsigned byte = 0;
        auto parsed = std::from_chars(data.data() + i, data.data() + i + 2, byte, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != data.data() + i + 2)
            throw Error("Set the password again for this server.");
        bytes += static_cast<char>(byte);
    }
    DATA_BLOB input{static_cast<DWORD>(bytes.size()), reinterpret_cast<BYTE*>(bytes.data())};
    DATA_BLOB output{};
    if (!CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output))
        throw Error("Windows could not read this server's password. Set it again in Server settings.");
    std::string result(reinterpret_cast<char*>(output.pbData), output.cbData);
    SecureZeroMemory(output.pbData, output.cbData);
    LocalFree(output.pbData);
    return result;
}

bool hasColumn(sqlite3* db, const char* table, const char* column) {
    return sqlite3_table_column_metadata(db, "main", table, column, nullptr, nullptr, nullptr,
                                         nullptr, nullptr) == SQLITE_OK;
}

void checkListenQueue(sqlite3* source) {
    bool recognized = false;
    for (const auto table : {"pending_listens", "reports"}) {
        Statement object(source, "SELECT type FROM sqlite_schema WHERE name=? COLLATE NOCASE");
        object.bind(std::string(table));
        if (!object.row()) continue;
        if (object.text(0) != "table")
            throw IncompatibleLibrary("This version cannot check the pending listens in your original library.");
        // Even a removed account may still have listens waiting for submission.
        const auto sql = std::string("SELECT 1 FROM ") + table + " LIMIT 1";
        if (Statement(source, sql.c_str()).row())
            throw IncompatibleLibrary("Your original library has pending listens. Reinstall the version that saved it to submit them.");
        recognized = true;
    }
    if (!recognized)
        throw IncompatibleLibrary("This version cannot check the pending listens in your original library.");
}

void copyServerSettings(sqlite3* source, sqlite3* destination) {
    if (!hasColumn(source, "servers", "url") || !hasColumn(source, "servers", "user") ||
        !hasColumn(source, "servers", "password"))
        throw IncompatibleLibrary("This version cannot read the saved server addresses or sign-in details.");
    if (!hasColumn(source, "servers", "configured") ||
        Statement(source, "SELECT 1 FROM servers WHERE configured IS NULL OR configured NOT IN (0,1) LIMIT 1").row())
        throw IncompatibleLibrary("This version cannot tell which server accounts are enabled.");

    // Project only fields this build knows. A missing optional preference takes its current default.
    const struct { const char* name; const char* fallback; } preferences[] = {
        {"cache_favorites", "0"}, {"unmetered_format", "'auto'"}, {"unmetered_kbps", "0"},
        {"metered_format", "'mp3'"}, {"metered_kbps", "192"}, {"upgrade_favorites", "0"}
    };
    std::string values = "id,name,url,user,password,0"; // Reserved slot in the profile database.
    for (const auto& field : preferences) {
        values += ',';
        values += hasColumn(source, "servers", field.name) ? field.name : field.fallback;
    }
    Statement accounts(source, ("SELECT " + values + " FROM servers WHERE configured=1").c_str());
    Statement save(destination, "INSERT INTO servers(id,name,url,user,password,native,cache_favorites,unmetered_format,"
        "unmetered_kbps,metered_format,metered_kbps,upgrade_favorites) VALUES(?,?,?,?,?,?,?,?,?,?,?,?)");
    while (accounts.row()) {
        const auto url = accounts.blob(2);
        const auto user = accounts.blob(3);
        const auto password = accounts.blob(4);
        if (accounts.integer(0) <= 0 || user.empty() || user.find('\0') != user.npos || password.empty())
            throw IncompatibleLibrary("This version cannot read all of your server sign-in details.");
        try { normalizeUrl(url); }
        catch (const Error&) { throw IncompatibleLibrary("This version cannot read a saved server address."); }
        std::string decoded;
        try { decoded = unprotect(password); }
        catch (const Error&) { throw IncompatibleLibrary("Windows could not read a saved server password."); }
        if (decoded.empty()) throw IncompatibleLibrary("This version cannot read a saved server password.");
        SecureZeroMemory(decoded.data(), decoded.size());
        save.bind(accounts.integer(0)).bind(accounts.text(1)).bind(url).bind(user).bind(password)
            .bind(accounts.integer(5)).bind(accounts.integer(6)).bind(accounts.text(7)).bind(accounts.integer(8))
            .bind(accounts.text(9)).bind(accounts.integer(10)).bind(accounts.integer(11)).run();
        save.rewind();
    }
    if (hasColumn(source, "settings", "name") && hasColumn(source, "settings", "value")) {
        Statement settings(source, "SELECT name,value FROM settings WHERE name IN ('offline_mode','show_shared_root') "
            "OR (name='rolling_mib' AND CAST(value AS INTEGER) BETWEEN 0 AND 2147483647 AND CAST(CAST(value AS INTEGER) AS TEXT)=value)");
        Statement insert(destination, "INSERT OR REPLACE INTO settings(name,value) VALUES(?,?)");
        while (settings.row()) {
            insert.bind(settings.text(0)).bind(settings.text(1)).run();
            insert.rewind();
        }
    }
}

void recoverServerLibrary(sqlite3* source, const std::filesystem::path& directory, ServerRecovery mode) {
    const auto target = directory / L"library.sqlite3";
    if (std::filesystem::exists(target)) return;
    sqlite3* db = nullptr;
    const auto status = sqlite3_open(":memory:", &db);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> recovery(db, &sqlite3_close);
    if (status != SQLITE_OK) databaseError(db);
    migrateLibrary(db);
    Transaction snapshot(source);
    try {
        if (mode == ServerRecovery::automatic) checkListenQueue(source);
        copyServerSettings(source, db);
    } catch (const DatabaseError& error) {
        if (error.result != SQLITE_ERROR && error.result != SQLITE_SCHEMA && error.result != SQLITE_CONSTRAINT)
            throw;
        throw IncompatibleLibrary("This version could not read the server settings or listen queue in your original library.");
    }
    // Publish only a complete database. The original profile lock serializes recovery attempts.
    std::filesystem::create_directories(directory);
    wchar_t temporary[MAX_PATH]{};
    if (!GetTempFileNameW(directory.c_str(), L"tsr", 0, temporary))
        throw Error("Windows could not create a temporary library for your saved servers.");
    try {
        Statement(db, "VACUUM INTO ?").bind(utf8(temporary)).run();
        if (!MoveFileExW(temporary, target.c_str(), MOVEFILE_WRITE_THROUGH))
            throw Error("Windows could not install the recovered server library.");
    } catch (...) {
        DeleteFileW(temporary);
        throw;
    }
}

} // namespace

Store::Store(const std::filesystem::path& directory, ServerRecovery recovery) : cache_(directory / L"cache") {
    std::filesystem::create_directories(directory);
    lockFile_ = CreateFileW((directory / L"profile.lock").c_str(), GENERIC_WRITE, 0, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lockFile_ == INVALID_HANDLE_VALUE)
        throw Error("The " TS_PRODUCT_NAME " profile could not be opened exclusively.");
    try {
        if (sqlite3_open_v2(utf8((directory / L"library.sqlite3").wstring()).c_str(), &db_,
                           SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) databaseError(db_);
        if (sqlite3_busy_timeout(db_, 2000) != SQLITE_OK) databaseError(db_);
        if (sqlite3_create_function_v2(db_, "ts_contains", 2, SQLITE_UTF16 | SQLITE_DETERMINISTIC,
                nullptr, sqliteContains, nullptr, nullptr, nullptr) != SQLITE_OK) databaseError(db_);
        Statement(db_, "PRAGMA foreign_keys=ON").run();
        Statement(db_, "PRAGMA synchronous=FULL").run();
        try { migrateLibrary(db_); }
        catch (const NewerLibrary& reason) {
            if (recovery != ServerRecovery::none) {
                try { recoverServerLibrary(db_, directory / separateLibraryDirectory, recovery); }
                catch (const IncompatibleLibrary& detail) {
                    throw IncompatibleLibrary(std::string(reason.what()) + "\r\n\r\n" + detail.what());
                }
            }
            throw;
        }
        catch (const IncompatibleLibrary&) {
            if (recovery == ServerRecovery::confirmed)
                recoverServerLibrary(db_, directory / separateLibraryDirectory, recovery);
            throw;
        }
        Statement(db_, "PRAGMA journal_mode=WAL").run();
        std::filesystem::create_directories(cache_);
        Statement accounts(db_, "SELECT id FROM servers WHERE configured=1");
        while (accounts.row()) configured_.insert(accounts.integer(0));
        auto budget = setting("rolling_mib");
        budget_ = (budget.empty() ? defaultBudget : std::stoi(budget)) * MiB;
        offline_ = setting("offline_mode") == "1";
        expireLibraries(nowMs());
        reconcile();
        trimUnlocked(0);
    } catch (...) {
        closeDatabase();
        CloseHandle(lockFile_);
        throw;
    }
}

Store::~Store() {
    closeDatabase();
    CloseHandle(lockFile_);
}

void Store::closeDatabase() {
    for (const auto& entry : statements_) sqlite3_finalize(entry.second);
    statements_.clear();
    if (db_) sqlite3_close(db_);
}

Statement Store::prepare(const char* sql) {
    // Only query shapes are keys. All user input is bound separately.
    auto slot = statements_.lower_bound(sql);
    if (slot == statements_.end() || slot->first != sql)
        slot = statements_.emplace_hint(slot, sql, nullptr);
    return Statement(db_, sql, &slot->second);
}

std::string Store::setting(const char* key) {
    auto statement = prepare("SELECT value FROM settings WHERE name=?");
    statement.bind(std::string(key));
    return statement.row() ? statement.text(0) : "";
}

void Store::setSetting(const char* key, const std::string& value) {
    prepare("INSERT INTO settings VALUES(?,?) ON CONFLICT(name) DO UPDATE SET value=excluded.value")
        .bind(std::string(key)).bind(value).run();
}

std::vector<Server> Store::servers() {
    std::scoped_lock lock(mutex_);
    auto statement = prepare("SELECT id,name,url,user,cache_favorites,unmetered_format,unmetered_kbps,"
        "metered_format,metered_kbps,upgrade_favorites,software_type,connection_revision,next_software_check_ms,next_event_check_ms "
        "FROM servers WHERE configured=1 ORDER BY name,id");
    std::vector<Server> result;
    while (statement.row()) {
        result.push_back({statement.integer(0), statement.text(1), statement.text(2), statement.text(3), {},
                          statement.integer(4) != 0,
                          {statement.text(5), static_cast<int>(statement.integer(6))},
                          {statement.text(7), static_cast<int>(statement.integer(8))}, statement.integer(9) != 0,
                          statement.text(10), statement.integer(11), statement.integer(12), statement.integer(13)});
        if (result.back().isNavidrome()) result.back().libraries = loadLibraries(result.back().id);
        result.back().fillMissingName();
    }
    return result;
}

Server Store::loadServer(Id id) {
    auto statement = prepare("SELECT name,url,user,password,cache_favorites,unmetered_format,unmetered_kbps,"
        "metered_format,metered_kbps,upgrade_favorites,software_type,connection_revision,next_software_check_ms,next_event_check_ms "
        "FROM servers WHERE id=? AND configured=1");
    statement.bind(id);
    if (!statement.row()) throw Error("The selected server is unavailable.");
    Server account{id, statement.text(0), statement.text(1), statement.text(2), unprotect(statement.text(3)),
            statement.integer(4) != 0,
            {statement.text(5), static_cast<int>(statement.integer(6))},
            {statement.text(7), static_cast<int>(statement.integer(8))}, statement.integer(9) != 0,
            statement.text(10), statement.integer(11), statement.integer(12), statement.integer(13)};
    account.fillMissingName();
    return account;
}

Server Store::server(Id id) {
    std::scoped_lock lock(mutex_);
    return loadServer(id);
}

bool Store::rememberServerSoftware(const Server& account, const std::string& softwareType) {
    std::scoped_lock lock(mutex_);
    Transaction transaction(db_);
    prepare("UPDATE servers SET software_type=?,connection_revision=connection_revision+1,next_software_check_ms=?,next_event_check_ms=0 "
            "WHERE id=? AND configured=1 AND connection_revision=? AND software_type<>? COLLATE NOCASE")
        .bind(softwareType).bind(nowMs() + metadataRecheckInterval.count())
        .bind(account.id).bind(account.connectionRevision).bind(softwareType).run();
    const bool changed = sqlite3_changes(db_) != 0;
    if (changed) {
        if (!softwareType.empty() && _stricmp(softwareType.c_str(), "navidrome") != 0) {
            prepare("UPDATE servers SET filter_libraries=0 WHERE id=?").bind(account.id).run();
            prepare("DELETE FROM server_libraries WHERE server=?").bind(account.id).run();
        }
        prepare("UPDATE catalog_lists SET checked_at_ms=1,scan='' WHERE server=?").bind(account.id).run();
        prepare("DELETE FROM catalog_album_versions WHERE server=?").bind(account.id).run();
    }
    transaction.commit();
    return changed;
}

void Store::scheduleSoftwareCheck(const Server& account, std::int64_t nextCheckMs) {
    std::scoped_lock lock(mutex_);
    prepare("UPDATE servers SET next_software_check_ms=? WHERE id=? AND configured=1 AND connection_revision=?")
        .bind(nextCheckMs).bind(account.id).bind(account.connectionRevision).run();
}

void Store::scheduleEventCheck(const Server& account, std::int64_t nextCheckMs) {
    std::scoped_lock lock(mutex_);
    prepare("UPDATE servers SET next_event_check_ms=? WHERE id=? AND configured=1 AND connection_revision=?")
        .bind(nextCheckMs).bind(account.id).bind(account.connectionRevision).run();
}

Id Store::saveProfile(const Server& server) {
    auto id = server.id;
    if (!id) {
        if (server.password.empty()) throw Error("Enter a password for the new account.");
        auto existing = prepare("SELECT id,configured FROM servers WHERE url=? AND user=?");
        existing.bind(server.url).bind(server.user);
        if (existing.row()) {
            if (existing.integer(1)) throw Error("This server and username already have a profile.");
            id = existing.integer(0);
        }
    }
    if (!id) {
        prepare("INSERT INTO servers(name,url,user,password,native,cache_favorites) VALUES(?,?,?,?,0,?)")
            .bind(server.name).bind(server.url).bind(server.user).bind(protect(server.password))
            .bind(server.cacheFavorites).run();
        id = sqlite3_last_insert_rowid(db_);
    } else {
        auto saved = prepare("SELECT url FROM servers WHERE id=? AND user=? AND configured=?");
        saved.bind(id).bind(server.user).bind(server.id != 0);
        if (!saved.row() || !sameServerEndpoint(saved.text(0), server.url))
            throw Error("This server profile has changed. Reopen settings and try again.");
        if (saved.text(0) != server.url) {
            auto conflict = prepare("SELECT id FROM servers WHERE url=? AND user=? AND id<>?");
            conflict.bind(server.url).bind(server.user).bind(id);
            if (conflict.row()) throw Error("This address already has a profile for this username. Use Add server to reconnect it.");
            // An HTTP-to-HTTPS upgrade keeps the library, but the new origin must identify itself.
            if (!sameServerEndpoint(saved.text(0), server.url, false))
                prepare("UPDATE servers SET software_type='',next_software_check_ms=0,next_event_check_ms=0,"
                        "connection_revision=connection_revision+1 WHERE id=?").bind(id).run();
        }
        prepare("UPDATE servers SET name=?,cache_favorites=?,configured=1,url=? WHERE id=?")
            .bind(server.name).bind(server.cacheFavorites).bind(server.url).bind(id).run();
        if (!server.password.empty())
            prepare("UPDATE servers SET password=?,connection_revision=connection_revision+1,"
                    "next_software_check_ms=0,next_event_check_ms=0 WHERE id=?")
                .bind(protect(server.password)).bind(id).run();
    }
    prepare("UPDATE servers SET unmetered_format=?,unmetered_kbps=?,metered_format=?,metered_kbps=?,"
        "upgrade_favorites=? WHERE id=?").bind(server.unmetered.format).bind(server.unmetered.kbps)
        .bind(server.metered.format).bind(server.metered.kbps).bind(server.upgradeFavorites).bind(id).run();
    if (!server.cacheFavorites)
        prepare("UPDATE tracks SET favorite=0 WHERE server=? AND favorite=1").bind(id).run();
    return id;
}

bool Store::sharedRoot() {
    std::scoped_lock lock(mutex_);
    return setting("show_shared_root") == "1";
}

// The library root has scope zero. Server IDs survive renames and tree rebuilds.
static std::string branchVisitKey(Id server, const std::string& library) {
    return "navigation_branch_visited_" + std::to_string(server) + (library.empty() ? "" : "_" + library);
}

bool Store::hasVisitedBranch(Id server, const std::string& library) {
    std::scoped_lock lock(mutex_);
    return setting(branchVisitKey(server, library).c_str()) == "1";
}

void Store::rememberBranchVisit(Id server, const std::string& library) {
    std::scoped_lock lock(mutex_);
    setSetting(branchVisitKey(server, library).c_str(), "1");
}

void Store::saveProfiles(std::vector<Server>& profiles, int rollingMiB, bool sharedRoot,
                         const std::vector<Id>& removed, const LibraryPreferences* library) {
    std::scoped_lock lock(mutex_);
    Transaction transaction(db_);
    auto configured = configured_;
    for (Id id : removed) {
        prepare("UPDATE servers SET configured=0,password='',software_type='',next_software_check_ms=0,next_event_check_ms=0,"
                "connection_revision=connection_revision+1 WHERE id=?").bind(id).run();
        configured.erase(id);
    }
    std::vector<Id> ids;
    for (const auto& profile : profiles) {
        ids.push_back(saveProfile(profile));
        configured.insert(ids.back());
    }
    setSetting("show_shared_root", sharedRoot ? "1" : "0");
    setSetting("rolling_mib", std::to_string(rollingMiB));
    if (library) {
        setSetting("input_layout", library->inputLayout);
        setSetting("cover_size_px", std::to_string(library->coverSize));
        setSetting("offline_mode", library->offline ? "1" : "0");
        for (int i = 0; i <= static_cast<int>(BrowseKind::radio); ++i) {
            const auto kind = static_cast<BrowseKind>(i);
            auto layout = library->views.find(kind);
            auto order = library->orders.find(kind);
            setSetting(("library_view_" + std::to_string(i)).c_str(), layout == library->views.end() ? "" : encodeSortTags(layout->second));
            setSetting(("browse_order_" + std::to_string(i)).c_str(), order == library->orders.end() ? "" : order->second);
        }
    }
    transaction.commit();
    if (library) {
        offline_ = library->offline;
        if (!offline_) retryConnection_.clear();
    }
    configured_.swap(configured);
    for (Id id : removed) retryConnection_.erase(id);
    budget_ = rollingMiB * MiB;
    for (size_t i = 0; i < ids.size(); ++i) profiles[i].id = ids[i];
}

LibraryPreferences Store::libraryPreferences() {
    LibraryPreferences preferences;
    preferences.offline = offlineMode();
    preferences.coverSize = coverSize();
    preferences.inputLayout = inputLayout();
    for (int i = 0; i <= static_cast<int>(BrowseKind::radio); ++i) {
        const auto kind = static_cast<BrowseKind>(i);
        auto view = viewSettings(kind);
        if (!view.empty()) preferences.views.emplace(kind, std::move(view));
        auto order = browseOrder(kind);
        if (!order.empty()) preferences.orders.emplace(kind, std::move(order));
    }
    return preferences;
}

int Store::rollingMiB() {
    std::scoped_lock lock(mutex_);
    return static_cast<int>(budget_ / MiB);
}

std::string Store::playbackSecret() {
    std::scoped_lock lock(mutex_);
    return setting("playback_secret");
}

int Store::playbackPort() {
    std::scoped_lock lock(mutex_);
    auto port = setting("playback_port");
    return port.empty() ? 0 : std::stoi(port);
}

bool Store::textCatalog() {
    std::scoped_lock lock(mutex_);
    return setting("text_catalog") == "1";
}

SortTags Store::viewSettings(BrowseKind kind) {
    std::scoped_lock lock(mutex_);
    return decodeSortTags(setting(("library_view_" + std::to_string(static_cast<int>(kind))).c_str()));
}

void Store::saveViewSettings(BrowseKind kind, const SortTags& values) {
    std::scoped_lock lock(mutex_);
    setSetting(("library_view_" + std::to_string(static_cast<int>(kind))).c_str(), encodeSortTags(values));
}

std::string Store::inputLayout() {
    std::scoped_lock lock(mutex_);
    auto layout = setting("input_layout");
    return layout.empty() ? "automatic" : layout;
}

void Store::saveInputLayout(const std::string& layout) {
    std::scoped_lock lock(mutex_);
    setSetting("input_layout", layout);
}

int Store::coverSize() {
    std::scoped_lock lock(mutex_);
    auto size = prepare("SELECT value FROM settings WHERE name='cover_size_px'");
    if (!size.row()) return 0;
    const auto pixels = size.integer(0);
    return pixels >= 100 && pixels <= 600 ? static_cast<int>(pixels) : 0;
}

void Store::saveCoverSize(int size) {
    std::scoped_lock lock(mutex_);
    setSetting("cover_size_px", std::to_string(size));
}

bool Store::offlineMode() {
    std::scoped_lock lock(mutex_);
    return offline_;
}

std::string Store::browseOrder(BrowseKind kind) {
    std::scoped_lock lock(mutex_);
    return setting(("browse_order_" + std::to_string(static_cast<int>(kind))).c_str());
}

void Store::saveBrowseOrder(BrowseKind kind, const std::string& value) {
    std::scoped_lock lock(mutex_);
    setSetting(("browse_order_" + std::to_string(static_cast<int>(kind))).c_str(), value);
}

void Store::setOfflineMode(bool offline) {
    std::scoped_lock lock(mutex_);
    setSetting("offline_mode", offline ? "1" : "0");
    offline_ = offline;
    if (!offline) retryConnection_.clear();
}

bool Store::networkAvailable(Id server) {
    std::scoped_lock lock(mutex_);
    return !offline_ && configured_.count(server) && retryConnection_.count(server) == 0;
}

bool Store::connectionRetryDue(Id server) {
    std::scoped_lock lock(mutex_);
    auto retry = retryConnection_.find(server);
    return !offline_ && retry != retryConnection_.end() && retry->second <= std::chrono::steady_clock::now();
}

void Store::connectionFailed(Id server) {
    std::scoped_lock lock(mutex_);
    retryConnection_[server] = std::chrono::steady_clock::now() + std::chrono::seconds(15);
}

void Store::connectionRestored(Id server) {
    std::scoped_lock lock(mutex_);
    retryConnection_.erase(server);
}

Track Store::loadTrack(Id key, bool configuredOnly) {
    auto sql = std::string("SELECT ") + trackColumns + (configuredOnly ? " FROM accessible_tracks" : " FROM numbered_tracks") + " WHERE key=?";
    auto statement = prepare(sql.c_str());
    statement.bind(key);
    if (!statement.row() || (configuredOnly && !configured_.count(statement.integer(1)))) return {};
    return getTrack(statement);
}

Track Store::track(Id key) {
    std::scoped_lock lock(mutex_);
    return loadTrack(key, true);
}

void Store::rememberUnlocked(std::vector<Track>& tracks) {
    for (auto& track : tracks) {
        auto published = prepare("SELECT track_key FROM catalog WHERE server=? AND parent_kind=?"
            " AND parent_id='' AND kind=? AND id=? AND slot=0 AND track_key<>0");
        published.bind(track.server).bind(static_cast<int>(BrowseKind::tracks))
            .bind(static_cast<int>(BrowseKind::song)).bind(track.id);
        if (published.row()) { track = loadTrack(published.integer(0)); continue; }
        prepare("INSERT INTO tracks(key,server,remote_id,title,artist,album,suffix,mime,duration_seconds,"
            "cover_id,album_id,artist_id,album_artist_id,album_artist,genre,disc_number,track_number,year,sort_tags)"
            " VALUES((SELECT key FROM next_track_key),?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) ON CONFLICT(server,remote_id) DO UPDATE SET"
            " title=coalesce(nullif(excluded.title,''),tracks.title),"
            "artist=coalesce(nullif(excluded.artist,''),tracks.artist),"
            "album=coalesce(nullif(excluded.album,''),tracks.album),"
            "suffix=CASE WHEN tracks.bytes>0 AND tracks.cached_format='' THEN tracks.suffix ELSE coalesce(nullif(excluded.suffix,''),tracks.suffix) END,"
            "duration_seconds=coalesce(nullif(excluded.duration_seconds,0),tracks.duration_seconds),"
            "cover_id=coalesce(nullif(excluded.cover_id,''),tracks.cover_id),"
            "album_id=coalesce(nullif(excluded.album_id,''),tracks.album_id),"
            "artist_id=coalesce(nullif(excluded.artist_id,''),tracks.artist_id),"
            "album_artist_id=coalesce(nullif(excluded.album_artist_id,''),tracks.album_artist_id),"
            "album_artist=coalesce(nullif(excluded.album_artist,''),tracks.album_artist),"
            "genre=coalesce(nullif(excluded.genre,''),tracks.genre),"
            "disc_number=coalesce(nullif(excluded.disc_number,0),tracks.disc_number),"
            "track_number=coalesce(nullif(excluded.track_number,0),tracks.track_number),"
            "year=coalesce(nullif(excluded.year,0),tracks.year),"
            "sort_tags=coalesce(nullif(excluded.sort_tags,''),tracks.sort_tags),"
            "mime=CASE WHEN tracks.bytes>0 AND tracks.cached_format='' THEN tracks.mime ELSE coalesce(nullif(excluded.mime,''),tracks.mime) END")
            .bind(track.server).bind(track.id).bind(track.title).bind(track.artist)
            .bind(track.album).bind(track.suffix).bind(track.mime).bind(track.duration)
            .bind(track.coverId).bind(track.albumId).bind(track.artistId).bind(track.albumArtistId)
            .bind(track.albumArtist).bind(track.genre).bind(track.discNumber).bind(track.trackNumber)
            .bind(track.year).bind(encodeMediaMetadata(track.metadata)).run();
        static const auto sql = std::string("SELECT ") + trackColumns + " FROM numbered_tracks WHERE server=? AND remote_id=?";
        auto statement = prepare(sql.c_str());
        statement.bind(track.server).bind(track.id);
        if (statement.row()) track = getTrack(statement);
    }
}

void Store::rememberPage(Id server, const BrowseLocation& location, bool unfiltered, int offset,
                         BrowsePage& page) {
    std::scoped_lock lock(mutex_);
    if (!configured_.count(server)) return;
    Transaction transaction(db_);
    rememberUnlocked(page.relatedTracks);
    rememberUnlocked(page.tracks);
    if (location.kind != BrowseKind::tracks) rememberCatalog(server, location, unfiltered, offset, page);
    if (location.kind == BrowseKind::albumTracks && unfiltered && !offset && !page.more) {
        refreshAlbumNumbering(db_, server, &location.id);
        for (auto& track : page.tracks)
            if (track.trackNumber >= 101 && track.trackNumber <= 999) track = loadTrack(track.key);
    }
    transaction.commit();
}

void Store::rememberCatalog(Id server, const BrowseLocation& location, bool unfiltered, int offset,
                            const BrowsePage& page) {
    auto parent = static_cast<int>(location.kind);
    auto published = prepare("SELECT 1 FROM catalog_lists WHERE server=? AND parent_kind=? AND parent_id=?");
    published.bind(server).bind(parent).bind(location.id);
    if (published.row()) return;
    if (unfiltered && offset == 0 && !page.more)
        prepare("DELETE FROM catalog WHERE server=? AND parent_kind=? AND parent_id=?")
            .bind(server).bind(parent).bind(location.id).run();
    auto save = [&](const LibraryItem& item, Id slot, Id key) {
        prepare("INSERT INTO catalog(server,parent_kind,parent_id,kind,id,slot,title,subtitle,cover_id,track_key,sort_tags)"
            " VALUES(?,?,?,?,?,?,?,?,?,?,?)"
            " ON CONFLICT(server,parent_kind,parent_id,kind,id,slot) DO UPDATE SET"
            " title=excluded.title,subtitle=excluded.subtitle,"
            "cover_id=coalesce(nullif(excluded.cover_id,''),catalog.cover_id),track_key=excluded.track_key,"
            "sort_tags=coalesce(nullif(excluded.sort_tags,''),catalog.sort_tags)")
            .bind(server).bind(parent).bind(location.id).bind(static_cast<int>(item.target.kind))
            .bind(item.target.id).bind(slot).bind(item.target.title).bind(item.subtitle).bind(item.coverId)
            .bind(key).bind(encodeMediaMetadata(item.metadata)).run();
    };
    auto saveTotals = [&](BrowseKind kind, const std::string& id, int songs, std::int64_t duration) {
        if (songs < 0 && duration <= 0) return;
        prepare("INSERT INTO catalog_totals VALUES(?,?,?,?,?) ON CONFLICT(server,kind,id) DO UPDATE SET"
            " songs=CASE WHEN excluded.songs>=0 THEN excluded.songs ELSE catalog_totals.songs END,"
            " duration_seconds=CASE WHEN excluded.songs=0 OR excluded.duration_seconds>0 THEN excluded.duration_seconds"
            " ELSE catalog_totals.duration_seconds END").bind(server).bind(static_cast<int>(kind)).bind(id)
            .bind(songs).bind(duration).run();
    };
    for (const auto& item : page.items) {
        save(item, 0, 0);
        saveTotals(item.target.kind, item.target.id, item.songCount, item.duration);
    }
    if (unfiltered && !offset && !page.more &&
        (location.kind == BrowseKind::albumTracks || location.kind == BrowseKind::playlistTracks)) {
        std::int64_t duration = 0;
        for (const auto& track : page.tracks) {
            if (track.duration <= 0) { duration = 0; break; }
            duration += track.duration;
        }
        saveTotals(location.kind, location.id, static_cast<int>(page.tracks.size()), duration);
        if (location.kind == BrowseKind::albumTracks)
            for (const auto& track : page.tracks)
                save({{BrowseKind::song, track.id, track.title}, track.artist, track.coverId}, 0, track.key);
    }
    if (location.kind == BrowseKind::playlistTracks) {
        Id position = offset;
        for (const auto& track : page.tracks)
            save({{BrowseKind::song, track.id, track.title}, track.artist, track.coverId}, position++, track.key);
    }
}

namespace {
template<class Prepare>
bool hasList(Prepare prepare, Id server, const BrowseLocation& location) {
    auto check = prepare("SELECT 1 FROM catalog_lists WHERE server=? AND parent_kind=? AND parent_id=?");
    check.bind(server).bind(static_cast<int>(location.kind)).bind(location.id);
    return check.row();
}

template<class Prepare>
BrowsePage readPage(Prepare prepare, Id server, const BrowseLocation& location, const std::string& query,
                    int offset, int limit, CustomTagFields* customTags = nullptr) {
    const auto kind = location.kind;
    const auto filter = wide(query);
    BrowsePage result;
    auto policy = prepare("SELECT filter_libraries,EXISTS(SELECT 1 FROM server_libraries"
        " WHERE server=?1 AND lost_at_ms=0 AND (?2='' OR library_id=?2)) FROM servers WHERE id=?1");
    policy.bind(server).bind(location.library);
    if (!policy.row()) return result;
    const bool scoped = !location.library.empty() || policy.integer(0);
    if (scoped && !policy.integer(1)) return result;
    if (customTags) {
        // Read field names and rows from the same snapshot with the same library grants.
        auto collect = [&](std::string from, const char* albumColumn, std::set<std::string>& names) {
            if (scoped) from += std::string(" AND ") + albumColumn +
                " IN (SELECT album_id FROM accessible_albums WHERE server=?1 AND (?2='' OR library_id=?2))";
            const auto sql = "SELECT DISTINCT value FROM (SELECT DISTINCT tag_names FROM " + from + "),json_each(tag_names)";
            auto fields = prepare(sql.c_str());
            fields.bind(server);
            if (scoped) fields.bind(location.library);
            while (fields.row()) names.insert(fields.text(0));
        };
        collect("tracks WHERE server=?1 AND tag_names IS NOT NULL", "album_id", customTags->tracks);
        collect("catalog WHERE server=?1 AND tag_names IS NOT NULL AND kind=" +
                std::to_string(static_cast<int>(BrowseKind::albumTracks)), "id", customTags->albums);
    }
    const auto trackSource = scoped ? "accessible_tracks" : "numbered_tracks";
    const auto libraryFilter = location.library.empty() ? "" : " AND library_id=?";
    const bool fromSongs = (kind == BrowseKind::albumTracks || kind == BrowseKind::song) &&
        !localLocation(location) && hasList(prepare, server, {BrowseKind::tracks, {}, {}});
    const bool complete = hasList(prepare, server, location);
    if (trackView(kind)) {
        const bool playlist = kind == BrowseKind::playlistTracks;
        bool membership = playlist || fromSongs || (complete && kind != BrowseKind::offline);
        if (!membership && kind == BrowseKind::albumTracks) {
            auto saved = prepare("SELECT 1 FROM catalog WHERE server=? AND parent_kind=? AND parent_id=? AND kind=? LIMIT 1");
            membership = saved.bind(server).bind(static_cast<int>(kind)).bind(location.id)
                .bind(static_cast<int>(BrowseKind::song)).row();
        }
        auto sql = std::string("SELECT ") + trackColumns + " FROM " + trackSource;
        if (membership) sql += " JOIN (SELECT track_key,slot FROM catalog WHERE server=? AND parent_kind=?"
            " AND parent_id=?) AS membership ON track_key=key";
        sql += std::string(" WHERE server=?") + libraryFilter;
        if (kind == BrowseKind::offline) sql += " AND (bytes>0 OR pinned=1 OR favorite=1)";
        if (kind == BrowseKind::song) sql += " AND remote_id=?";
        if (kind == BrowseKind::albumTracks)
            sql += fromSongs ? " AND album_id=?" : localLocation(location) ?
                " AND album_id='' AND album||char(31)||coalesce(nullif(album_artist,''),artist)=?" :
                " AND (album_id=? OR (album_id='' AND album=?))";
        const auto phrase = trigramPhrase(query);
        if (!phrase.empty()) {
            sql += " AND key IN (SELECT rowid FROM track_search(?) UNION ALL SELECT key FROM tracks"
                   " WHERE server=? AND (";
            sql += linguisticRows;
            sql += "))";
        }
        if (!query.empty()) sql += " AND (ts_contains(title,:needle) OR ts_contains(artist,:needle)"
                                   " OR ts_contains(album,:needle))";
        if (playlist) sql += " ORDER BY slot";
        else if (kind == BrowseKind::albumTracks)
            sql += " ORDER BY max(1,CASE WHEN disc_in_track THEN track_number/100 ELSE disc_number END),(track_number<=0),"
                   "coalesce(substr(json_extract(nullif(sort_tags,''),'$.vinylPosition'),1,1),'') COLLATE NOCASE,"
                   "CASE WHEN disc_in_track THEN track_number%100 ELSE track_number END,title COLLATE NOCASE,key";
        else sql += " ORDER BY artist COLLATE NOCASE,album COLLATE NOCASE,title COLLATE NOCASE,key";
        sql += " LIMIT ? OFFSET ?";
        auto entries = prepare(sql.c_str());
        if (membership) entries.bind(server).bind(static_cast<int>(fromSongs ? BrowseKind::tracks : kind))
            .bind(fromSongs ? std::string{} : location.id);
        entries.bind(server);
        if (!location.library.empty()) entries.bind(location.library);
        if (kind == BrowseKind::song || kind == BrowseKind::albumTracks)
            entries.bind(localLocation(location) ? location.id.substr(1) : location.id);
        if (kind == BrowseKind::albumTracks && !localLocation(location) && !fromSongs) entries.bind(location.title);
        if (!phrase.empty()) entries.bind(phrase).bind(server);
        if (!query.empty()) entries.bind(query);
        entries.bind(static_cast<Id>(limit) + 1).bind(offset);
        while (entries.row()) {
            if (result.tracks.size() == static_cast<size_t>(limit)) { result.more = true; break; }
            result.tracks.push_back(getTrack(entries));
        }
    } else {
        std::set<std::pair<BrowseKind, std::string>> seen;
        // Folder and favorite rows can come from OpenSubsonic while the native catalog owns their tags.
        auto songTags = prepare("SELECT CASE WHEN tag_names IS NOT NULL THEN sort_tags END"
                                " FROM tracks WHERE server=? AND remote_id=?");
        auto albumTags = prepare("SELECT CASE WHEN tag_names IS NOT NULL THEN sort_tags END"
                                 " FROM catalog WHERE server=? AND id=? AND parent_kind=? AND parent_id='' AND kind=? AND slot=0");
        auto addItem = [&](LibraryItem item) {
            if ((!matches(item.target.title, filter) && !matches(item.subtitle, filter)) ||
                !seen.emplace(item.target.kind, item.target.id).second) return;
            item.target.library = location.library;
            item.target.server = server;
            if (offset > 0) --offset;
            else if (result.items.size() == static_cast<size_t>(limit)) result.more = true;
            else {
                const bool song = item.target.kind == BrowseKind::song;
                if (song || (item.target.kind == BrowseKind::albumTracks && kind != BrowseKind::albums)) {
                    auto& metadata = song ? songTags : albumTags;
                    metadata.bind(server).bind(item.target.id);
                    if (!song) metadata.bind(static_cast<int>(BrowseKind::albums)).bind(static_cast<int>(BrowseKind::albumTracks));
                    if (metadata.row()) item.metadata.customTags = decodeMediaMetadata(metadata.text(0)).customTags;
                    metadata.rewind();
                }
                result.items.push_back(std::move(item));
            }
        };
        auto sql = std::string("SELECT kind,id,title,subtitle,cover_id,coalesce(songs,-1),coalesce(duration_seconds,0),sort_tags"
            " FROM catalog LEFT JOIN catalog_totals USING(server,kind,id) WHERE server=? AND ");
        const bool allKnownAlbums = kind == BrowseKind::albums && !complete;
        if (allKnownAlbums) sql += "kind=?";
        else sql += "parent_kind=? AND parent_id=?";
        if (scoped && kind != BrowseKind::playlists) {
            // Playlists belong to the account. Their tracks use the same library filter as Tracks.
            if (kind == BrowseKind::albums || kind == BrowseKind::artistAlbums || kind == BrowseKind::genreAlbums)
                sql += " AND id IN (SELECT album_id FROM accessible_albums WHERE server=?";
            else if (kind == BrowseKind::artists || kind == BrowseKind::albumArtists) {
                sql += " AND id IN (SELECT id FROM library_artists WHERE server=?";
                if (kind == BrowseKind::albumArtists) sql += " AND album_artist";
            } else if (kind == BrowseKind::folders)
                sql += " AND id IN (SELECT library_id FROM server_libraries WHERE lost_at_ms=0 AND server=?";
            else {
                sql += " AND (kind,id) IN (SELECT kind,id FROM library_items WHERE server=?";
                if (kind == BrowseKind::genres) sql += " AND kind=9";
            }
            sql += libraryFilter;
            sql += ")";
        }
        sql += " ORDER BY title COLLATE NOCASE,id,cover_id DESC";
        auto entries = prepare(sql.c_str());
        entries.bind(server).bind(static_cast<int>(allKnownAlbums ? BrowseKind::albumTracks : kind));
        if (!allKnownAlbums) entries.bind(location.id);
        if (scoped && kind != BrowseKind::playlists) {
            entries.bind(server);
            if (!location.library.empty()) entries.bind(location.library);
        }
        std::set<std::pair<std::string, std::string>> names;
        while (!result.more && entries.row()) {
            names.emplace(entries.text(2), entries.text(3));
            addItem({{static_cast<BrowseKind>(entries.integer(0)), entries.text(1), entries.text(2)},
                entries.text(3), entries.text(4), static_cast<int>(entries.integer(5)),
                entries.integer(6), decodeMediaMetadata(entries.text(7))});
        }
        if (complete || result.more) return result;
        if (kind == BrowseKind::genres) {
            auto genres = prepare((std::string("SELECT DISTINCT genre FROM ") + trackSource +
                " WHERE server=? AND genre<>''" + libraryFilter + " ORDER BY genre").c_str());
            genres.bind(server);
            if (!location.library.empty()) genres.bind(location.library);
            while (!result.more && genres.row())
                addItem({{BrowseKind::genreAlbums, genres.text(0), genres.text(0)}, {}, {}});
        }
        if (kind == BrowseKind::artists || kind == BrowseKind::albumArtists) {
            const char* name = kind == BrowseKind::artists ? "artist" : "coalesce(nullif(album_artist,''),artist)";
            const char* id = kind == BrowseKind::artists ? "artist_id" :
                "coalesce(nullif(album_artist_id,''),CASE WHEN album_artist='' OR album_artist=artist THEN artist_id ELSE '' END)";
            auto artistSql = std::string("SELECT ") + id + "," + name +
                " FROM " + trackSource + " WHERE server=?" + libraryFilter + " GROUP BY 1,2 ORDER BY 2 COLLATE NOCASE,1 DESC";
            auto artists = prepare(artistSql.c_str());
            artists.bind(server);
            if (!location.library.empty()) artists.bind(location.library);
            std::set<std::string> represented;
            for (const auto& namePair : names) represented.insert(namePair.first);
            while (!result.more && artists.row()) {
                auto artist = artists.text(1);
                auto artistId = artists.text(0);
                if (artist.empty() || (artistId.empty() && represented.count(artist))) continue;
                represented.insert(artist);
                if (artistId.empty()) artistId = '\x1f' + artist;
                addItem({{BrowseKind::artistAlbums, std::move(artistId), std::move(artist)}, {}, {}});
            }
        }
        if (kind == BrowseKind::albums || kind == BrowseKind::genreAlbums || kind == BrowseKind::artistAlbums) {
            auto albumSql = std::string("SELECT album_id,min(album),coalesce(min(nullif(album_artist,'')),"
                "CASE WHEN count(DISTINCT nullif(artist,''))>1 THEN 'Various Artists' ELSE max(artist) END),"
                "max(cover_id),count(*),CASE WHEN min(duration_seconds)>0 THEN sum(duration_seconds) ELSE 0 END"
                " FROM ") + trackSource + " WHERE server=? AND album<>''" + libraryFilter;
            const bool indexed = hasList(prepare, server, {BrowseKind::tracks, {}, {}});
            if (indexed) albumSql += " AND key IN (SELECT track_key FROM catalog WHERE server=? AND parent_kind=? AND parent_id='')";
            if (kind == BrowseKind::genreAlbums) albumSql += " AND genre=?";
            if (kind == BrowseKind::artistAlbums) albumSql += localLocation(location) ?
                " AND (artist=? OR album_artist=?)" : " AND (artist_id=? OR album_artist_id=?"
                " OR (artist_id='' AND artist=?) OR (album_artist_id='' AND album_artist=?))";
            albumSql += " GROUP BY album_id,CASE WHEN album_id='' THEN album ELSE '' END,"
                "CASE WHEN album_id='' THEN coalesce(nullif(album_artist,''),artist)"
                " ELSE '' END ORDER BY 2 COLLATE NOCASE,1 DESC";
            auto albums = prepare(albumSql.c_str());
            albums.bind(server);
            if (!location.library.empty()) albums.bind(location.library);
            if (indexed) albums.bind(server).bind(static_cast<int>(BrowseKind::tracks));
            if (kind == BrowseKind::genreAlbums) albums.bind(location.id);
            if (kind == BrowseKind::artistAlbums) {
                const auto id = localLocation(location) ? location.id.substr(1) : location.id;
                albums.bind(id).bind(id);
                if (!localLocation(location)) albums.bind(location.title).bind(location.title);
            }
            while (!result.more && albums.row()) {
                auto album = albums.text(1);
                auto albumArtist = albums.text(2);
                auto albumId = albums.text(0);
                if (albumId.empty() && names.count({album, albumArtist})) continue;
                names.emplace(album, albumArtist);
                albumId = albumLocationId(albumId, album, albumArtist);
                addItem({{BrowseKind::albumTracks, std::move(albumId), std::move(album)},
                    std::move(albumArtist), albums.text(3), static_cast<int>(albums.integer(4)),
                    albums.integer(5)});
            }
        }
    }
    return result;
}
} // namespace

bool Store::hasBrowseList(Id server, const BrowseLocation& location) {
    std::scoped_lock lock(mutex_);
    auto statement = [this](const char* sql) { return prepare(sql); };
    return hasList(statement, server, location) ||
        ((location.kind == BrowseKind::albumTracks || location.kind == BrowseKind::song) &&
         !localLocation(location) && hasList(statement, server, {BrowseKind::tracks, {}, {}}));
}

bool Store::playlistRefreshOnAccess(Id server, const BrowseLocation& location) {
    if (location.kind != BrowseKind::playlistTracks) return false;
    std::scoped_lock lock(mutex_);
    // Older caches and Subsonic-only connections may lack the native playlist type.
    auto check = prepare("SELECT coalesce(json_extract(nullif(c.sort_tags,''),'$.smartPlaylist'),"
        " s.software_type='navidrome' COLLATE NOCASE) FROM servers s LEFT JOIN catalog c"
        " ON c.server=s.id AND c.parent_kind=? AND c.parent_id='' AND c.kind=? AND c.id=? AND c.slot=0"
        " WHERE s.id=? AND s.configured=1");
    check.bind(static_cast<int>(BrowseKind::playlists)).bind(static_cast<int>(location.kind)).bind(location.id).bind(server);
    return check.row() && check.integer(0) != 0;
}

BrowsePage Store::cachedPage(Id server, const BrowseLocation& location, const std::string& query, int offset) {
    std::scoped_lock lock(mutex_);
    if (!configured_.count(server)) return {};
    return readPage([this](const char* sql) { return prepare(sql); }, server, location, query, offset, pageSize);
}

BrowsePage Store::browseList(Id server, const BrowseLocation& location, const std::string& query,
                            bool* serverHasDiscNumbers, CustomTagFields* customTags) {
    // A large projection gets one consistent WAL snapshot without holding the playback store's mutex.
    sqlite3* reader = nullptr;
    const int status = sqlite3_open_v2(utf8(databasePath().wstring()).c_str(), &reader, SQLITE_OPEN_READONLY, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> close(reader, sqlite3_close);
    if (status != SQLITE_OK) databaseError(reader);
    sqlite3_busy_timeout(reader, 5000);
    if (sqlite3_create_function_v2(reader, "ts_contains", 2, SQLITE_UTF16 | SQLITE_DETERMINISTIC,
            nullptr, sqliteContains, nullptr, nullptr, nullptr) != SQLITE_OK) databaseError(reader);
    Statement(reader, "BEGIN").run();
    Statement account(reader, "SELECT filter_libraries FROM servers WHERE id=? AND configured=1");
    account.bind(server);
    if (serverHasDiscNumbers) *serverHasDiscNumbers = false;
    if (!account.row()) return {};
    if (serverHasDiscNumbers && location.library.empty() && !account.integer(0)) {
        Statement disc(reader, "SELECT 1 FROM tracks WHERE server=?1 AND disc_number>0"
                               " UNION ALL SELECT 1 FROM albums_starting_at_101 WHERE server=?1 LIMIT 1");
        *serverHasDiscNumbers = disc.bind(server).row();
    } else if (serverHasDiscNumbers) {
        Statement disc(reader, "SELECT 1 FROM accessible_tracks WHERE server=? AND (disc_number>0 OR disc_in_track)"
                               " AND (?2='' OR library_id=?2) LIMIT 1");
        *serverHasDiscNumbers = disc.bind(server).bind(location.library).row();
    }
    return readPage([reader](const char* sql) { return Statement(reader, sql); }, server, location, query, 0, INT_MAX, customTags);
}

std::string Store::albumCover(Id server, const std::string& albumId) {
    if (albumId.empty()) return {};
    std::scoped_lock lock(mutex_);
    auto cover = prepare("SELECT cover_id FROM catalog WHERE server=? AND kind=? AND id=?"
        " AND cover_id<>'' LIMIT 1");
    cover.bind(server).bind(static_cast<int>(BrowseKind::albumTracks)).bind(albumId);
    return cover.row() ? cover.text(0) : "";
}

std::string artworkKey(const LibraryItem& item) {
    // Older artist entries contain a representative album, even when a portrait was available.
    if (item.target.kind == BrowseKind::artistAlbums) return "artist-photo:" + item.target.id + ":" + item.coverId;
    if (!item.coverId.empty()) return "cover:" + item.coverId;
    return std::to_string(static_cast<int>(item.target.kind)) + ":" + item.target.id;
}

CachedArtwork Store::artwork(Id server, const LibraryItem& item) {
    std::scoped_lock lock(mutex_);
    auto key = artworkKey(item);
    auto artwork = prepare("SELECT data,requested_max_edge_px,cached_longest_edge_px,next_check_ms FROM artwork WHERE server=? AND cover_key=?");
    artwork.bind(server).bind(key);
    if (!artwork.row()) return {};
    CachedArtwork cached{artwork.blob(0), static_cast<int>(artwork.integer(1)), static_cast<int>(artwork.integer(2)), artwork.integer(3)};
    prepare("UPDATE artwork SET last_used_at_ms=? WHERE server=? AND cover_key=?")
        .bind(nowMs()).bind(server).bind(key).run();
    return cached;
}

void Store::discardArtwork(Id server, const LibraryItem& item) {
    std::scoped_lock lock(mutex_);
    prepare("DELETE FROM artwork WHERE server=? AND cover_key=?").bind(server).bind(artworkKey(item)).run();
}

void Store::activeCover(Id key) {
    std::scoped_lock lock(mutex_);
    activeCover_ = key;
}

Track Store::activeCoverTrack() {
    std::scoped_lock lock(mutex_);
    return activeCover_ ? loadTrack(activeCover_, true) : Track{};
}

// WACUP can look for folder art as soon as a marker enters the playlist.
// Keep these native-readable copies bounded independently of the database blobs.
bool Store::stageCover(const Track& track, const LibraryItem& song, const LibraryItem& album) {
    std::scoped_lock lock(mutex_);
    auto directory = cache_.parent_path() / L"items" / std::to_wstring(track.key);
    std::error_code ec;
    if (!std::filesystem::is_directory(directory, ec)) return false;
    const auto primary = artworkKey(song);
    auto match = prepare("SELECT cover_key,length(data) FROM artwork WHERE server=? AND cover_key IN (?,?)"
                         " ORDER BY cover_key=? DESC LIMIT 1");
    match.bind(track.server).bind(primary).bind(album.target.id.empty() ? primary : artworkKey(album)).bind(primary);
    if (!match.row()) return false;
    const auto key = match.text(0);
    const auto bytes = match.integer(1);
    auto pathFor = [&](Id id, const std::string& ext) {
        return cache_.parent_path() / L"items" / std::to_wstring(id) / (L"cover." + wide(ext));
    };
    auto validExt = [](const std::string& ext) {
        return ext == "jpg" || ext == "png" || ext == "gif" || ext == "bmp" || ext == "webp";
    };
    std::string oldExt;
    {
        auto old = prepare("SELECT cover_key,ext,bytes,last_used_at_ms FROM playlist_covers WHERE track=?");
        old.bind(track.key);
        if (old.row()) {
            oldExt = old.text(1);
            if (!validExt(oldExt)) oldExt.clear();
            if (!oldExt.empty() && old.text(0) == key && old.integer(2) == bytes &&
                std::filesystem::file_size(pathFor(track.key, oldExt), ec) == static_cast<uintmax_t>(bytes) && !ec) {
                // Avoid journaling on every metadata query during playback.
                if (old.integer(3) < nowMs() - 60000)
                    prepare("UPDATE playlist_covers SET last_used_at_ms=? WHERE track=?")
                        .bind(nowMs()).bind(track.key).run();
                return false;
            }
        }
    }
    auto payload = prepare("SELECT data FROM artwork WHERE server=? AND cover_key=?");
    payload.bind(track.server).bind(key);
    if (!payload.row()) return false;
    auto data = payload.blob(0);
    auto ext = artworkExtension(data);
    if (!ext) return false;
    auto path = directory / (std::wstring(L"cover.") + ext);
    auto tmp = directory / L"cover.tmp";
    std::ofstream output(tmp, std::ios::binary | std::ios::trunc);
    output.write(data.data(), data.size());
    output.close();
    if (!output || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (!oldExt.empty() && wide(oldExt) != ext) DeleteFileW(pathFor(track.key, oldExt).c_str());
    Transaction transaction(db_);
    prepare("INSERT OR REPLACE INTO playlist_covers VALUES(?,?,?,?,?)")
        .bind(track.key).bind(key).bind(utf8(ext)).bind(bytes).bind(nowMs()).run();

    auto overflow = prepare("SELECT track,ext FROM (SELECT track,ext,"
        "sum(bytes) OVER (ORDER BY (track=? OR track=?) DESC,last_used_at_ms DESC,track) AS total "
        "FROM playlist_covers) WHERE total>?");
    overflow.bind(activeCover_).bind(track.key).bind(24 * MiB);
    std::vector<std::pair<Id, std::string>> evict;
    while (overflow.row()) evict.emplace_back(overflow.integer(0), overflow.text(1));
    for (const auto& [id, extension] : evict) {
        if (validExt(extension)) {
            auto old = pathFor(id, extension);
            DeleteFileW((old.parent_path() / L"cover.tmp").c_str());
            if (!DeleteFileW(old.c_str())) {
                const auto error = GetLastError();
                if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) continue;
            }
        }
        prepare("DELETE FROM playlist_covers WHERE track=?").bind(id).run();
    }
    transaction.commit();
    return true;
}

void Store::recordCachedCoverEdge(Id server, const LibraryItem& item, int requestedMaxEdgePx, int cachedLongestEdgePx) {
    std::scoped_lock lock(mutex_);
    prepare("UPDATE artwork SET cached_longest_edge_px=? WHERE server=? AND cover_key=? AND requested_max_edge_px=? AND cached_longest_edge_px=0")
        .bind(cachedLongestEdgePx).bind(server).bind(artworkKey(item)).bind(requestedMaxEdgePx).run();
}

std::optional<CoverRecheck> Store::claimCoverRecheck(const Server& account, const LibraryItem& item) {
    std::scoped_lock lock(mutex_);
    const auto now = nowMs();
    const auto retryAt = now + metadataRetryInterval.count();
    auto claim = prepare("UPDATE artwork SET next_check_ms=? WHERE server=? AND cover_key=?"
        " AND (next_check_ms<=? OR next_check_ms>?) AND EXISTS"
        " (SELECT 1 FROM servers WHERE id=artwork.server AND configured=1 AND connection_revision=?)"
        " RETURNING requested_max_edge_px,cached_longest_edge_px");
    claim.bind(retryAt).bind(account.id).bind(artworkKey(item)).bind(now).bind(now + metadataRecheckInterval.count())
        .bind(account.connectionRevision);
    if (!claim.row()) return {};
    CoverRecheck result{retryAt, account.connectionRevision, static_cast<int>(claim.integer(0)), static_cast<int>(claim.integer(1))};
    claim.run();
    return result;
}

std::string Store::saveArtwork(Id server, const LibraryItem& item, int requestedMaxEdgePx, int cachedLongestEdgePx,
                               std::string data, const CoverRecheck* recheck) {
    std::scoped_lock lock(mutex_);
    Transaction transaction(db_);
    const auto key = artworkKey(item);
    const auto now = nowMs();
    const auto nextCheck = now + metadataRecheckInterval.count();
    if (recheck) {
        auto current = prepare("SELECT 1 FROM artwork JOIN servers ON servers.id=artwork.server"
            " WHERE server=? AND cover_key=? AND next_check_ms=? AND configured=1 AND connection_revision=?");
        current.bind(server).bind(key).bind(recheck->retryAtMs).bind(recheck->connectionRevision);
        if (!current.row()) return {};
        prepare("UPDATE artwork SET next_check_ms=?,requested_max_edge_px=max(requested_max_edge_px,?)"
                " WHERE server=? AND cover_key=? AND data=?")
            .bind(nextCheck).bind(requestedMaxEdgePx).bind(server).bind(key).bindBlob(data).run();
        if (sqlite3_changes(db_)) { transaction.commit(); return {}; }
    }
    std::int64_t previousBytes = 0;
    {
        auto old = prepare("SELECT requested_max_edge_px,cached_longest_edge_px,length(data) FROM artwork WHERE server=? AND cover_key=?");
        old.bind(server).bind(key);
        if (old.row()) {
            const int previousRequestedMaxEdgePx = static_cast<int>(old.integer(0));
            const int previousCachedEdgePx = static_cast<int>(old.integer(1));
            previousBytes = old.integer(2);
            const bool keepCachedCover = (previousCachedEdgePx || cachedLongestEdgePx)
                ? previousCachedEdgePx >= cachedLongestEdgePx : previousRequestedMaxEdgePx >= requestedMaxEdgePx;
            if (!cachedLongestEdgePx && previousCachedEdgePx) requestedMaxEdgePx = previousRequestedMaxEdgePx;
            requestedMaxEdgePx = std::max(requestedMaxEdgePx, previousRequestedMaxEdgePx);
            if (keepCachedCover && !recheck) {
                auto kept = prepare("UPDATE artwork SET requested_max_edge_px=?,last_used_at_ms=? WHERE server=? AND cover_key=? RETURNING data");
                kept.bind(requestedMaxEdgePx).bind(nowMs()).bind(server).bind(key);
                kept.row();
                data = kept.blob(0);
                kept.run();
                transaction.commit();
                return data;
            }
        }
    }
    prepare("INSERT INTO artwork(server,cover_key,data,last_used_at_ms,requested_max_edge_px,cached_longest_edge_px,next_check_ms) VALUES(?,?,?,?,?,?,?)"
        " ON CONFLICT(server,cover_key) DO UPDATE SET data=excluded.data,last_used_at_ms=excluded.last_used_at_ms,next_check_ms=excluded.next_check_ms,"
        " requested_max_edge_px=excluded.requested_max_edge_px,cached_longest_edge_px=excluded.cached_longest_edge_px")
        .bind(server).bind(key).bindBlob(data).bind(now).bind(requestedMaxEdgePx).bind(cachedLongestEdgePx).bind(nextCheck).run();
    prepare("UPDATE playlist_covers SET cover_key='' WHERE cover_key=? AND track IN"
        " (SELECT key FROM tracks WHERE server=?)").bind(key).bind(server).run();
    std::int64_t bytes = 0;
    if (artworkBytes_) {
        bytes = *artworkBytes_ - previousBytes + static_cast<std::int64_t>(data.size());
    } else {
        auto total = prepare("SELECT coalesce(sum(length(data)),0) FROM artwork");
        total.row();
        bytes = total.integer(0);
    }
    while (bytes > artworkBudget) {
        auto oldest = prepare("DELETE FROM artwork WHERE (server,cover_key)=(SELECT server,cover_key FROM artwork"
            " ORDER BY last_used_at_ms,server DESC,cover_key DESC LIMIT 1) RETURNING length(data)");
        if (!oldest.row()) throw Error("Could not evict the oldest cover from the artwork cache.");
        bytes -= oldest.integer(0);
        oldest.run();
    }
    transaction.commit();
    artworkBytes_ = bytes;
    return data;
}

namespace {
bool lyricsCheckDue(bool missing, std::int64_t checked, std::int64_t retryAt, std::int64_t now) {
    constexpr auto missingLyricsInterval = std::chrono::milliseconds(std::chrono::hours(24));
    const auto interval = missing ? missingLyricsInterval : metadataRecheckInterval;
    return metadataCheckDue(retryAt, now) && (checked > now || checked <= now - interval.count());
}
}

std::optional<Lyrics> Store::lyrics(Id key, bool* checkDue) {
    std::scoped_lock lock(mutex_);
    auto lyrics = prepare("SELECT plain,structured,checked_at_ms,retry_at_ms FROM lyrics WHERE track=?");
    lyrics.bind(key);
    if (!lyrics.row()) {
        if (checkDue) *checkDue = true;
        return {};
    }
    Lyrics result{lyrics.text(0), lyrics.text(1)};
    if (checkDue) *checkDue = lyricsCheckDue(result.plain.empty(), lyrics.integer(2), lyrics.integer(3), nowMs());
    return result;
}

std::int64_t Store::claimLyricsCheck(Id key, bool recheckCached) {
    std::scoped_lock lock(mutex_);
    const auto now = nowMs();
    auto cached = prepare("SELECT plain='',checked_at_ms,retry_at_ms FROM lyrics WHERE track=?");
    cached.bind(key);
    if (cached.row()) {
        const bool missing = cached.integer(0) != 0;
        if ((!missing && !recheckCached) || !lyricsCheckDue(missing, cached.integer(1), cached.integer(2), now)) return 0;
    }
    const auto retryAt = now + metadataRetryInterval.count();
    prepare("INSERT INTO lyrics(track,plain,structured,checked_at_ms,retry_at_ms) VALUES(?,'','',0,?)"
        " ON CONFLICT(track) DO UPDATE SET retry_at_ms=excluded.retry_at_ms").bind(key).bind(retryAt).run();
    return retryAt;
}

void Store::retryMissingLyricsAfterReconnect(Id key, std::int64_t retryAtMs) {
    std::scoped_lock lock(mutex_);
    prepare("UPDATE lyrics SET retry_at_ms=0 WHERE track=? AND retry_at_ms=? AND plain=''")
        .bind(key).bind(retryAtMs).run();
}

bool Store::saveLyrics(const Server& account, Id key, std::int64_t retryAtMs, const Lyrics& lyrics) {
    std::scoped_lock lock(mutex_);
    auto old = prepare("SELECT plain,structured FROM lyrics JOIN tracks ON tracks.key=lyrics.track"
        " JOIN servers ON servers.id=tracks.server WHERE lyrics.track=? AND retry_at_ms=?"
        " AND servers.id=? AND configured=1 AND connection_revision=?");
    old.bind(key).bind(retryAtMs).bind(account.id).bind(account.connectionRevision);
    if (!old.row()) return false;
    const bool changed = old.text(0) != lyrics.plain || (!lyrics.plain.empty() && old.text(1) != lyrics.structured);
    prepare("UPDATE lyrics SET plain=?,structured=?,checked_at_ms=?,retry_at_ms=0 WHERE track=?")
        .bind(lyrics.plain).bind(lyrics.structured).bind(nowMs()).bind(key).run();
    return changed;
}

void Store::pin(const std::vector<Track>& tracks, bool permanent) {
    std::scoped_lock lock(mutex_);
    Transaction transaction(db_);
    for (const auto& track : tracks)
        prepare("UPDATE tracks SET pinned=?,retry_at_ms=0 WHERE key=?").bind(permanent).bind(track.key).run();
    transaction.commit();
}

void Store::syncFavorites(Id server, const std::vector<Track>& tracks) {
    std::scoped_lock lock(mutex_);
    if (!configured_.count(server)) return;
    auto enabled = prepare("SELECT id FROM servers WHERE id=? AND cache_favorites=1");
    enabled.bind(server);
    if (!enabled.row()) return;
    Transaction transaction(db_);
    prepare("UPDATE tracks SET favorite=0 WHERE server=? AND favorite=1").bind(server).run();
    for (const auto& track : tracks)
        prepare("UPDATE tracks SET favorite=1 WHERE key=?").bind(track.key).run();
    transaction.commit();
}

std::vector<Track> Store::pendingPins(Id server, bool upgradeFavorites, const InputExtensions& inputs) {
    std::string playable = "|";
    if (upgradeFavorites) {
        for (const auto& extension : inputs) playable += extension + "|";
    }
    std::scoped_lock lock(mutex_);
    if (!configured_.count(server)) return {};
    auto sql = std::string("SELECT ") + trackColumns + " FROM accessible_tracks WHERE server=?"
        " AND (bytes=0 OR (favorite=1 AND cached_format<>'' AND instr(?, '|' || lower(suffix) || '|')>0))"
        " AND (pinned=1 OR favorite=1) AND retry_at_ms<=? AND coalesce(json_extract(nullif(sort_tags,''),'$.missing'),0)=0"
        " ORDER BY pinned DESC,key LIMIT 4";
    auto statement = prepare(sql.c_str());
    statement.bind(server).bind(playable).bind(nowMs());
    std::vector<Track> result;
    while (statement.row()) result.push_back(getTrack(statement));
    return result;
}

void Store::postponePin(Id key) {
    std::scoped_lock lock(mutex_);
    prepare("UPDATE tracks SET retry_at_ms=? WHERE key=?").bind(nowMs() + 60'000).bind(key).run();
}

std::filesystem::path Store::audioPath(const Track& track) const {
    auto suffix = track.cachedFormat.empty() ? track.suffix : track.cachedFormat;
    if (suffix.empty() || suffix.size() > 12 ||
        suffix.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != suffix.npos)
        suffix = "mp3";
    return cache_ / (std::to_wstring(track.key) + (track.cachedFormat.empty() ? L".media." : L".encoded.") + wide(suffix));
}

HANDLE Store::openCached(Id key, std::filesystem::path& path) {
    std::scoped_lock lock(mutex_);
    auto track = loadTrack(key, true);
    if (!track.bytes) return INVALID_HANDLE_VALUE;
    path = audioPath(track);
    auto file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    return file;
}

std::filesystem::path Store::partialPath(Id key) const { return cache_ / (std::to_wstring(key) + L".part"); }

void Store::reconcile() {
    auto saved = prepare("SELECT key,bytes FROM tracks WHERE bytes>0");
    std::vector<Id> missing;
    std::map<Id, std::filesystem::path> files;
    while (saved.row()) {
        const auto key = saved.integer(0);
        const auto bytes = static_cast<std::uintmax_t>(saved.integer(1));
        std::error_code error;
        auto track = loadTrack(key);
        auto path = audioPath(track);
        auto legacy = cache_ / (std::to_wstring(key) + L".audio");
        if (track.cachedFormat.empty() && !std::filesystem::exists(path) && std::filesystem::exists(legacy))
            std::filesystem::rename(legacy, path);
        if (std::filesystem::file_size(path, error) != bytes || error) missing.push_back(key);
        else files.emplace(key, path);
    }
    for (const auto& entry : std::filesystem::directory_iterator(cache_)) {
        auto extension = entry.path().extension();
        auto stem = entry.path().stem().string();
        if (stem.size() == 37 && (stem.compare(0, 5, "play-") == 0 || stem.compare(0, 5, "read-") == 0) &&
            stem.find_first_not_of("0123456789abcdef", 5) == std::string::npos) {
            DeleteFileW(entry.path().c_str());
            continue;
        }
        const bool media = stem.size() > 6 && stem.compare(stem.size()-6, 6, ".media") == 0;
        const bool encoded = stem.size() > 8 && stem.compare(stem.size()-8, 8, ".encoded") == 0;
        if (media) stem.resize(stem.size()-6);
        if (encoded) stem.resize(stem.size()-8);
        Id key;
        auto parsed = std::from_chars(stem.data(), stem.data() + stem.size(), key);
        if (parsed.ec != std::errc{} || parsed.ptr != stem.data() + stem.size()) continue;
        if (extension == L".part" || ((media || encoded || extension == L".audio") &&
            (!files.count(key) || files.at(key) != entry.path()))) {
            std::error_code error;
            std::filesystem::remove(entry.path(), error);
        }
    }
    for (Id key : missing) prepare("UPDATE tracks SET bytes=0,cached_format='' WHERE key=?").bind(key).run();
}

bool Store::trimUnlocked(std::int64_t incoming) {
    for (const auto& [key, bytes] : downloads_) {
        auto track = loadTrack(key);
        if (!track.pinned && !track.favorite) incoming += bytes;
    }
    if (incoming > budget_) return false;
    auto total = prepare("SELECT COALESCE(SUM(bytes),0) FROM tracks WHERE pinned=0 AND favorite=0");
    total.row();
    auto used = total.integer(0);
    total.run();
    if (used <= budget_ - incoming) return true;
    auto oldest = prepare("SELECT key,bytes FROM tracks WHERE bytes>0 AND pinned=0 AND favorite=0 ORDER BY last_used_at_ms,key");
    std::vector<std::pair<Id, std::int64_t>> candidates;
    while (oldest.row()) candidates.emplace_back(oldest.integer(0), oldest.integer(1));
    for (const auto& [key, bytes] : candidates) {
        auto path = audioPath(loadTrack(key));
        if (!DeleteFileW(path.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) continue;
        prepare("UPDATE tracks SET bytes=0,cached_format='' WHERE key=?").bind(key).run();
        used -= bytes;
        if (used <= budget_ - incoming) return true;
    }
    return false;
}

bool Store::reserve(Id key, std::int64_t bytes, bool upgrade) {
    std::scoped_lock lock(mutex_);
    auto track = loadTrack(key, true);
    if (!track.key || downloads_.count(key)) return false;
    if (track.bytes > 0 && !(upgrade && track.favorite && !track.cachedFormat.empty())) return false;
    if (!track.pinned && !track.favorite && (!budget_ || !trimUnlocked(std::max<std::int64_t>(bytes, 0)))) return false;
    downloads_.emplace(key, bytes > 0 ? bytes : 0);
    return true;
}

bool Store::growReservation(Id key, std::int64_t bytes) {
    std::scoped_lock lock(mutex_);
    auto& reserved = downloads_.at(key);
    if (bytes <= reserved) return true;
    const auto track = loadTrack(key, true);
    if (!track.key) return false;
    if (!track.pinned && !track.favorite && !trimUnlocked(bytes - reserved)) return false;
    reserved = bytes;
    return true;
}

bool Store::publish(Id key, std::int64_t bytes, const std::string& format, std::filesystem::path& file,
                    HANDLE* playbackLease) {
    std::scoped_lock lock(mutex_);
    downloads_.at(key) = 0;
    auto track = loadTrack(key, true);
    if (!track.key || bytes <= 0 || (!track.pinned && !track.favorite && !trimUnlocked(bytes))) return false;
    if (track.bytes) {
        if (!track.favorite || track.cachedFormat.empty() || !format.empty()) return false;
        auto enabled = prepare("SELECT 1 FROM servers WHERE id=? AND cache_favorites=1 AND upgrade_favorites=1");
        if (!enabled.bind(track.server).row()) return false;
    }
    const auto previous = track.bytes ? audioPath(track) : std::filesystem::path{};
    track.cachedFormat = format;
    const auto target = audioPath(track);
    if (!MoveFileExW(file.c_str(), target.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        if (playbackLease) return false; // The staged file is still playable.
        throw Error("The completed audio file could not be saved.");
    }
    try {
        prepare("UPDATE tracks SET bytes=?,last_used_at_ms=?,cached_format=?,retry_at_ms=0 WHERE key=?")
            .bind(bytes).bind(nowMs()).bind(format).bind(key).run();
    } catch (...) {
        DeleteFileW(audioPath(track).c_str());
        throw;
    }
    if (!previous.empty()) DeleteFileW(previous.c_str());
    file = target;
    // Hold the new track open before another thread can evict it.
    if (playbackLease)
        *playbackLease = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    return true;
}

void Store::release(Id key) {
    std::scoped_lock lock(mutex_);
    DeleteFileW(partialPath(key).c_str());
    downloads_.erase(key);
}

void Store::touch(Id key) {
    std::scoped_lock lock(mutex_);
    prepare("UPDATE tracks SET last_used_at_ms=? WHERE key=?").bind(nowMs()).bind(key).run();
}

void Store::trim() {
    std::scoped_lock lock(mutex_);
    trimUnlocked(0);
}

void Store::enqueueListen(const Track& track, std::int64_t listenedAtMs) {
    std::scoped_lock lock(mutex_);
    if (configured_.count(track.server))
        prepare("INSERT INTO pending_listens(server,remote_id,listened_at_ms) VALUES(?,?,?)")
            .bind(track.server).bind(track.id).bind(listenedAtMs).run();
}

std::vector<PendingListen> Store::nextListenBatch(Id server) {
    std::scoped_lock lock(mutex_);
    if (!configured_.count(server)) return {};
    auto statement = prepare("SELECT key,remote_id,listened_at_ms FROM pending_listens WHERE server=? ORDER BY key LIMIT 25");
    statement.bind(server);
    std::vector<PendingListen> result;
    std::size_t querySize = 0;
    while (statement.row()) {
        auto id = statement.text(1);
        querySize += id.size() * 3 + 32;
        if (querySize > 4800 && !result.empty()) break;
        result.push_back({statement.integer(0), std::move(id), statement.integer(2)});
    }
    return result;
}

void Store::acknowledgeListens(const std::vector<PendingListen>& listens) {
    std::scoped_lock lock(mutex_);
    Transaction transaction(db_);
    for (const auto& listen : listens)
        prepare("DELETE FROM pending_listens WHERE key=?").bind(listen.queueKey).run();
    transaction.commit();
}

std::int64_t Store::pendingListenCount(Id server) {
    std::scoped_lock lock(mutex_);
    auto statement = prepare("SELECT COUNT(*) FROM pending_listens WHERE server=?");
    statement.bind(server);
    return statement.row() ? statement.integer(0) : 0;
}

} // namespace tangerine
