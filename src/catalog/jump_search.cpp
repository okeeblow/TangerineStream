#include "catalog/jump_search.hpp"
#include "storage/sqlite_statement.hpp"
#include <sstream>
#include <memory>
#include <algorithm>
#include <array>

namespace tangerine {
namespace {
constexpr std::wstring_view artistSeparator = L" - ";

struct Entry {
    Id key, server;
    std::wstring displayTitle, album;
    size_t artistLength;
    std::string library;
};

enum MatchRank { exactTitle, titlePhrase, metadataPhrase, scatteredTerms, rankCount };

MatchRank matchRank(const Entry& entry, const std::wstring& phrase) {
    const std::wstring_view label = entry.displayTitle;
    const auto trackTitle = entry.artistLength ? label.substr(entry.artistLength + artistSeparator.size()) : label;
    if (CompareStringEx(LOCALE_NAME_INVARIANT, NORM_IGNORECASE, trackTitle.data(), static_cast<int>(trackTitle.size()),
                        phrase.data(), static_cast<int>(phrase.size()), nullptr, nullptr, 0) == CSTR_EQUAL)
        return exactTitle;
    if (matches(trackTitle, phrase)) return titlePhrase;
    if (matches(label.substr(0, entry.artistLength), phrase) || matches(entry.album, phrase)) return metadataPhrase;
    return scatteredTerms;
}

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
        "SELECT key,server,artist,coalesce(nullif(title,''),remote_id),album,library_id FROM accessible_tracks "
        "WHERE key IN members ORDER BY artist COLLATE NOCASE,title COLLATE NOCASE,server,key");
    rows.bind(static_cast<int>(BrowseKind::tracks));
    std::vector<Entry> result;
    while (!stopping && rows.row()) {
        auto label = wide(rows.text(2));
        const auto artistLength = label.size();
        if (artistLength) label += artistSeparator;
        label += wide(rows.text(3));
        result.push_back({rows.integer(0), rows.integer(1), std::move(label), wide(rows.text(4)), artistLength, rows.text(5)});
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

void JumpSearch::request(std::wstring text, Id server, std::string library, bool refreshIndex) {
    {
        std::lock_guard lock(mutex_);
        query_ = std::move(text);
        server_ = server;
        library_ = std::move(library);
        refreshIndex_ |= refreshIndex;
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
    unsigned processed = 0;
    while (!stopping_) {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [&] { return stopping_ || processed != revision_; });
        if (stopping_) break;
        processed = revision_;
        std::wistringstream words(query_);
        const Id scope = server_;
        const auto library = library_;
        const bool reload = std::exchange(refreshIndex_, false);
        lock.unlock();
        std::vector<JumpMatch> result;
        try {
            if (reload) {
                index.clear();
                failure.clear();
                index = loadIndex(database_, stopping_);
            }
            std::vector<std::wstring> terms;
            std::wstring phrase;
            for (std::wstring term; words >> term;) {
                if (!phrase.empty()) phrase += L' ';
                phrase += term;
                terms.push_back(std::move(term));
            }
            if (!terms.empty()) {
                std::array<std::vector<const Entry*>, rankCount> ranked;
                for (const auto& entry : index) {
                    if (stopping_ || revision_ != processed) break;
                    if ((scope && scope != entry.server) || (!library.empty() && entry.library != library)) continue;
                    if (std::all_of(terms.begin(), terms.end(), [&](const auto& term) {
                        return matches(entry.displayTitle, term) || matches(entry.album, term);
                    })) ranked[matchRank(entry, phrase)].push_back(&entry);
                }
                for (const auto& group : ranked) {
                    for (const auto* entry : group) {
                        if (stopping_ || revision_ != processed) break;
                        result.push_back({entry->key, entry->displayTitle});
                    }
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
