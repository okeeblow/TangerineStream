#include "catalog/sync.hpp"
#include "catalog/browse_sort.hpp"
#include "network/server.hpp"
#include "storage/catalog_writer.hpp"
#include "storage/store.hpp"
#include <algorithm>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <deque>
#include <thread>

namespace tangerine {
namespace {
using Kind = BrowseKind;
using Key = std::pair<Kind, std::string>;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr Kind roots[] = {Kind::albums, Kind::tracks, Kind::artists, Kind::albumArtists, Kind::genres,
                          Kind::playlists, Kind::favorites, Kind::folders};
constexpr std::int64_t userListAgeMs = 15 * 60 * 1000;
constexpr std::int64_t unversionedListAgeMs = 24 * 60 * 60 * 1000;

bool userList(Kind kind) {
    return kind == Kind::playlists || kind == Kind::playlistTracks || kind == Kind::favorites;
}

struct AlbumDelta {
    AlbumVersions changed;
    std::set<std::string> removed;
    bool versioned = true;
};

template<class CheckRunning>
AlbumDelta albumDelta(ServerApi& native, const AlbumVersions& known, bool walkAllIds, CheckRunning checkRunning) {
    AlbumDelta delta;
    std::optional<std::int64_t> newest, previous;
    bool ordered = true;
    for (const auto& [id, stamp] : known) {
        auto time = catalogTimestamp(stamp);
        if (!time) ordered = false;
        newest = std::max(newest, time);
    }
    std::set<std::string> seen;
    size_t additions = 0;
    int total = -1;
    for (int offset = 0; ; offset += pageSize) {
        checkRunning();
        auto index = native.albumIndex(offset);
        if (!index) {
            delta.versioned = false;
            return delta;
        }
        const auto& page = *index;
        if (offset && page.total != total) throw CatalogMismatch("The album index changed while reading it.");
        total = page.total;
        for (const auto& [id, stamp] : page.albums) {
            if (!seen.insert(id).second) throw CatalogMismatch("The album index repeated an ID.");
            delta.versioned &= !stamp.empty();
            auto time = catalogTimestamp(stamp);
            ordered &= time && (!previous || time <= previous);
            previous = std::move(time);
            auto old = known.find(id);
            if (old == known.end()) ++additions;
            if (old == known.end() || old->second != stamp) delta.changed.emplace(id, stamp);
        }
        if (page.albums.size() < pageSize || static_cast<Id>(seen.size()) == total) {
            if (total >= 0 && static_cast<Id>(seen.size()) != total) throw CatalogMismatch("Incomplete album index.");
            for (const auto& [id, stamp] : known) if (!seen.count(id)) delta.removed.insert(id);
            return delta;
        }
        if (!walkAllIds && ordered && newest && previous && *previous < *newest && total >= 0 &&
            static_cast<size_t>(total) == known.size() + additions) return delta;
        if (offset > INT_MAX - 2 * pageSize) throw Error("The album index exceeds the supported size.");
    }
}

struct Job {
    Key key;
    bool force = false;
    bool probe = false;
    std::set<std::string> ids;
    bool opened = false;
};

class AccountSync {
public:
    AccountSync(Store& store, HttpClient& http, Server profile, std::function<void()> librariesChanged)
        : store_(store), http_(http), profile_(std::move(profile)), api_(http.connect(profile_)),
          librariesChanged_(std::move(librariesChanged)) {
        stopped_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stopped_) throw Error("Could not create the library synchronization event.");
        try {
            for (auto kind : roots) if (kind != Kind::tracks) enqueue({{kind, {}}, false, kind == Kind::albums, {}});
            worker_ = std::thread([this] { run(); });
        } catch (...) { CloseHandle(stopped_); throw; }
    }
    ~AccountSync() {
        stop();
        if (worker_.joinable()) worker_.join();
        if (listener_.joinable()) listener_.join();
        CloseHandle(stopped_);
    }
    void stop() {
        { std::lock_guard lock(mutex_); stopping_ = true; }
        SetEvent(stopped_);
        ready_.notify_all();
    }
    bool matchesProfile(const Server& profile) const {
        return profile.url == profile_.url && profile.user == profile_.user &&
            profile.connectionRevision == profile_.connectionRevision;
    }
    void request(const BrowseLocation& location, bool force) {
        if (location.kind == Kind::offline || localLocation(location)) return;
        Key key{location.kind, location.id};
        bool opened;
        {
            std::lock_guard lock(mutex_);
            opened = active_ != key;
            active_ = key;
        }
        if (key.first == Kind::tracks) key.first = Kind::albums;
        enqueue({key, force, true, {}, opened}, true);
    }
    void playlistSaved(const std::string& id) { onEvent({{"playlist", {id}}}); }
    void missingTracksCleared(const std::vector<std::string>& ids) {
        onEvent({{"song", std::set<std::string>(ids.begin(), ids.end())}, {"playlistTrack", {"*"}}});
    }
    bool sharingEnabled() const { return sharingEnabled_; }
    CatalogState state(const BrowseLocation& location) {
        std::lock_guard lock(mutex_);
        const Key key{location.kind, location.id};
        auto state = states_[key];
        if (location.kind == Kind::folders && !accessError_.empty()) state.error = accessError_;
        if (location.kind == Kind::tracks || location.kind == Kind::albums) {
            const auto& library = states_[{Kind::albums, {}}];
            state.pending |= library.pending;
            if (state.error.empty()) state.error = library.error;
        }
        if (location.kind == Kind::playlistTracks)
            state.revision = std::max(state.revision, states_[{Kind::playlists, {}}].revision);
        if (trackView(location.kind) || !location.id.empty()) {
            state.revision = std::max(state.revision, states_[{Kind::tracks, {}}].revision);
        }
        return state;
    }
private:
    Store& store_;
    HttpClient& http_;
    Server profile_;
    std::unique_ptr<ServerApi> api_;
    std::function<void()> librariesChanged_;
    std::atomic_bool accessDirty_{true};
    Clock::time_point nextAccessCheck_{};
    bool reconcileAccess_ = false;
    std::string accessError_;
    std::atomic_bool sharingEnabled_{false};
    HANDLE stopped_ = nullptr;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::atomic_bool stopping_{false};
    std::thread worker_, listener_;
    std::deque<Job> queue_;
    std::map<Key, CatalogState> states_;
    std::uint64_t revision_ = 0;
    Key active_{Kind::albums, {}};
    LibraryStatus status_;
    Clock::time_point nextProbe_{};
    std::atomic_bool receivingEvents_{false};

    void enqueue(Job work, bool priority = false) {
        {
            std::lock_guard lock(mutex_);
            if (stopping_) return;
            for (auto it = queue_.begin(); it != queue_.end(); ++it) {
                if (it->key != work.key || it->ids.empty() != work.ids.empty()) continue;
                work.force |= it->force;
                work.probe |= it->probe;
                work.opened |= it->opened;
                work.ids.insert(it->ids.begin(), it->ids.end());
                queue_.erase(it);
                break;
            }
            states_[work.key].pending = true;
            if (priority) queue_.push_front(std::move(work));
            else queue_.push_back(std::move(work));
        }
        ready_.notify_one();
    }
    void notify(Kind kind, const std::string& id = {}) {
        std::lock_guard lock(mutex_);
        states_[{kind, id}].revision = ++revision_;
    }
    void checkRunning() const {
        if (stopping_ || store_.offlineMode()) throw Error("Library synchronization stopped.");
    }
    void onEvent(const ResourceChanges& changes) {
        Key active;
        { std::lock_guard lock(mutex_); active = active_; }
        if (changes.count("user") || changes.count("library")) {
            accessDirty_ = true;
            enqueue({{Kind::folders, {}}, false, false, {}}, true);
        }
        if (changes.empty() || changes.count("*") || changes.count("library")) {
            accessDirty_ = true;
            const bool wildcard = !changes.empty();
            for (auto kind : roots) if (kind != Kind::tracks)
                enqueue({{kind, {}}, wildcard, kind == Kind::albums, {}});
            if (!active.second.empty()) enqueue({active, wildcard, false, {}});
            return;
        }
        const std::pair<const char*, Kind> resources[] = {
            {"album", Kind::albums}, {"song", Kind::tracks}, {"artist", Kind::artists},
            {"artist", Kind::albumArtists}, {"playlist", Kind::playlists}, {"genre", Kind::genres}};
        for (const auto& [name, kind] : resources) {
            auto found = changes.find(name);
            if (found == changes.end() || found->second.empty()) continue;
            if (found->second.count("*") || kind == Kind::genres)
                enqueue({{kind == Kind::tracks ? Kind::albums : kind, {}}, true, true, {}});
            else enqueue({{kind, {}}, true, false, found->second});
        }
        if (changes.count("song") || changes.count("album") || changes.count("artist"))
            enqueue({{Kind::favorites, {}}, true, false, {}});
        if (auto lists = changes.find("playlist"); lists != changes.end())
            for (const auto& id : lists->second) if (id != "*" && store_.hasBrowseList(profile_.id, {Kind::playlistTracks, id, {}}))
                enqueue({{Kind::playlistTracks, id}, true, false, {}});
        if (active.first == Kind::playlistTracks && (changes.count("playlist") || changes.count("playlistTrack")))
            enqueue({active, true, false, {}});
    }
    void listen() {
        auto delay = 5s;
        bool connectedBefore = false;
        const auto now = nowMs();
        if (profile_.nextEventCheckMs > now && profile_.nextEventCheckMs <= now + metadataRecheckInterval.count() &&
            WaitForSingleObject(stopped_, static_cast<DWORD>(profile_.nextEventCheckMs - now)) != WAIT_TIMEOUT) return;
        while (!stopping_) {
            bool supported = true;
            try {
                auto api = http_.connect(profile_);
                supported = api->listenForChanges(stopped_, [&](const ResourceChanges& change) {
                    if (change.empty() && connectedBefore) reconnect_ = true;
                    if (change.empty()) { connectedBefore = true; receivingEvents_ = true; delay = 5s; }
                    onEvent(change);
                });
                if (!supported) store_.scheduleEventCheck(profile_, nowMs() + metadataRecheckInterval.count());
            } catch (const std::exception&) {}
            receivingEvents_ = false;
            const auto retry = supported ? std::chrono::duration_cast<std::chrono::milliseconds>(delay) : metadataRecheckInterval;
            if (WaitForSingleObject(stopped_, static_cast<DWORD>(retry.count())) != WAIT_TIMEOUT) return;
            delay = supported ? std::min(delay * 2, 900s) : 5s;
        }
    }
    std::atomic_bool reconnect_{false};
    void probe(CatalogWriter& writer) {
        auto last = writer.lastCheck(profile_.id, {Kind::tracks, {}, {}});
        status_ = api_->libraryStatus(last.scan);
        nextProbe_ = Clock::now() + (status_.scanning ? 30s : 15min);
        if (profile_.isNavidrome() && !listener_.joinable())
            listener_ = std::thread([this] { listen(); });
    }
    bool stale(const CatalogCheck& last, bool user) const {
        if (!last.checkedMs) return true;
        if (!user && !status_.scan.empty()) return last.scan != status_.scan;
        auto age = nowMs() - last.checkedMs;
        return age < 0 || age >= (user ? userListAgeMs : unversionedListAgeMs);
    }
    template<class Consume>
    void readPages(const BrowseLocation& location, Consume consume) {
        for (int offset = 0; ; offset += pageSize) {
            checkRunning();
            auto page = api_->browse(location, {}, offset);
            if (page.more && (offset > INT_MAX - 2 * pageSize || (page.items.empty() && page.tracks.empty())))
                throw Error("The server returned an incomplete library page.");
            consume(page, offset);
            if (!page.more) break;
        }
        checkRunning();
    }
    void fullList(CatalogWriter& writer, const BrowseLocation& location, const AlbumVersions* versions = nullptr) {
        writer.begin();
        const bool seed = !writer.lastCheck(profile_.id, location).checkedMs;
        readPages(location, [&](BrowsePage& page, int offset) {
            writer.append(location, page);
            if (!offset && seed && page.more) {
                store_.rememberPage(profile_.id, location, true, 0, page);
                notify(location.kind, location.id);
            }
        });
        if (writer.publish(profile_, location, CatalogUpdate::replaceList, status_.scan, versions)) {
            notify(location.kind, location.id);
            if (location.kind == Kind::playlistTracks) notify(Kind::playlists);
        }
    }
    void replaceLibrary(CatalogWriter& writer, const AlbumVersions& versions) {
        BrowsePage headers;
        readPages({Kind::albums, {}, {}}, [&](BrowsePage& page, int) {
            std::move(page.items.begin(), page.items.end(), std::back_inserter(headers.items));
        });
        const BrowseLocation tracks{Kind::tracks, {}, {}};
        writer.begin();
        readPages(tracks, [&](const BrowsePage& page, int) { writer.append(tracks, page); });
        auto changed = writer.publishLibrary(profile_, headers, versions, {}, status_.scan, true);
        if (changed.first) notify(Kind::albums);
        if (changed.second) notify(Kind::tracks);
    }
    void patch(CatalogWriter& writer, Kind kind, const std::set<std::string>& ids) {
        writer.begin();
        for (const auto& id : ids) {
            checkRunning();
            writer.affected(id);
            writer.append({kind, {}, {}}, api_->changedObject(kind, id));
        }
        auto last = writer.lastCheck(profile_.id, {kind, {}, {}});
        checkRunning();
        if (writer.publish(profile_, {kind, {}, {}}, CatalogUpdate::replaceObjects, last.scan)) notify(kind);
    }
    std::optional<LibraryItem> stageAlbum(CatalogWriter& writer, const std::string& id) {
        const BrowseLocation tracks{Kind::tracks, {}, {}};
        writer.affected(id);
        auto album = api_->changedObject(Kind::albums, id);
        if (album.items.empty()) return {};
        const auto expected = album.items.front().songCount;
        size_t songs = 0;
        if (!profile_.isNavidrome()) {
            // getAlbum already includes the complete track list.
            BrowsePage page;
            page.tracks = std::move(album.relatedTracks);
            songs = page.tracks.size();
            writer.append(tracks, page);
        } else {
            for (int offset = 0; ; offset += pageSize) {
                checkRunning();
                auto page = api_->albumSongs(id, offset);
                writer.append(tracks, page);
                songs += page.tracks.size();
                if (!page.more) break;
                if (offset > INT_MAX - 2 * pageSize) throw Error("The album exceeds the supported size.");
            }
        }
        if (expected >= 0 && songs != static_cast<size_t>(expected))
            throw CatalogMismatch("The album changed while reading its tracks.");
        return std::move(album.items.front());
    }
    void library(CatalogWriter& writer, bool force, bool walkAllIds = false) {
        const BrowseLocation albums{Kind::albums, {}, {}}, tracks{Kind::tracks, {}, {}};
        const auto albumCheck = writer.lastCheck(profile_.id, albums), trackCheck = writer.lastCheck(profile_.id, tracks);
        const bool needMetadata = profile_.isNavidrome() && (albumCheck.metadataRevision < nativeMetadataRevision ||
                                                            trackCheck.metadataRevision < nativeMetadataRevision);
        if (!force && !needMetadata && !stale(albumCheck, false) && !stale(trackCheck, false)) return;
        if (status_.scanning) throw Error("Waiting for the server's library scan to finish.");
        if (!albumCheck.checkedMs) fullList(writer, albums);
        AlbumDelta delta;
        auto known = writer.albumVersions(profile_.id);
        delta.versioned = false;
        if (profile_.isNavidrome()) {
            auto prior = catalogTimestamp(trackCheck.scan), current = catalogTimestamp(status_.scan);
            walkAllIds |= prior && current && *current < *prior;
            delta = albumDelta(*api_, known, walkAllIds || needMetadata, [this] { checkRunning(); });
        }
        const bool incremental = !needMetadata && delta.versioned && albumCheck.checkedMs && trackCheck.checkedMs &&
            (!known.empty() || writer.libraryEmpty(profile_.id));
        if (!incremental) {
            if (!delta.versioned && profile_.isNavidrome()) {
                auto active = store_.librariesToFilter(profile_.id);
                if (!active.empty()) readLibraryMembership(active);
            }
            AlbumVersions versions;
            if (delta.versioned) {
                versions = std::move(known);
                for (const auto& id : delta.removed) versions.erase(id);
                for (const auto& [id, stamp] : delta.changed) versions[id] = stamp;
            }
            if (albumCheck.checkedMs && trackCheck.checkedMs) replaceLibrary(writer, versions);
            else {
                if (albumCheck.checkedMs) fullList(writer, albums);
                fullList(writer, tracks, &versions);
            }
            return;
        }
        BrowsePage headers;
        writer.begin();
        for (const auto& id : delta.removed) writer.affected(id);
        for (const auto& [id, stamp] : delta.changed) {
            checkRunning();
            auto album = stageAlbum(writer, id);
            if (!album) throw CatalogMismatch("An album changed during synchronization.");
            headers.items.push_back(std::move(*album));
        }
        checkRunning();
        auto changed = writer.publishLibrary(profile_, headers, delta.changed, delta.removed, status_.scan, false);
        if (changed.first) notify(Kind::albums);
        if (changed.second) notify(Kind::tracks);
    }
    void readLibraryMembership(const std::vector<std::string>& libraries) {
        for (const auto& library : libraries) {
            std::set<std::string> albums;
            for (int offset = 0; ; offset += pageSize) {
                checkRunning();
                auto page = api_->libraryAlbumIds(library, offset);
                for (auto& id : page)
                    if (!albums.insert(std::move(id)).second) throw CatalogMismatch("Repeated album in music library.");
                if (page.size() < pageSize) break;
                if (offset > INT_MAX - 2 * pageSize) throw Error("The music library exceeds the supported size.");
            }
            checkRunning();
            store_.indexLibrary(profile_, library, albums);
        }
    }
    void checkLibraryAccess() {
        const auto accessible = api_->musicLibraries();
        store_.expireLibraries(nowMs());
        checkRunning();
        if (store_.updateLibraries(profile_, accessible)) {
            reconcileAccess_ = true;
            for (auto kind : roots) {
                notify(kind);
                if (kind != Kind::tracks) enqueue({{kind, {}}, true, false, {}});
            }
            if (librariesChanged_) librariesChanged_();
        }
        auto pending = store_.librariesToFilter(profile_.id, true);
        if (!pending.empty()) {
            readLibraryMembership(pending);
            for (auto kind : roots) notify(kind);
            if (librariesChanged_) librariesChanged_();
        }
        nextAccessCheck_ = Clock::now() + 1min;
    }
    void work(CatalogWriter& writer, const Job& job) {
        checkRunning();
        if (profile_.isNavidrome() && (accessDirty_.exchange(false) || Clock::now() >= nextAccessCheck_)) {
            std::string error;
            try { sharingEnabled_ = api_->hasShareRole(); }
            catch (const Error&) { sharingEnabled_ = false; }
            try { checkLibraryAccess(); }
            catch (const std::exception& e) {
                // A proxy may allow the native catalog while getMusicFolders is unavailable.
                nextAccessCheck_ = Clock::now() + 30s;
                error = e.what();
            }
            std::lock_guard lock(mutex_);
            accessError_ = std::move(error);
        }
        const bool newProbe = reconnect_.exchange(false) || nextProbe_ == Clock::time_point{} ||
            (job.probe && (job.force || Clock::now() >= nextProbe_));
        if (newProbe) {
            auto previous = status_.scan;
            probe(writer);
            if (!previous.empty() && previous != status_.scan) {
                for (auto kind : roots) if (kind != Kind::tracks && kind != job.key.first)
                    enqueue({{kind, {}}, false, false, {}});
            }
        }
        const auto& [kind, id] = job.key;
        const BrowseLocation location{kind, id, {}};
        auto last = writer.lastCheck(profile_.id, location);
        if (!job.ids.empty() && last.checkedMs) {
            try { patch(writer, kind, job.ids); }
            catch (const CatalogMismatch&) { fullList(writer, location); }
            return;
        }
        if (kind == Kind::albums || kind == Kind::tracks) {
            try { library(writer, job.force || reconcileAccess_, reconcileAccess_); reconcileAccess_ = false; }
            catch (const CatalogMismatch&) {
                probe(writer);
                try { library(writer, true, true); }
                catch (const CatalogMismatch&) {
                    // A complete walk of the index also failed to reconcile membership.
                    replaceLibrary(writer, {});
                }
            }
            return;
        }
        if (kind == Kind::albumTracks || kind == Kind::song) {
            const BrowseLocation tracks{Kind::tracks, {}, {}};
            auto root = writer.lastCheck(profile_.id, tracks);
            if (root.checkedMs) {
                if (job.force) {
                    if (kind == Kind::song) patch(writer, Kind::tracks, {id});
                    else {
                        writer.begin();
                        stageAlbum(writer, id);
                        checkRunning();
                        if (writer.publish(profile_, tracks, CatalogUpdate::replaceAlbumSongs, root.scan)) notify(Kind::tracks);
                    }
                }
                return;
            }
        }
        if (job.force || stale(last, userList(kind)) ||
            (job.opened && store_.playlistRefreshOnAccess(profile_.id, location))) fullList(writer, location);
    }
    void run() {
        std::unique_ptr<CatalogWriter> writer;
        std::map<std::pair<Key, bool>, std::pair<Job, Clock::time_point>> retries;
        auto delay = 30s;
        auto checkWithoutPush = Clock::now() + 30min;
        while (!stopping_) {
            Job job;
            {
                std::unique_lock lock(mutex_);
                while (!stopping_ && queue_.empty()) {
                    auto next = Clock::time_point::max();
                    for (auto it = retries.begin(); it != retries.end();) {
                        if (it->second.second <= Clock::now()) {
                            queue_.push_back(std::move(it->second.first));
                            it = retries.erase(it);
                        } else { next = std::min(next, it->second.second); ++it; }
                    }
                    auto nextAccess = profile_.isNavidrome() ? nextAccessCheck_ : Clock::time_point::max();
                    if (nextAccess <= Clock::now()) {
                        queue_.push_back({{Kind::folders, {}}, false, false, {}});
                        nextAccessCheck_ = Clock::now() + 1min;
                        accessDirty_ = true;
                    }
                    if (checkWithoutPush <= Clock::now()) {
                        checkWithoutPush = Clock::now() + 30min;
                        if (!receivingEvents_) {
                            for (auto kind : roots) if (kind != Kind::tracks)
                                queue_.push_back({{kind, {}}, false, kind == Kind::albums, {}});
                            if (!active_.second.empty()) queue_.push_back({active_, false, false, {}});
                        }
                    }
                    if (queue_.empty()) {
                        ready_.wait_until(lock, std::min({next, checkWithoutPush, nextAccess}));
                    }
                }
                if (stopping_) return;
                job = std::move(queue_.front());
                queue_.pop_front();
            }
            std::string error;
            auto retryKey = std::make_pair(job.key, job.ids.empty());
            auto prior = retries.find(retryKey);
            if (prior != retries.end()) job.ids.insert(prior->second.first.ids.begin(), prior->second.first.ids.end());
            try {
                if (!writer) writer = std::make_unique<CatalogWriter>(store_.databasePath());
                work(*writer, job);
                if (job.key.first == Kind::playlists)
                    for (auto& id : writer->stalePlaylists(profile_.id))
                        enqueue({{Kind::playlistTracks, std::move(id)}, true, false, {}});
                retries.erase(retryKey);
            } catch (const std::exception& e) {
                error = e.what();
                retries[retryKey] = {job, Clock::now() + delay};
            }
            std::lock_guard lock(mutex_);
            auto& state = states_[job.key];
            state.error = std::move(error);
            state.pending = std::any_of(queue_.begin(), queue_.end(), [&](const Job& j) { return j.key == job.key; });
            if (queue_.empty()) delay = retries.empty() ? 30s : std::min(delay * 2, 1800s);
        }
    }
};
} // namespace

struct CatalogSync::Impl {
    Store& store;
    HttpClient& http;
    std::function<void()> librariesChanged;
    std::mutex mutex;
    std::condition_variable ready;
    bool stopping = false, configured = true;
    std::map<Id, std::shared_ptr<AccountSync>> accounts;
    std::map<Id, BrowseLocation> wanted;
    std::map<Id, std::set<std::string>> savedPlaylists;
    std::thread manager;

    Impl(Store& store, HttpClient& http, std::function<void()> changed)
        : store(store), http(http), librariesChanged(std::move(changed)), manager([this] { manage(); }) {}
    ~Impl() {
        { std::lock_guard lock(mutex); stopping = true; }
        ready.notify_one();
        manager.join();
    }
    void manage() {
        for (;;) {
            std::unique_lock lock(mutex);
            ready.wait(lock, [&] { return configured || stopping; });
            configured = false;
            std::vector<std::shared_ptr<AccountSync>> retiring;
            if (stopping) {
                for (auto& entry : accounts) entry.second->stop();
                auto departing = std::move(accounts);
                lock.unlock();
                departing.clear();
                return;
            }
            lock.unlock();
            std::map<Id, Server> profiles;
            try {
                if (!store.offlineMode()) for (const auto& s : store.servers()) profiles.emplace(s.id, store.server(s.id));
            } catch (const std::exception&) { continue; }
            lock.lock();
            for (auto it = accounts.begin(); it != accounts.end();) {
                auto found = profiles.find(it->first);
                if (found != profiles.end() && it->second->matchesProfile(found->second)) { ++it; continue; }
                it->second->stop();
                retiring.push_back(std::move(it->second));
                it = accounts.erase(it);
            }
            lock.unlock();
            retiring.clear();
            lock.lock();
            for (auto& [id, profile] : profiles) if (!accounts.count(id) && !configured && !stopping) {
                try {
                    auto a = std::make_shared<AccountSync>(store, http, profile, librariesChanged);
                    accounts.emplace(id, a);
                    auto view = wanted.find(id);
                    if (view != wanted.end()) a->request(view->second, false);
                    if (auto edits = savedPlaylists.find(id); edits != savedPlaylists.end()) {
                        for (const auto& playlist : edits->second) a->playlistSaved(playlist);
                        savedPlaylists.erase(edits);
                    }
                } catch (const std::exception&) {}
            }
        }
    }
};

CatalogSync::CatalogSync(Store& store, HttpClient& http, std::function<void()> librariesChanged)
    : impl_(std::make_unique<Impl>(store, http, std::move(librariesChanged))) {}
CatalogSync::~CatalogSync() = default;
void CatalogSync::configure() {
    { std::lock_guard lock(impl_->mutex); impl_->configured = true; }
    impl_->ready.notify_one();
}
void CatalogSync::request(Id server, const BrowseLocation& location, bool force) {
    std::lock_guard lock(impl_->mutex);
    impl_->wanted[server] = location;
    auto it = impl_->accounts.find(server);
    if (it != impl_->accounts.end()) it->second->request(location, force);
}
void CatalogSync::playlistSaved(Id server, const std::string& playlistId) {
    std::lock_guard lock(impl_->mutex);
    auto it = impl_->accounts.find(server);
    if (it != impl_->accounts.end()) it->second->playlistSaved(playlistId);
    else impl_->savedPlaylists[server].insert(playlistId);
}
void CatalogSync::missingTracksCleared(const Server& server, const std::vector<std::string>& ids) {
    std::lock_guard lock(impl_->mutex);
    auto it = impl_->accounts.find(server.id);
    if (it != impl_->accounts.end() && it->second->matchesProfile(server)) it->second->missingTracksCleared(ids);
}
bool CatalogSync::sharingEnabled(const Server& account) {
    std::lock_guard lock(impl_->mutex);
    auto it = impl_->accounts.find(account.id);
    return it != impl_->accounts.end() && it->second->matchesProfile(account) && it->second->sharingEnabled();
}
CatalogState CatalogSync::state(Id server, const BrowseLocation& location) {
    std::lock_guard lock(impl_->mutex);
    auto it = impl_->accounts.find(server);
    return it != impl_->accounts.end() ? it->second->state(location) : CatalogState{};
}
} // namespace tangerine
