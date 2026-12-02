#include "catalog/jump_search.hpp"
#include "storage/sqlite_statement.hpp"
#include <sstream>
#include <memory>
#include <algorithm>

namespace tangerine {
namespace {
struct Entry {
    Id key, server;
    std::wstring title, album;
};

std::vector<Entry> loadIndex(const std::filesystem::path& database, std::atomic<bool>& stopping) {
    sqlite3* db = nullptr;
    const auto status = sqlite3_open_v2(utf8(database.wstring()).c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> reader(db, sqlite3_close);
    if (status != SQLITE_OK) databaseError(db);
    sqlite3_busy_timeout(db, 2000);
    sqlite3_progress_handler(db, 2048, [](void* flag) -> int {
        return static_cast<const std::atomic<bool>*>(flag)->load();
    }, &stopping);
    // Completed servers use authoritative membership. During first indexing,
    // tracks already discovered through an album or playlist are searchable.
    Statement rows(db,
        "WITH members AS ("
        "SELECT c.track_key FROM catalog_lists l JOIN servers s ON s.id=l.server AND s.configured=1 "
        "JOIN catalog c USING(server,parent_kind,parent_id) WHERE l.parent_kind=?1 AND l.parent_id='' "
        "UNION ALL SELECT t.key FROM tracks t JOIN servers s ON s.id=t.server AND s.configured=1 "
        "WHERE NOT EXISTS (SELECT 1 FROM catalog_lists WHERE server=t.server AND parent_kind=?1 AND parent_id='')) "
        "SELECT key,server,artist,coalesce(nullif(title,''),remote_id),album FROM tracks "
        "WHERE key IN members ORDER BY artist COLLATE NOCASE,title COLLATE NOCASE,server,key");
    rows.bind(static_cast<int>(BrowseKind::tracks));
    std::vector<Entry> result;
    while (!stopping && rows.row()) {
        auto artist = rows.text(2);
        auto title = rows.text(3);
        result.push_back({rows.integer(0), rows.integer(1), wide(artist.empty() ? title : artist + " - " + title),
                          wide(rows.text(4))});
    }
    return result;
}
}

JumpSearch::JumpSearch(std::filesystem::path database, HWND dialog, UINT ready)
    : database_(std::move(database)), dialog_(dialog), ready_(ready), worker_([this] { run(); }) {}

JumpSearch::~JumpSearch() {
    { std::lock_guard lock(mutex_); stopping_ = true; }
    changed_.notify_one();
    worker_.join();
}

void JumpSearch::request(std::wstring text, Id server) {
    {
        std::lock_guard lock(mutex_);
        query_ = std::move(text);
        server_ = server;
        ++revision_;
    }
    changed_.notify_one();
}

bool JumpSearch::take(std::vector<JumpMatch>& matches, std::wstring& error) {
    std::lock_guard lock(mutex_);
    if (completed_ != revision_ || !completed_) return false;
    matches = std::move(matches_);
    error = std::move(error_);
    completed_ = 0;
    return true;
}

void JumpSearch::run() {
    std::vector<Entry> index;
    std::wstring failure;
    try { index = loadIndex(database_, stopping_); }
    catch (const std::exception& e) { failure = wide(e.what()); }
    unsigned processed = 0;
    while (!stopping_) {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [&] { return stopping_ || processed != revision_; });
        if (stopping_) break;
        processed = revision_;
        std::wistringstream words(query_);
        const Id scope = server_;
        lock.unlock();
        std::vector<JumpMatch> result;
        try {
            std::vector<std::wstring> terms;
            for (std::wstring term; words >> term;) terms.push_back(std::move(term));
            if (!terms.empty()) {
                for (const auto& entry : index) {
                    if (stopping_ || revision_ != processed) break;
                    if (scope && scope != entry.server) continue;
                    if (std::all_of(terms.begin(), terms.end(), [&](const auto& term) {
                        return matches(entry.title, term) || matches(entry.album, term);
                    })) result.push_back({entry.key, entry.title});
                }
            }
        } catch (const std::exception& e) { result.clear(); failure = wide(e.what()); }
        lock.lock();
        if (stopping_ || revision_ != processed) continue;
        matches_ = std::move(result);
        error_ = failure;
        completed_ = processed;
        PostMessageW(dialog_, ready_, 0, 0);
    }
}
}
